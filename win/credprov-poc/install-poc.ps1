# Installs the KasmVNC credential provider PoC. Run elevated, from the folder
# holding KasmCredProvPoc.dll and kasmsso-poc-server.exe. Undo with
# uninstall-poc.ps1 (see README.md for recovery if LogonUI misbehaves).
$ErrorActionPreference = 'Stop'
$clsid = '{E6EA68DB-366A-4B50-9935-AE133F53269A}'
$dest = 'C:\Program Files\KasmVNC\poc'
$src = $PSScriptRoot

foreach ($f in 'KasmCredProvPoc.dll', 'kasmsso-poc-server.exe') {
    if (-not (Test-Path (Join-Path $src $f))) { throw "missing $f in $src" }
}

# Windows allows one restore point per 24 h by default and only warns when
# it skips one, so report what actually exists.
$before = @(Get-ComputerRestorePoint -ErrorAction SilentlyContinue).Count
try {
    Checkpoint-Computer -Description 'Before KasmVNC credential provider PoC' -RestorePointType MODIFY_SETTINGS -WarningAction SilentlyContinue
} catch {
    Write-Output "restore point: failed ($($_.Exception.Message))"
}
$last = Get-ComputerRestorePoint -ErrorAction SilentlyContinue | Select-Object -Last 1
if (@(Get-ComputerRestorePoint -ErrorAction SilentlyContinue).Count -gt $before) {
    Write-Output "restore point: created ($($last.SequenceNumber))"
} elseif ($last) {
    Write-Output "restore point: skipped; newest is $($last.SequenceNumber) '$($last.Description)' from $($last.ConvertToDateTime($last.CreationTime))"
} else {
    Write-Output 'restore point: none available (System Protection off?)'
}

New-Item -ItemType Directory -Force $dest | Out-Null
New-Item -ItemType Directory -Force 'C:\ProgramData\KasmVNC' | Out-Null
Copy-Item (Join-Path $src 'KasmCredProvPoc.dll') $dest -Force
Copy-Item (Join-Path $src 'kasmsso-poc-server.exe') $dest -Force

$com = "HKLM:\SOFTWARE\Classes\CLSID\$clsid"
New-Item -Force $com | Out-Null
Set-ItemProperty $com -Name '(default)' -Value 'KasmVNC credential provider PoC'
New-Item -Force "$com\InprocServer32" | Out-Null
Set-ItemProperty "$com\InprocServer32" -Name '(default)' -Value (Join-Path $dest 'KasmCredProvPoc.dll')
Set-ItemProperty "$com\InprocServer32" -Name 'ThreadingModel' -Value 'Apartment'

$cp = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$clsid"
New-Item -Force $cp | Out-Null
Set-ItemProperty $cp -Name '(default)' -Value 'KasmVNC credential provider PoC'

Write-Output "installed to $dest; kill switch: C:\ProgramData\KasmVNC\cp-poc-disable; log: C:\ProgramData\KasmVNC\cp-poc.log"
