@echo off
rem Builds the credential provider PoC with the static C runtime (/MT):
rem LogonUI loads the DLL from System32's search path, not from the
rem KasmVNC folder, so it cannot rely on app-local CRT DLLs.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul || exit /b 1
cd /d "%~dp0" || exit /b 1
if not exist out mkdir out
set CFLAGS=/nologo /EHsc /O2 /W4 /WX /MT /std:c++17 /DUNICODE /D_UNICODE /Zi
cl %CFLAGS% /LD KasmCredProvPoc.cpp /Fo:out\ /Fd:out\KasmCredProvPoc.pdb /Fe:out\KasmCredProvPoc.dll /link /DEF:KasmCredProvPoc.def secur32.lib advapi32.lib ole32.lib || exit /b 2
cl %CFLAGS% kasmsso-poc-server.cpp /Fo:out\ /Fd:out\kasmsso-poc-server.pdb /Fe:out\kasmsso-poc-server.exe /link advapi32.lib || exit /b 3
echo POC_BUILD_OK
