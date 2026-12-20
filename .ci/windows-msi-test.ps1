<#
.SYNOPSIS
  Install, check and uninstall the KasmVNC MSI on a disposable Windows VM.

.DESCRIPTION
  For the hosted CI runner, which gives each job a new elevated VM. It
  changes the machine (service, group, firewall rules, event provider,
  credential provider), so never run it on a workstation.

    1. msiexec /i /qn with a verbose log.
    2. Check: files, service (auto start, running), KasmVNC Users group,
       event provider, firewall rules on Domain and Private only, ACLs of
       the install and data folders.
    3. msiexec /x /qn PURGEDATA=1, then check everything is gone.

  Logs go to -LogDir. Exit codes: 0 pass, 1 a check or msiexec failed.
#>
[CmdletBinding()]
param(
  [string]$Msi = 'output\windows_x64\kasmvncserver_windows_x64.msi',
  [string]$LogDir = 'output\windows_x64\msi-test'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$Msi = (Resolve-Path $Msi).Path
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
$LogDir = (Resolve-Path $LogDir).Path
$failures = New-Object System.Collections.Generic.List[string]
$installDir = Join-Path $env:ProgramFiles 'KasmVNC'
$dataDir = Join-Path $env:ProgramData 'KasmVNC'

function Write-Log([string]$Message) {
  Write-Host ("{0} windows-msi-test: {1}" -f (Get-Date -Format 'yyyy-MM-ddTHH:mm:ssK'), $Message)
}

function Test-Check([string]$Name, [scriptblock]$Check) {
  try {
    if (& $Check) { Write-Log "ok   $Name"; return }
    $failures.Add($Name); Write-Log "FAIL $Name"
  } catch {
    $failures.Add($Name); Write-Log ("FAIL {0}: {1}" -f $Name, $_.Exception.Message)
  }
}

function Invoke-Msiexec([string[]]$Arguments, [string]$Log) {
  Write-Log ("msiexec {0}" -f ($Arguments -join ' '))
  $p = Start-Process msiexec.exe -Wait -PassThru -ArgumentList ($Arguments + @('/qn', '/norestart', '/l*v', "`"$Log`""))
  # 3010: success, restart required.
  if ($p.ExitCode -ne 0 -and $p.ExitCode -ne 3010) { throw "msiexec exited with $($p.ExitCode); see $Log" }
}

# Published names (oemNN.inf) of Kasm Virtual Display packages in the driver
# store. The original INF name is not localised, unlike pnputil's labels.
function Get-KvdDriverPackages {
  return @(Get-ChildItem (Join-Path $env:WINDIR 'INF') -Filter 'oem*.inf' |
    Where-Object { Select-String -Quiet -Path $_.FullName -Pattern 'KasmVirtualDisplay' } |
    ForEach-Object { $_.Name })
}

function Get-LocalGroupSafe([string]$Name) {
  return Get-LocalGroup -Name $Name -ErrorAction SilentlyContinue
}

try {
  Invoke-Msiexec @('/i', "`"$Msi`"") (Join-Path $LogDir 'install.log')

  Test-Check 'server exe installed' { Test-Path (Join-Path $installDir 'kasmvncserver.exe') }
  Test-Check 'web client installed' { Test-Path (Join-Path $installDir 'www\index.html') }
  Test-Check 'service is automatic' { (Get-Service KasmVNC).StartType -eq 'Automatic' }
  Test-Check 'service is running' {
    $svc = Get-Service KasmVNC
    $svc.WaitForStatus('Running', [TimeSpan]::FromSeconds(30)); $true
  }
  Test-Check 'service runs as LocalSystem' {
    (Get-CimInstance Win32_Service -Filter "Name='KasmVNC'").StartName -eq 'LocalSystem'
  }
  Test-Check 'service restarts on failure' { (& sc.exe qfailure KasmVNC | Out-String) -match 'RESTART' }
  Test-Check 'group KasmVNC Users exists' { $null -ne (Get-LocalGroupSafe 'KasmVNC Users') }
  Test-Check 'event provider registered' { (& wevtutil.exe gp KasmVNC | Out-String) -match 'KasmVNC/Admin' }
  Test-Check 'firewall rules Domain and Private only' {
    $rules = @(Get-NetFirewallApplicationFilter -Program (Join-Path $installDir 'kasmvncserver.exe') | Get-NetFirewallRule)
    $rules.Count -gt 0 -and -not ($rules | Where-Object { $_.Enabled -eq 'True' -and $_.Profile.ToString() -match 'Public|Any' })
  }
  Test-Check 'users cannot write the install folder' {
    -not ((Get-Acl $installDir).Access | Where-Object {
      $_.IdentityReference -match 'Users$' -and $_.FileSystemRights.ToString() -match 'Write|Modify|FullControl' })
  }
  Test-Check 'users cannot read the data folder' {
    -not ((Get-Acl $dataDir).Access | Where-Object { $_.IdentityReference -match 'Users$|Everyone' })
  }
  Test-Check 'credential provider registered' {
    Test-Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{561449E1-928A-4C0A-8C97-EB63773BE1B4}'
  }
  $withDriver = Test-Path (Join-Path $installDir 'driver\KasmVirtualDisplay.inf')
  Write-Log ("MSI built with the Virtual Display driver: {0}" -f $withDriver)
  if ($withDriver) {
    Test-Check 'driver package in the driver store' { @(Get-KvdDriverPackages).Count -gt 0 }
  }
  Copy-Item -ErrorAction SilentlyContinue (Join-Path $dataDir 'logs\service.log') (Join-Path $LogDir 'service.log')
  Get-WinEvent -LogName 'KasmVNC/Admin' -MaxEvents 20 -ErrorAction SilentlyContinue |
    Format-Table -AutoSize TimeCreated, Id, LevelDisplayName, Message | Out-String -Width 200 |
    Set-Content (Join-Path $LogDir 'admin-events.txt')

  Invoke-Msiexec @('/x', "`"$Msi`"", 'PURGEDATA=1') (Join-Path $LogDir 'uninstall.log')

  Test-Check 'service removed' { $null -eq (Get-Service KasmVNC -ErrorAction SilentlyContinue) }
  Test-Check 'install folder removed' { -not (Test-Path $installDir) }
  Test-Check 'data folder purged' { -not (Test-Path $dataDir) }
  Test-Check 'empty group removed' { $null -eq (Get-LocalGroupSafe 'KasmVNC Users') }
  Test-Check 'event provider unregistered' {
    # wevtutil reports the missing provider on stderr; keep it out of
    # PowerShell, where stderr under ErrorAction Stop would throw.
    & cmd.exe /c "wevtutil.exe gp KasmVNC >nul 2>&1"; $LASTEXITCODE -ne 0
  }
  Test-Check 'credential provider unregistered' {
    -not (Test-Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{561449E1-928A-4C0A-8C97-EB63773BE1B4}')
  }
  if ($withDriver) {
    Test-Check 'driver packages removed from the driver store' { @(Get-KvdDriverPackages).Count -eq 0 }
  }
} catch {
  $failures.Add('msiexec'); Write-Log ("FAILED: {0}" -f $_.Exception.Message)
}

if ($failures.Count -gt 0) {
  Write-Log ("{0} check(s) failed: {1}" -f $failures.Count, ($failures -join '; '))
  exit 1
}
Write-Log 'all checks passed'
exit 0
