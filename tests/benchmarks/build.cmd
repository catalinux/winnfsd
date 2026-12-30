@echo off
setlocal
pushd "%~dp0..\.." || exit /b 1
set "out=build\benchmarks"
if not exist "%out%\" mkdir "%out%" || goto fail
set "sources=src\NFS3Prog.cpp src\FileTable.cpp src\FileTree.cpp src\conv.cpp src\RPCProg.cpp src\SocketStream.cpp"
if /i "%~1"=="profile" (
    cl /nologo /EHsc /std:c++14 /MT /O2 /MP4 /DWINNFSD_STORAGE_TEST /DWINNFSD_PROFILE /Fo:%out%\ /Fe:%out%\perf-profile.exe tests\benchmarks\perf-profile.cpp %sources% /link ws2_32.lib shlwapi.lib || goto fail
    popd
    exit /b 0
)
for %%B in (perf-meta perf-tree) do (
    cl /nologo /EHsc /std:c++14 /MT /O2 /MP4 /DWINNFSD_STORAGE_TEST /Fo:%out%\ /Fe:%out%\%%B.exe tests\benchmarks\%%B.cpp %sources% /link ws2_32.lib shlwapi.lib || goto fail
)
popd
exit /b 0

:fail
popd
exit /b 1
