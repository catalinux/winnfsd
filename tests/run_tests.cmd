@echo off
setlocal DisableDelayedExpansion
if /i "%~1"=="--storage-win32" (
    call :setup_msvc 32
) else (
    where cl.exe >nul 2>nul || call :setup_msvc 64
)
if errorlevel 1 exit /b 1
pushd "%~dp0.." || exit /b 1
rem Set WINNFSD_TEST_WORKDIR to exercise a specific filesystem.
if not defined WINNFSD_TEST_WORKDIR set "WINNFSD_TEST_WORKDIR=%TEMP%"
if not defined WINNFSD_TEST_WORKDIR (popd & exit /b 1)
rem Claim the entire run with one mkdir. Never reuse another run's files.
set /a attempt=0
:reserve
set /a attempt+=1
for %%D in ("%WINNFSD_TEST_WORKDIR%") do set "fixture=%%~fD\winnfsd-%RANDOM%-%RANDOM%-%attempt%"
mkdir "%fixture%" 2>nul && goto reserved
if exist "%fixture%" if %attempt% lss 10 goto reserve
echo Cannot create test workspace "%fixture%" 1>&2
popd
exit /b 1

:reserved
set "out=%fixture%\bin"
mkdir "%out%" || (popd & exit /b 1)
mkdir "%fixture%\build-codex" || (popd & exit /b 1)
echo Test workspace "%fixture%"

set "files=src\FileTable.cpp src\FileTree.cpp src\conv.cpp"
set "rpc=%files% src\RPCProg.cpp src\SocketStream.cpp"
set "nfs=src\NFS3Prog.cpp %rpc%"
set "libs=ws2_32.lib shlwapi.lib"
set /a total=0, passed=0
if /i "%~1"=="--storage-win32" goto storage
if /i "%~1"=="--race-only" goto race
call :run file_table_test "/DWINNFSD_TABLE_TEST %files%"
call :run mount_policy_test "/DWINNFSD_MOUNT_TEST src\MountProg.cpp %rpc%"
:race
call :run nfs_setattr_race_test "/DWINNFSD_RACE_TEST %nfs%"
:storage
call :run nfs_storage_test "/DWINNFSD_STORAGE_TEST /DWINNFSD_RPC_TEST %nfs% src\RPCServer.cpp src\Socket.cpp src\NFSProg.cpp src\PortmapProg.cpp"
if /i "%~1"=="--storage-win32" goto summary
call :run socket_callback_test "/DWINNFSD_RACE_TEST src\Socket.cpp src\SocketStream.cpp src\ServerSocket.cpp src\DatagramSocket.cpp"

:summary
echo.
echo %passed%/%total% suites passed
rem Remove only this run's build products. Keep failed test data for diagnosis.
del /q "%out%\*.obj" "%out%\*.exe" 2>nul
rd "%out%" 2>nul
rd "%fixture%\build-codex" 2>nul
rd "%fixture%" 2>nul
if exist "%fixture%\" echo Retained test files in "%fixture%"
popd
if not "%passed%"=="%total%" exit /b 1
exit /b 0

:run
set /a total+=1
echo.
echo [BUILD] %1
cl /nologo /EHsc /std:c++14 /MT /Fe:"%out%\%1.exe" /Fo:"%out%"\ %~2 tests\%1.cpp /link %libs%
if not "%errorlevel%"=="0" goto failed
echo [RUN] %1
call :execute %1
if not "%errorlevel%"=="0" goto failed
if "%1"=="file_table_test" (
    call :execute %1 --remote-sweep
    if errorlevel 1 goto failed
)
if not "%1"=="nfs_storage_test" goto passed
if defined WINNFSD_TEST_UNC_ROOT (
    call :execute %1 --creation-share
    if errorlevel 1 goto failed
)
if defined WINNFSD_RESTRICTED_UNC_ROOT (
    call :execute %1 --restricted-creation-share
    if errorlevel 1 goto failed
)

rem Relink the same storage test with Japanese ANSI encoding for this process only.
echo [RUN] %1 --cp932
link /nologo /manifest:embed /manifestinput:tests\cp932.manifest /out:"%out%\cp932.exe" ^
    "%out%\nfs_storage_test.obj" "%out%\NFS3Prog.obj" "%out%\FileTable.obj" "%out%\FileTree.obj" ^
    "%out%\conv.obj" "%out%\RPCProg.obj" "%out%\SocketStream.obj" "%out%\RPCServer.obj" "%out%\Socket.obj" ^
    "%out%\NFSProg.obj" "%out%\PortmapProg.obj" %libs%
if not "%errorlevel%"=="0" goto failed
call :execute cp932 --cp932
if not "%errorlevel%"=="0" goto failed
:passed
echo [PASS] %1
set /a passed+=1
exit /b 0
:failed
echo [FAIL] %1 ^(exit %errorlevel%^)
exit /b 1

:execute
pushd "%fixture%" || exit /b 1
bin\%1.exe %2
set "rc=%errorlevel%"
popd
exit /b %rc%

:setup_msvc
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%vswhere%" goto no_msvc
for /f "usebackq delims=" %%i in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    call "%%i\VC\Auxiliary\Build\vcvars%1.bat"
    exit /b
)
:no_msvc
echo MSVC not found. Run this script from a Visual Studio Developer Command Prompt.
exit /b 1
