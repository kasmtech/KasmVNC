# Removes the KasmVNC credential provider PoC. Run elevated.
# Removing the registry keys is what disables it; LogonUI may keep the DLL
# loaded until it restarts, so a locked file is deleted at the next reboot.
$ErrorActionPreference = 'Continue'
$clsid = '{E6EA68DB-366A-4B50-9935-AE133F53269A}'
$dest = 'C:\Program Files\KasmVNC\poc'

Remove-Item -Recurse -Force "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$clsid" -ErrorAction SilentlyContinue
Remove-Item -Recurse -Force "HKLM:\SOFTWARE\Classes\CLSID\$clsid" -ErrorAction SilentlyContinue

if (Test-Path $dest) {
    try {
        Remove-Item -Recurse -Force $dest -ErrorAction Stop
    } catch {
        Add-Type -Namespace Kasm -Name Mv -MemberDefinition '[DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool MoveFileEx(string a, string b, int f);'
        Get-ChildItem $dest | ForEach-Object { [Kasm.Mv]::MoveFileEx($_.FullName, $null, 4) | Out-Null }
        [Kasm.Mv]::MoveFileEx($dest, $null, 4) | Out-Null
        Write-Output "files in use; scheduled for deletion at reboot"
    }
}
Remove-Item -Force 'C:\ProgramData\KasmVNC\cp-poc-disable' -ErrorAction SilentlyContinue
Write-Output 'uninstalled (log kept: C:\ProgramData\KasmVNC\cp-poc.log)'
