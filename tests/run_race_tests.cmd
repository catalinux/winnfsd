@echo off
setlocal
pushd "%~dp0.."
where cl >nul 2>nul
if errorlevel 1 (
    echo Run this script from a Visual Studio Developer Command Prompt.
    popd
    exit /b 1
)
set "TEST_BUILD_DIR=build-codex\race-tests"
if not exist "%TEST_BUILD_DIR%" mkdir "%TEST_BUILD_DIR%"
cl /nologo /EHsc /std:c++14 /MT /DWINNFSD_RACE_TEST /Fe:%TEST_BUILD_DIR%\nfs_race_test.exe /Fo:%TEST_BUILD_DIR%\ tests\nfs_setattr_race_test.cpp src\NFS3Prog.cpp src\FileTable.cpp src\FileTree.cpp src\conv.cpp src\RPCProg.cpp src\SocketStream.cpp /link ws2_32.lib shlwapi.lib
if not "%errorlevel%"=="0" goto fail
"%TEST_BUILD_DIR%\nfs_race_test.exe"
if not "%errorlevel%"=="0" goto fail
cl /nologo /EHsc /std:c++14 /MT /DWINNFSD_STORAGE_TEST /Fe:%TEST_BUILD_DIR%\nfs_storage_test.exe /Fo:%TEST_BUILD_DIR%\ tests\nfs_storage_test.cpp src\NFS3Prog.cpp src\FileTable.cpp src\FileTree.cpp src\conv.cpp src\RPCProg.cpp src\SocketStream.cpp /link ws2_32.lib shlwapi.lib
if not "%errorlevel%"=="0" goto fail
"%TEST_BUILD_DIR%\nfs_storage_test.exe"
if not "%errorlevel%"=="0" goto fail
rem Relink the same test with Japanese ANSI encoding for this process only.
link /nologo /manifest:embed /manifestinput:tests\cp932.manifest /out:%TEST_BUILD_DIR%\cp932.exe %TEST_BUILD_DIR%\nfs_storage_test.obj %TEST_BUILD_DIR%\NFS3Prog.obj %TEST_BUILD_DIR%\FileTable.obj %TEST_BUILD_DIR%\FileTree.obj %TEST_BUILD_DIR%\conv.obj %TEST_BUILD_DIR%\RPCProg.obj %TEST_BUILD_DIR%\SocketStream.obj ws2_32.lib shlwapi.lib
if not "%errorlevel%"=="0" goto fail
"%TEST_BUILD_DIR%\cp932.exe" --cp932
if not "%errorlevel%"=="0" goto fail
cl /nologo /EHsc /std:c++14 /MT /DWINNFSD_RACE_TEST /Fe:%TEST_BUILD_DIR%\socket_test.exe /Fo:%TEST_BUILD_DIR%\ tests\socket_callback_test.cpp src\Socket.cpp src\SocketStream.cpp src\ServerSocket.cpp /link ws2_32.lib
if not "%errorlevel%"=="0" goto fail
"%TEST_BUILD_DIR%\socket_test.exe"
if not "%errorlevel%"=="0" goto fail
popd
exit /b 0
:fail
popd
exit /b 1
