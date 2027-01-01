<#
.SYNOPSIS
  Authenticode signing with Kasm's EV certificate in DigiCert KeyLocker.

.DESCRIPTION
  Dot-sourced by .ci/windows-msi.ps1 -Sign on the kasm-windows2022 runner,
  the same mechanism kasm-desktop-service uses (win/docs/msi-installer.md 5.3):

    1. The client certificate (SM_CLIENT_CERT_FILE_B64) is decoded to a file
       in a per-job folder and SM_CLIENT_CERT_FILE points at it.
    2. `smctl windows certsync` puts the KeyLocker certificate in the user's
       store; its private key stays in KeyLocker.
    3. signtool picks the certificate by thumbprint (SM_CODE_SIGNING_HASH),
       signs with SHA-256 and an RFC 3161 timestamp, then verifies.
    4. Remove-KasmSigning deletes the decoded certificate.

  CI/CD variables (masked and protected, never in the repository):
  SM_HOST, SM_API_KEY, SM_CLIENT_CERT_FILE_B64, SM_CLIENT_CERT_PASSWORD,
  SM_CODE_SIGNING_HASH. smctl reads SM_HOST, SM_API_KEY, SM_CLIENT_CERT_FILE
  and SM_CLIENT_CERT_PASSWORD from the environment, so no secret is on a
  command line. Only variable names, never values, are logged.

  Tool paths: SIGNTOOL and SSM (the Signing Manager tools folder) override
  the defaults below.
#>

Set-StrictMode -Version Latest

$script:KasmSignDir = ''
$script:KasmSignTool = ''
$script:KasmTimestampUrl = 'http://timestamp.digicert.com'

function Write-SignLog([string]$Message) {
  Write-Host ("{0} windows-sign: {1}" -f (Get-Date -Format 'yyyy-MM-ddTHH:mm:ssK'), $Message)
}

function Find-SignTool {
  if ($env:SIGNTOOL) {
    if (-not (Test-Path $env:SIGNTOOL)) { throw "SIGNTOOL=$env:SIGNTOOL does not exist" }
    return $env:SIGNTOOL
  }
  $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
  $found = Get-ChildItem -Path $kits -Filter signtool.exe -Recurse -File -ErrorAction SilentlyContinue |
    Where-Object { $_.Directory.Name -eq 'x64' } |
    Sort-Object { [version]($_.Directory.Parent.Name -replace '[^0-9.]', '') } -Descending |
    Select-Object -First 1
  if (-not $found) { throw "signtool.exe not found under $kits; set SIGNTOOL" }
  return $found.FullName
}

function Find-Smctl {
  $dir = if ($env:SSM) { $env:SSM } else { Join-Path $env:ProgramFiles 'DigiCert\DigiCert One Signing Manager Tools' }
  $exe = Join-Path $dir 'smctl.exe'
  if (-not (Test-Path $exe)) { throw "smctl.exe not found in $dir; set SSM" }
  return $exe
}

function Initialize-KasmSigning {
  $required = 'SM_HOST', 'SM_API_KEY', 'SM_CLIENT_CERT_FILE_B64', 'SM_CLIENT_CERT_PASSWORD', 'SM_CODE_SIGNING_HASH'
  $missing = @($required | Where-Object { -not [Environment]::GetEnvironmentVariable($_) })
  Write-SignLog ("ref {0}, protected={1}, pipeline {2}" -f $env:CI_COMMIT_REF_NAME, $env:CI_COMMIT_REF_PROTECTED, $env:CI_PIPELINE_ID)
  foreach ($name in $required) {
    $state = if ($missing -contains $name) { 'missing' } else { 'set' }
    # A machine-level value would reach every job on the runner, protected
    # ref or not; report it so it can be moved to a protected variable.
    $machine = if ([Environment]::GetEnvironmentVariable($name, 'Machine')) { ' (also set machine-wide on the runner)' } else { '' }
    Write-SignLog "$name $state$machine"
  }
  if ($missing.Count) {
    # Names only, never values: shows a variable that arrived under another
    # name (renamed, misspelled or differently cased).
    $present = @(Get-ChildItem Env: | Where-Object { $_.Name -like 'SM_*' } | ForEach-Object Name | Sort-Object)
    Write-SignLog ("SM_* names in this job: {0}" -f $(if ($present.Count) { $present -join ', ' } else { '(none)' }))
    throw ("signing variables not available to this job: {0}. They are protected CI/CD variables: the ref must be protected and the variables must reach this project." -f ($missing -join ', '))
  }

  $script:KasmSignTool = Find-SignTool
  $smctl = Find-Smctl
  Write-SignLog "signtool $script:KasmSignTool"

  # A per-job folder: the runner is persistent and shared with other projects.
  $base = if ($env:CI_JOB_ID) { "kasmvnc-sign-$env:CI_JOB_ID" } else { "kasmvnc-sign-$PID" }
  $script:KasmSignDir = Join-Path ([System.IO.Path]::GetTempPath()) $base
  New-Item -ItemType Directory -Force -Path $script:KasmSignDir | Out-Null
  $cert = Join-Path $script:KasmSignDir 'client.p12'
  [System.IO.File]::WriteAllBytes($cert, [Convert]::FromBase64String(($env:SM_CLIENT_CERT_FILE_B64 -replace '\s', '')))
  $env:SM_CLIENT_CERT_FILE = $cert

  & $smctl windows certsync | Out-Host
  if ($LASTEXITCODE -ne 0) { throw "smctl windows certsync exited with $LASTEXITCODE" }
}

function Invoke-KasmSign([string[]]$Files, [string]$Description = 'KasmVNC') {
  if (-not $script:KasmSignTool) { throw 'Initialize-KasmSigning was not called' }
  foreach ($f in $Files) {
    if (-not (Test-Path $f)) { throw "nothing to sign at $f" }
    Write-SignLog "sign $f"
    & $script:KasmSignTool sign /sha1 $env:SM_CODE_SIGNING_HASH /fd SHA256 /tr $script:KasmTimestampUrl /td SHA256 `
      /d $Description /du 'https://kasm.com' $f | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "signtool sign $f exited with $LASTEXITCODE" }
    Test-KasmSignature $f
  }
}

# Authenticode policy (/pa), with the timestamp checked; fails on an unsigned
# or untrusted file.
function Test-KasmSignature([string]$File) {
  & $script:KasmSignTool verify /pa /v $File | Out-Host
  if ($LASTEXITCODE -ne 0) { throw "signtool verify $File exited with $LASTEXITCODE" }
  $sig = Get-AuthenticodeSignature $File
  if ($sig.Status -ne 'Valid') { throw "$File signature status $($sig.Status)" }
  if (-not $sig.TimeStamperCertificate) { throw "$File has no timestamp" }
  Write-SignLog ("verified {0}: {1}; timestamp by {2}" -f (Split-Path $File -Leaf), $sig.SignerCertificate.Subject, $sig.TimeStamperCertificate.Subject)
}

function Remove-KasmSigning {
  if ($script:KasmSignDir -and (Test-Path $script:KasmSignDir)) {
    Remove-Item -Recurse -Force $script:KasmSignDir -ErrorAction SilentlyContinue
  }
  Remove-Item Env:\SM_CLIENT_CERT_FILE -ErrorAction SilentlyContinue
}
