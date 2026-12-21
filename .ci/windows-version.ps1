# Version of a Windows build, shared by .ci/windows-build.ps1 (stamped into
# the programs' version resources) and .ci/windows-msi.ps1 (the MSI
# ProductVersion), so both always agree. Dot-source this file.
#
# Same rule as .ci/next_release_version, which names the zip: release/X.Y.Z
# branches build X.Y.Z, other refs the highest vX.Y.Z tag plus one patch, or
# .ci/base_version when that is higher.
# MSI upgrades compare only the first three fields; the fourth is the
# pipeline IID, so builds of one version can be told apart. Outside CI the
# fourth field is 0.
function Get-KasmWindowsVersion([string]$RepoRoot) {
  if ($env:CI_COMMIT_REF_NAME -match '^release/(\d+)\.(\d+)\.(\d+)$') {
    $major = [int]$Matches[1]; $minor = [int]$Matches[2]; $patch = [int]$Matches[3]
  } else {
    $tags = & git -C $RepoRoot tag --list 'v*'
    if ($LASTEXITCODE -ne 0) { throw "git tag failed; pass the version explicitly" }
    $latest = $tags | Where-Object { $_ -match '^v\d+\.\d+\.\d+$' } |
      ForEach-Object { [version]$_.Substring(1) } | Sort-Object -Descending | Select-Object -First 1
    if (-not $latest) { throw "No vX.Y.Z tag found; pass the version explicitly" }
    $major = $latest.Major; $minor = $latest.Minor; $patch = $latest.Build + 1
    $baseFile = Join-Path $RepoRoot '.ci/base_version'
    if (Test-Path $baseFile) {
      $base = [version](Get-Content $baseFile -Raw).Trim()
      if ($base -gt [version]"$major.$minor.$patch") {
        $major = $base.Major; $minor = $base.Minor; $patch = $base.Build
      }
    }
  }
  if ($major -gt 255 -or $minor -gt 255 -or $patch -gt 65535) {
    throw "version $major.$minor.$patch exceeds MSI limits (255.255.65535)"
  }
  $build = 0
  if ($env:CI_PIPELINE_IID) { $build = [int]$env:CI_PIPELINE_IID % 65536 }
  return "$major.$minor.$patch.$build"
}
