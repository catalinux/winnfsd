# WinNFSd

[![Build and Release WinNFSd](https://github.com/catalinux/winnfsd/actions/workflows/build-and-release.yml/badge.svg)](https://github.com/catalinux/winnfsd/actions/workflows/build-and-release.yml)

[Roadmap](ROADMAP.md) · [Changes](CHANGELOG.md) · [Test matrix](tests/integration/README.md#github-actions)

## Fork 与维护说明

本仓库为 [`winnfsd/winnfsd`](https://github.com/winnfsd/winnfsd) 的 fork，原仓库长期未维护，本 fork 主要目标是：

- 修复社区反馈的已知问题（例如 Linux 新内核下的 NFSv3 兼容性问题）；
- 保持与上游协议行为兼容，尽量不引入破坏性变更；
- 提供持续可用的 Windows 可执行文件（通过 GitHub Actions 自动构建并发布）。

## 已修复问题一览（节选）

| Issue                                                                                         | 现象                                                                                                                                 | 原因                                                                                                                                                                                     | 修复方式                                                                                                                       |
|----------------------------------------------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------|
| [#101 NFSv3 READ data length 错误](https://github.com/winnfsd/winnfsd/issues/101)            | 在 Linux 5.19+ 等新内核上，通过 NFSv3 挂载后 `cat` 小文件会报 `Input/output error`，日志中可见 `READ count doesn't match length of opaque`。 | READ 响应中，返回的 `count` 使用的是实际读取字节数，但 `opaque` 的 length 字段仍然是请求的大小（例如 4096），导致 NFS 客户端校验失败。                    | 在 `CNFS3Prog::ProcedureREAD` 中，`fread` 返回后使用实际读取的字节数再次调用 `data.SetSize(count)`，保证 `opaque` 长度与 `count` 一致。 |

后续新增修复会持续补充到本列表，必要时会拆分到独立的 `CHANGELOG.md` 中。

## 构建与下载

- **本地构建（示例）**：在安装了 Visual Studio（含 C++ 工具链）的环境中：
  - 使用 IDE 打开 `src/WinNFSd.sln`，选择 `Release` 配置后编译；或
  - 在命令行中执行：`msbuild src\WinNFSd.sln /p:Configuration=Release`。
- **预编译二进制**：在 GitHub Releases 页面可以下载由 GitHub Actions 自动构建的 `WinNFSd.exe`。tag 推送后会自动生成或更新对应版本的 Release 并上传 exe。

## CI 与测试

- 在 Windows 上运行 `py -B tests/run_integration.py` 可执行 Node、Python、UNC 和 Vagrant 集成测试。环境要求、单独运行方法和日志位置见[集成测试说明](tests/integration/README.md)。
- GitHub Actions 在每次 push、PR 和手动运行时执行原生测试及 Node 和 Python 集成测试。发布前还会对 Win32 可执行文件进行版本校验和读写测试。
- UNC 测试每周运行一次，也可手动触发。Vagrant 和 Connectathon 在本地运行。详见[测试矩阵](tests/integration/README.md#github-actions)。
- 保留了 [AppVeyor 配置](appveyor.yml)，尚未确认此 fork 是否启用了该服务。

## 维护流程约定

- 每个 bug / 功能变更尽量对应一个 GitHub issue 与一个 PR，在 PR 描述中简要说明问题现象与修复思路。
- 合并后，将该问题的**现象 / 原因 / 修复方式**以 1–3 句的形式追加到“已修复问题一览”或单独的 `CHANGELOG.md` 中，便于后续回溯。
- 采用打 tag + GitHub Actions 的方式发布版本：
  - 在主分支合并稳定后打出语义化版本 tag（如 `v2.4.1`）；
  - GitHub Actions 自动构建并将 `WinNFSd.exe` 上传到对应 Release；
  - 如有需要，可在 Release 说明中附上该版本涉及的 issue/PR 列表。

## 原项目说明

Introduction
------------
* Fork of WinNFSd_edited by ZeWarden(http://github.com/ZeWaren/WinNFSd_edited), based on WinNFSd by vincentgao (http://sourceforge.net/projects/winnfsd/).
* License: GPL.
* Runs on all major versions of Windows.

Description
--------------------
WinNFSd is a Network File System V3 (NFS) server for Windows.

You can use any NFS client to mount a directory of Windows and read/write files via NFS v3 protocol. It is useful when you usually access files of Windows on Linux and for especially for virtual machines, since it is much faster than shared folders.

You can also export any folder with an additional alias.

The export of multiple folders is also possible. Just put the shared foldes and an optional alias into a simple text file:

```
C:\path\to\a\mount > /alias
C:\path\to\another\mount > /another-alias
```

Then start winnfsd.exe like this:
`WinNFSd.exe -pathFile C:\path\to\your\pathfile`


Usage
-------------------
```
=====================================================
WinNFSd dev [local]
Network File System server for Windows
Copyright (C) 2005 Ming-Yang Kao
Edited in 2011 by ZeWaren
Edited in 2013 by Alexander Schneider (Jankowfsky AG)
Edited in 2014 2015 by Yann Schepens
Edited in 2016 by Peter Philipp (Cando Image GmbH), Marc Harding
=====================================================

Usage: WinNFSd.exe -version
       WinNFSd.exe [-id <uid> <gid>] [-log on | off] [-pathFile <file>] [-addr <ip>] [export path] [alias path]

At least one valid directory export is needed
For example:
On Windows> WinNFSd.exe d:\work
On Linux> mount -t nfs 192.168.12.34:/d/work mount

For another example:
On Windows> WinNFSd.exe d:\work /exports
On Linux> mount -t nfs 192.168.12.34:/exports

Another example where WinNFSd is only bound to a specific interface:
On Windows> WinNFSd.exe -addr 192.168.12.34 d:\work /exports
On Linux> mount -t nfs 192.168.12.34:/exports mount

Use "." to export the current directory (works also for -pathFile):
On Windows> WinNFSd.exe . /exports
```

Run `WinNFSd.exe -version` to print the banner and exit without starting
listeners. Local builds show `dev [local]`. CI builds show the tag or
`dev` followed by the first seven characters of the Git revision.

WinNFSd validates startup options before opening listeners. Use decimal UID
and GID values from 0 to 4294967295, `-log on` or `-log off`, and a dotted
IPv4 address for `-addr`. Omitting `-addr` selects all interfaces.

An explicit export must be an accessible directory with a valid mount
alias. With `-pathFile`, invalid entries are skipped. At least one usable
export must be present at startup, either in the file or on the command
line. Each mount checks the path file's size and timestamps and reloads
it on changes. Directories that were unavailable are retried even when
the file is unchanged. Use `refresh` to force a reread, for example on
storage that preserves timestamps across edits. Reloading adds exports
and keeps existing aliases.

The console command `list` and MOUNT `DUMP` report one entry per client
IPv4 address and normalized mount path. Repeating a mount leaves one entry.
`UMNT` removes that pair even if the directory has disappeared. `UMNTALL`
clears the calling address's entries. A disconnected client that skips
unmounting can remain listed until the server restarts.

Use the console command `reset` to replace the NFS handler and clear its
directory cache after active requests finish. Existing mounts, file
handles, UID/GID and logging settings are preserved.

NFSv3 `CREATE` (UNCHECKED and GUARDED) and `MKDIR` apply requested access
and modification times. Windows stores these in units of 100 ns. Only
regular files accept a size. EXCLUSIVE creation uses a verifier and takes
no attributes. WinNFSd reports mode `0777` and the UID/GID configured via
`-id` (both default to zero). Client mode and owner requests do not change
Windows permissions or ownership.

NFSv3 `ACCESS` reports a subset of the requested rights for the Windows
account running WinNFSd. It checks the current object and sharing restrictions.
Directories support lookup, regular files support execution, and read-only
files omit modify and extend. Reparse points report only read access for
READLINK. The server does not impersonate client UIDs. Subsequent operations
still check access when they open the object.

Release builds
--------------

Use MSBuild with the Visual Studio 2022 C++ tools (v143) and Windows SDK
for Win32 or x64. The legacy MinGW Makefile has been retired. For a local
build, run `msbuild src\WinNFSd.sln /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v143`
from a Visual Studio Developer PowerShell prompt.

GitHub Actions builds release assets for version tags such as `v2.4.1`
and `v2.4.1-rc.2`. Both CI configurations generate a header under `build/`
and check the banner and Windows version metadata before publishing.
Reproduce the check from a Visual Studio Developer PowerShell prompt
outside the Windows temporary directory.

```powershell
$revision = git rev-parse HEAD
.\scripts\version.ps1 -Revision $revision -Tag v2.4.1
msbuild src\WinNFSd.sln /p:Configuration=Release /p:Platform=Win32 /p:PlatformToolset=v143 /p:WinNFSdStamped=true
.\scripts\version.ps1 -Revision $revision -Tag v2.4.1 -VerifyExe .\src\Release\WinNFSd.exe
```
