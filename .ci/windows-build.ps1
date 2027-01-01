<#
.SYNOPSIS
  Build and package the KasmVNC Windows server (kasmvncserver.exe).

.DESCRIPTION
  Used by the windows_x64_build CI job on GitLab.com hosted Windows runners
  and runnable locally from PowerShell. Steps:
    1. Enter a Visual Studio x64 developer environment (VS 2022 or newer).
    2. Fetch vcpkg at the builtin-baseline pinned in win/vcpkg.json and
       select its binary and download caches (see Set-VcpkgCaches).
    3. Configure, build and install with CMake + Ninja.
    4. Smoke-check the installed server and zip it with its symbols.

  Outputs in -OutDir:
    kasmvncserver_windows_x64.zip         the installable folder
    kasmvncserver_windows_x64.pdb.zip     PDBs for reading crash dumps
    *.sha256                              checksums of both

  Exit codes: 0 success, 1 any failure (the failing step is logged).

.PARAMETER WwwDir
  Built web client (folder containing index.html). CI extracts it from the
  build_www artifact into builder/www.

.PARAMETER VcpkgRoot
  Existing vcpkg checkout to use instead of fetching the pinned baseline.

.PARAMETER Version
  major.minor.patch.build stamped into the programs' version resources (and
  so the MSI's version, see .ci/windows-msi.ps1). Default: the rule in
  .ci/windows-version.ps1.

.PARAMETER Commit
  Commit shown in the product version. Default: CI_COMMIT_SHORT_SHA, else
  git rev-parse --short HEAD.

.PARAMETER Triplet
  vcpkg triplet for the dependencies. The default, from win/triplets, builds
  release-only ports: a RelWithDebInfo server never links the debug half.
#>
[CmdletBinding()]
param(
  # Defaults are relative to the repository root, resolved below
  # ($PSScriptRoot is empty in parameter defaults on Windows PowerShell 5.1).
  [string]$WwwDir = 'builder\www',
  [string]$OutDir = 'output\windows_x64',
  [string]$BuildDir = 'build-win-ci',
  [string]$VcpkgRoot = '',
  [string]$VcpkgCacheDir = '.vcpkg-cache',
  [string]$NinjaVersion = '1.12.1',
  [string]$Triplet = 'x64-windows-release',
  [string]$Version = '',
  [string]$Commit = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$RepoRoot = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..')).Path
function Resolve-RepoPath([string]$Path) {
  if ([System.IO.Path]::IsPathRooted($Path)) { return $Path }
  return (Join-Path $RepoRoot $Path)
}
$WwwDir = Resolve-RepoPath $WwwDir
$OutDir = Resolve-RepoPath $OutDir
$BuildDir = Resolve-RepoPath $BuildDir
$VcpkgCacheDir = Resolve-RepoPath $VcpkgCacheDir

function Write-Log([string]$Message) {
  Write-Host ("{0} windows-build: {1}" -f (Get-Date -Format 'yyyy-MM-ddTHH:mm:ssK'), $Message)
}

# Run a native command and fail on a non-zero exit code.
function Invoke-Native([string]$Exe, [string[]]$Arguments) {
  Write-Log ("run: {0} {1}" -f $Exe, ($Arguments -join ' '))
  # Out-Host: keep the tool's output out of callers' return values.
  & $Exe @Arguments | Out-Host
  if ($LASTEXITCODE -ne 0) {
    throw ("{0} exited with {1}" -f $Exe, $LASTEXITCODE)
  }
}

function Enter-VsDevEnvironment {
  $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
  if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found; install Visual Studio with the C++ workload" }
  $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  if (-not $vs) { throw "No Visual Studio installation with the x64 C++ tools was found" }
  Write-Log "Visual Studio: $vs"
  Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
  Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}

function Confirm-Ninja {
  if (Get-Command ninja -ErrorAction SilentlyContinue) { return }
  if (-not (Get-Command choco -ErrorAction SilentlyContinue)) { throw "ninja is not on PATH and Chocolatey is unavailable" }
  Invoke-Native 'choco' @('install', 'ninja', "--version=$NinjaVersion", '-y', '--no-progress')
  $env:PATH = "$env:ProgramData\chocolatey\bin;$env:PATH"
  if (-not (Get-Command ninja -ErrorAction SilentlyContinue)) { throw "ninja still not on PATH after install" }
}

# vcpkg checked out at exactly the manifest's builtin-baseline, so dependency
# versions match local builds regardless of the runner's preinstalled vcpkg.
function Get-VcpkgBaseline {
  $manifest = Get-Content (Join-Path $RepoRoot 'win\vcpkg.json') -Raw | ConvertFrom-Json
  $baseline = $manifest.'builtin-baseline'
  if ($baseline -notmatch '^[0-9a-f]{40}$') { throw "win/vcpkg.json has no valid builtin-baseline" }
  return $baseline
}

function Get-PinnedVcpkg([string]$baseline) {
  $root = Join-Path $RepoRoot '.vcpkg'
  if (-not (Test-Path (Join-Path $root '.git'))) {
    Invoke-Native 'git' @('init', '--quiet', $root)
    Invoke-Native 'git' @('-C', $root, 'remote', 'add', 'origin', 'https://github.com/microsoft/vcpkg.git')
  }
  Invoke-Native 'git' @('-C', $root, 'fetch', '--quiet', '--depth', '1', 'origin', $baseline)
  Invoke-Native 'git' @('-C', $root, 'checkout', '--quiet', '--force', $baseline)
  if (-not (Test-Path (Join-Path $root 'vcpkg.exe'))) {
    Invoke-Native (Join-Path $root 'bootstrap-vcpkg.bat') @('-disableMetrics')
  }
  return $root
}

# In CI, cache in this project's GitLab generic package registry. vcpkg keys
# each binary package by an ABI hash of its port, version, triplet, compiler
# and dependencies, so any branch reuses an identical build and only uploads
# what is missing. Each package is uploaded as soon as it is built, so a run
# that hits the job time limit still keeps its progress for the next run.
# .ci/prune-vcpkg-cache.py removes packages nobody has used recently.
#   vcpkg-bin-<port>/<abi hash>/<triplet>.zip  compiled ports
#   vcpkg-assets/<baseline>/<sha512>           source and tool downloads
# CI_JOB_TOKEN is valid only while the job runs; vcpkg masks it in its logs.
# Outside CI, a local folder is used instead.
function Set-VcpkgCaches([string]$baseline) {
  if ($env:CI_JOB_TOKEN -and $env:CI_API_V4_URL -and $env:CI_PROJECT_ID) {
    $packages = "$env:CI_API_V4_URL/projects/$env:CI_PROJECT_ID/packages/generic"
    $env:VCPKG_BINARY_SOURCES = "clear;http,$packages/vcpkg-bin-{name}/{sha}/{triplet}.zip,readwrite,JOB-TOKEN: $env:CI_JOB_TOKEN"
    $env:X_VCPKG_ASSET_SOURCES = "clear;x-azurl,$packages/vcpkg-assets/$($baseline.Substring(0, 12)),job_token=$env:CI_JOB_TOKEN,readwrite"
    Write-Log "vcpkg caches: $packages (vcpkg-bin-*, vcpkg-assets)"
  }
  else {
    New-Item -ItemType Directory -Force -Path $VcpkgCacheDir | Out-Null
    $env:VCPKG_BINARY_SOURCES = "clear;files,$((Resolve-Path $VcpkgCacheDir).Path),readwrite"
    Write-Log "vcpkg cache: $VcpkgCacheDir"
  }
}

# Every DLL an installed binary imports must be in the install tree, be part
# of Windows, or be the Visual C++ runtime, which is a documented
# prerequisite (win/docs/msi-installer.md, section 4.4). A DLL missing from
# all three is what made clean machines fail with 0xC0000135.
$VcRuntimeDlls = @('vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll', 'msvcp140_atomic_wait.dll')
function Test-Dependencies([string]$Dir) {
  $shipped = @{}
  Get-ChildItem -Path $Dir -Recurse -Include '*.exe', '*.dll' -File | ForEach-Object { $shipped[$_.Name.ToLowerInvariant()] = $true }
  $missing = @(); $runtime = @{}
  foreach ($bin in Get-ChildItem -Path $Dir -Recurse -Include '*.exe', '*.dll' -File) {
    $deps = & dumpbin /nologo /dependents $bin.FullName | Where-Object { $_ -match '^\s+(\S+\.dll)\s*$' } | ForEach-Object { $Matches[1].ToLowerInvariant() }
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed on $($bin.Name)" }
    foreach ($d in $deps) {
      if ($shipped.ContainsKey($d)) { continue }
      if ($VcRuntimeDlls -contains $d) { $runtime[$d] = $true; continue }
      if ($d -like 'api-ms-win-*' -or $d -like 'ext-ms-*') { continue }
      if (Test-Path (Join-Path $env:windir "System32\$d")) { continue }
      $missing += "$($bin.Name) -> $d"
    }
  }
  Write-Log ("prerequisite VC++ runtime DLLs used: {0}" -f (($runtime.Keys | Sort-Object) -join ', '))
  if ($missing) { throw ("DLLs neither shipped nor part of Windows: {0}" -f ($missing -join '; ')) }
}

try {
  Write-Log "repository: $RepoRoot"
  if (-not (Test-Path (Join-Path $WwwDir 'index.html'))) { throw "No built web client at $WwwDir (index.html missing)" }
  $WwwDir = (Resolve-Path $WwwDir).Path

  Enter-VsDevEnvironment
  Confirm-Ninja
  $baseline = Get-VcpkgBaseline
  if (-not $VcpkgRoot) { $VcpkgRoot = Get-PinnedVcpkg $baseline }
  $toolchain = Join-Path $VcpkgRoot 'scripts\buildsystems\vcpkg.cmake'
  if (-not (Test-Path $toolchain)) { throw "vcpkg toolchain not found at $toolchain" }

  Set-VcpkgCaches $baseline
  $env:VCPKG_DISABLE_METRICS = '1'

  . (Join-Path $RepoRoot '.ci\windows-version.ps1')
  if (-not $Version) { $Version = Get-KasmWindowsVersion $RepoRoot }
  if (-not $Commit) { $Commit = $env:CI_COMMIT_SHORT_SHA }
  if (-not $Commit) {
    $Commit = (& git -C $RepoRoot rev-parse --short HEAD)
    if ($LASTEXITCODE -ne 0) { throw "git rev-parse failed; pass -Commit" }
  }
  Write-Log "version $Version ($Commit)"

  $installDir = Join-Path $BuildDir 'install'
  Invoke-Native 'cmake' @(
    '-S', $RepoRoot, '-B', $BuildDir, '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=RelWithDebInfo',
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain",
    "-DVCPKG_MANIFEST_DIR=$(Join-Path $RepoRoot 'win')",
    "-DVCPKG_TARGET_TRIPLET=$Triplet",
    "-DVCPKG_HOST_TRIPLET=$Triplet",
    "-DVCPKG_OVERLAY_TRIPLETS=$(Join-Path $RepoRoot 'win\triplets')",
    '-DCMAKE_POLICY_VERSION_MINIMUM=3.5',
    "-DKASMVNC_WWW_DIR=$WwwDir",
    "-DKASMVNC_WIN_VERSION=$Version",
    "-DKASMVNC_WIN_COMMIT=$Commit")
  Invoke-Native 'cmake' @('--build', $BuildDir, '--target', 'kasmvncserver', 'kasmvncpasswd', 'KasmVNCCredentialProvider')
  if (Test-Path $installDir) { Remove-Item -Recurse -Force $installDir }
  Invoke-Native 'cmake' @('--install', $BuildDir, '--prefix', $installDir)

  # Smoke check: loads every DLL the server links against.
  foreach ($f in 'kasmvncserver.exe', 'kasmvncpasswd.exe', 'KasmVNCCredentialProvider.dll',
                 'kasmvnc-events.man', 'kasmvnc_defaults.yaml', 'kasmvnc_windows.yaml', 'www\index.html',
                 'policy\KasmVNC.admx', 'licenses\openssl\copyright') {
    if (-not (Test-Path (Join-Path $installDir $f))) { throw "install tree is missing $f" }
  }
  # Each Kasm program is installed once, at the top level: a copy in a
  # subfolder would ship in the MSI unsigned.
  $strays = @(Get-ChildItem -Path $installDir -Recurse -File -Include 'kasmvncserver.exe', 'kasmvncpasswd.exe', 'KasmVNCCredentialProvider.dll' |
    Where-Object { $_.DirectoryName -ne (Get-Item $installDir).FullName })
  if ($strays) { throw ("install tree has extra copies of Kasm programs: {0}" -f (($strays | ForEach-Object FullName) -join ', ')) }
  Test-Dependencies $installDir
  Invoke-Native (Join-Path $installDir 'kasmvncserver.exe') @('-version')
  foreach ($f in 'kasmvncserver.exe', 'kasmvncpasswd.exe', 'KasmVNCCredentialProvider.dll') {
    $v = (Get-Item (Join-Path $installDir $f)).VersionInfo
    $stamped = '{0}.{1}.{2}.{3}' -f $v.FileMajorPart, $v.FileMinorPart, $v.FileBuildPart, $v.FilePrivatePart
    if ($stamped -ne $Version) { throw "$f has file version $stamped, expected $Version" }
  }

  New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
  $zip = Join-Path $OutDir 'kasmvncserver_windows_x64.zip'
  $pdbZip = Join-Path $OutDir 'kasmvncserver_windows_x64.pdb.zip'
  Remove-Item -Force -ErrorAction SilentlyContinue $zip, $pdbZip
  Compress-Archive -Path (Join-Path $installDir '*') -DestinationPath $zip
  $pdbs = Get-ChildItem -Path (Join-Path $BuildDir 'win') -Filter '*.pdb' -File
  if (-not $pdbs) { throw "no PDB files found under $BuildDir\win" }
  Compress-Archive -Path $pdbs.FullName -DestinationPath $pdbZip
  foreach ($p in $zip, $pdbZip) {
    $hash = (Get-FileHash -Algorithm SHA256 $p).Hash.ToLowerInvariant()
    Set-Content -Encoding ascii -NoNewline -Path "$p.sha256" -Value ("{0}  {1}`n" -f $hash, (Split-Path $p -Leaf))
    Write-Log ("packaged {0} sha256={1}" -f (Split-Path $p -Leaf), $hash)
  }
  Write-Log "done"
  exit 0
}
catch {
  Write-Log ("FAILED: {0}" -f $_.Exception.Message)
  exit 1
}
