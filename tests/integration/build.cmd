@echo off
setlocal DisableDelayedExpansion
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%vswhere%" exit /b 1
set "vs="
for /f "usebackq delims=" %%i in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%i"
if not defined vs exit /b 1
call "%vs%\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
set "libs=ws2_32.lib shlwapi.lib user32.lib"
cl /nologo /EHsc /std:c++14 /MT /O2 /MP4 /DNDEBUG /DWINNFSD_TEST_PORT_OFFSET=%WINNFSD_TEST_PORT_OFFSET% /Fe:WinNFSd.exe src\*.cpp /link %libs% || exit /b 1
link /nologo /out:WinNFSd932.exe /manifest:embed /manifestinput:tests\cp932.manifest *.obj %libs% || exit /b 1
