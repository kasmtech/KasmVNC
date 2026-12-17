<#
.SYNOPSIS
  Build the KasmVNC Windows MSI from a cmake install tree.

.DESCRIPTION
  Used on the install tree of .ci/windows-build.ps1 (CI: the unpacked zip)
  or of `cmake --install` (local). Design: win/docs/msi-installer.md. Steps:
    1. Read the MSVC linker version from kasmvncserver.exe: the MSI
       requires a VC++ runtime at least that new.
    2. Get WiX: the version pinned in win/installer/.config/dotnet-tools.json
       (dotnet tool install --tool-path under -WorkDir), or -WixExe.
    3. wix build win/installer/Package.wxs, then a SHA-256 file.

  WiX 6 and later binaries come under the Open Source Maintenance Fee EULA,
  which WiX 7 makes you accept before building. Accepting it is Kasm's
  decision (legal, msi-installer.md 7.1), so this script never accepts it on
  its own: set WIX_OSMF_EULA=wix7 (a CI/CD variable once approved) to pass
  -acceptEula wix7.

  Output in -OutDir: kasmvncserver_windows_x64.msi (+ .sha256).
  Exit codes: 0 success, 1 any failure (the failing step is logged).

.PARAMETER InstallDir
  The cmake install tree (kasmvncserver.exe, DLLs, www, policy, licenses).

.PARAMETER DriverDir
  Folder with KasmVirtualDisplay.inf, .dll and .cat. Empty builds an MSI
  without the Virtual Display feature.

.PARAMETER ProductVersion
  x.y.z[.n]. Default: the latest vX.Y.Z tag when HEAD is on it, otherwise
  the next patch version, with CI_PIPELINE_IID as the fourth field.

.PARAMETER WixExe
  A wix.exe to use instead of the pinned .NET tool (for example WiX 5,
  which has no OSMF EULA, to check the source locally).

.PARAMETER WixExtensionVersion
  Version of the WiX extensions; must match the wix.exe. Default: the
  pinned tool version.
#>
[CmdletBinding()]
param(
  [string]$InstallDir = 'build-win-ci\install',
  [string]$DriverDir = '',
  [string]$OutDir = 'output\windows_x64',
  [string]$WorkDir = 'build-win-ci\msi',
  [string]$ProductVersion = '',
  [string]$WixExe = '',
  [string]$WixExtensionVersion = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$RepoRoot = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..')).Path
function Resolve-RepoPath([string]$Path) {
  if (-not $Path) { return $Path }
  if ([System.IO.Path]::IsPathRooted($Path)) { return $Path }
  return (Join-Path $RepoRoot $Path)
}
$InstallDir = Resolve-RepoPath $InstallDir
$DriverDir = Resolve-RepoPath $DriverDir
$OutDir = Resolve-RepoPath $OutDir
$WorkDir = Resolve-RepoPath $WorkDir
$InstallerDir = Join-Path $RepoRoot 'win\installer'

function Write-Log([string]$Message) {
  Write-Host ("{0} windows-msi: {1}" -f (Get-Date -Format 'yyyy-MM-ddTHH:mm:ssK'), $Message)
}

function Invoke-Native([string]$Exe, [string[]]$Arguments) {
  Write-Log ("run: {0} {1}" -f $Exe, ($Arguments -join ' '))
  & $Exe @Arguments | Out-Host
  if ($LASTEXITCODE -ne 0) { throw ("{0} exited with {1}" -f $Exe, $LASTEXITCODE) }
}

# Programs built with MSVC 14.N need a VC++ runtime of 14.N or newer. The
# linker writes its version (14.N) into the PE optional header, so read it
# from the built exe: no Visual Studio is needed to package.
function Get-VcRuntimeMinVersion([string]$Exe) {
  $bytes = [System.IO.File]::ReadAllBytes($Exe)
  $pe = [BitConverter]::ToInt32($bytes, 0x3C)
  if ([BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550) { throw "$Exe is not a PE file" }
  $major = $bytes[$pe + 24 + 2]; $minor = $bytes[$pe + 24 + 3]
  if ($major -ne 14) { throw "$Exe was linked by MSVC linker $major.$minor, expected 14.x" }
  return "14.$minor.0.0"
}

# Same rule as .ci/next_release_version, which names the zip: release/X.Y.Z
# branches build X.Y.Z, other refs the highest vX.Y.Z tag plus one patch.
# MSI upgrades compare only the first three fields; the fourth is the
# pipeline IID, so builds of one version can be told apart.
function Get-DefaultProductVersion {
  if ($env:CI_COMMIT_REF_NAME -match '^release/(\d+)\.(\d+)\.(\d+)$') {
    $major = [int]$Matches[1]; $minor = [int]$Matches[2]; $patch = [int]$Matches[3]
  } else {
    $tags = & git -C $RepoRoot tag --list 'v*'
    if ($LASTEXITCODE -ne 0) { throw "git tag failed; pass -ProductVersion" }
    $latest = $tags | Where-Object { $_ -match '^v\d+\.\d+\.\d+$' } |
      ForEach-Object { [version]$_.Substring(1) } | Sort-Object -Descending | Select-Object -First 1
    if (-not $latest) { throw "No vX.Y.Z tag found; pass -ProductVersion" }
    $major = $latest.Major; $minor = $latest.Minor; $patch = $latest.Build + 1
  }
  if ($major -gt 255 -or $minor -gt 255 -or $patch -gt 65535) { throw "version $major.$minor.$patch exceeds MSI limits (255.255.65535)" }
  $build = 0
  if ($env:CI_PIPELINE_IID) { $build = [int]$env:CI_PIPELINE_IID % 65536 }
  return "$major.$minor.$patch.$build"
}

function Get-PinnedWixVersion {
  $manifest = Get-Content (Join-Path $InstallerDir '.config\dotnet-tools.json') -Raw | ConvertFrom-Json
  return $manifest.tools.wix.version
}

# The pinned wix .NET tool goes into a tool path under -WorkDir, so wix
# runs from -WorkDir, where `wix extension add` caches the extensions.
function Get-Wix([string]$Version) {
  if ($WixExe) {
    if (-not (Test-Path $WixExe)) { throw "wix.exe not found at $WixExe" }
    return (Resolve-Path $WixExe).Path
  }
  $toolPath = Join-Path $WorkDir 'tools'
  $exe = Join-Path $toolPath 'wix.exe'
  if (Test-Path $exe) {
    $have = (& $exe --version 2>$null | Select-Object -First 1)
    if ($have -like "$Version*") { return $exe }
    Invoke-Native 'dotnet' @('tool', 'uninstall', 'wix', '--tool-path', $toolPath)
  }
  Invoke-Native 'dotnet' @('tool', 'install', 'wix', '--version', $Version, '--tool-path', $toolPath)
  return $exe
}

try {
  foreach ($f in 'kasmvncserver.exe', 'KasmVNCCredentialProvider.dll', 'kasmvnc-events.man', 'www\index.html',
                 'policy\KasmVNC.admx', 'policy\en-US\KasmVNC.adml') {
    if (-not (Test-Path (Join-Path $InstallDir $f))) { throw "install tree $InstallDir is missing $f" }
  }
  if ($DriverDir) {
    foreach ($f in 'KasmVirtualDisplay.inf', 'KasmVirtualDisplay.dll', 'KasmVirtualDisplay.cat') {
      if (-not (Test-Path (Join-Path $DriverDir $f))) { throw "driver folder $DriverDir is missing $f" }
    }
  } else {
    Write-Log "no -DriverDir: building without the Virtual Display feature"
  }

  $vcMin = Get-VcRuntimeMinVersion (Join-Path $InstallDir 'kasmvncserver.exe')
  if (-not $ProductVersion) { $ProductVersion = Get-DefaultProductVersion }
  Write-Log "product version $ProductVersion; requires VC++ runtime $vcMin or newer"

  $pinned = Get-PinnedWixVersion
  if (-not $WixExtensionVersion) { $WixExtensionVersion = $pinned }
  $eula = @()
  if ($WixExtensionVersion -match '^7\.') {
    if ($env:WIX_OSMF_EULA -ne 'wix7') {
      throw "WiX 7 requires accepting the OSMF EULA. That is Kasm's decision (win/docs/msi-installer.md 7.1); once approved, set WIX_OSMF_EULA=wix7"
    }
    $eula = @('-acceptEula', 'wix7')
  }
  $wix = Get-Wix $pinned

  New-Item -ItemType Directory -Force -Path $WorkDir, $OutDir | Out-Null
  $msi = Join-Path $OutDir 'kasmvncserver_windows_x64.msi'
  Remove-Item -Force -ErrorAction SilentlyContinue $msi, "$msi.sha256"
  $extensions = 'WixToolset.Util.wixext', 'WixToolset.Firewall.wixext', 'WixToolset.UI.wixext'
  $wixArgs = @('build', '-arch', 'x64')
  foreach ($e in $extensions) { $wixArgs += @('-ext', $e) }
  $wixArgs += @('-d', "InstallDir=$InstallDir", '-d', "ProductVersion=$ProductVersion", '-d', "VcRuntimeMinVersion=$vcMin")
  if ($DriverDir) { $wixArgs += @('-d', "DriverDir=$DriverDir") }
  $wixArgs += $eula
  $wixArgs += @('-intermediatefolder', (Join-Path $WorkDir 'obj'), '-o', $msi, (Join-Path $InstallerDir 'Package.wxs'))

  # wix caches extensions in .wix\extensions of the current directory.
  Push-Location $WorkDir
  try {
    Invoke-Native $wix (@('extension', 'add') + ($extensions | ForEach-Object { "$_/$WixExtensionVersion" }) + $eula)
    Invoke-Native $wix $wixArgs
  } finally { Pop-Location }

  $hash = (Get-FileHash -Algorithm SHA256 $msi).Hash.ToLowerInvariant()
  Set-Content -Encoding ascii -NoNewline -Path "$msi.sha256" -Value ("{0}  {1}`n" -f $hash, (Split-Path $msi -Leaf))
  Write-Log ("built {0} sha256={1}" -f (Split-Path $msi -Leaf), $hash)
  exit 0
}
catch {
  Write-Log ("FAILED: {0}" -f $_.Exception.Message)
  exit 1
}
