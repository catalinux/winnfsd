# WinNFSd integration tests on Windows

Run from the checkout root with 64-bit Python 3.10+ and the MSVC C++ build
tools for x64. The runner uses vswhere and the Windows SDK. The full run
also needs Node.js 22, OpenSSH, VirtualBox and Vagrant. The tested guest
uses bento/ubuntu-22.04 version 202309.08.0. Vagrant may download this box.
The guest downloads Ubuntu packages, Connectathon and Monolog.

```powershell
py -B tests/run_integration.py
```

Choose groups with `--suites`. Each command builds the server from the current
working tree in a fresh temporary directory. The default port offset is
30000. Use another offset if TCP or UDP ports 30111, 31058 or 32049 are busy.

```powershell
py -B tests/run_integration.py --suites node python --offset 32000
py -B tests/run_integration.py --suites unc --unc-root '\\server\share\test-area'
py -B tests/run_integration.py --suites vagrant
py -B tests/test_run_integration.py
```

The last command checks the runner's failure handling with local test doubles.
Run `tests\run_tests.cmd` for the native suites alone. Each invocation
builds and runs in a separate directory under `%TEMP%` or
`%WINNFSD_TEST_WORKDIR%` when set. Failed test data stays there for diagnosis.

Run `py -B tests/test_native_runner.py` to force a workspace collision
between two concurrent native runs. Both must pass all five suites and
leave the pre-existing directory intact. The test uses both the long and
8.3 names of the same parent when the volume provides a short name.

## What runs

| Group | Checks |
| --- | --- |
| node | RPC over TCP and UDP, directory pagination, FILE_SYNC across forced restarts, junctions and a second junction run with the CP932 manifest |
| python | Startup with each TCP and UDP port occupied in turn, listener cleanup, RpcTcpTests against a temporary server and a clean exit on quit |
| unc | All five native suites with both UNC aliases and a file-table sweep on the share, followed by the Node RPC suite on that share |
| vagrant | Linux NFSv3 rename, links, name lengths, concurrent mounts, JUKEBOX retries, four Connectathon groups, Git checkout of Monolog 1.19.0 and Composer installation with an autoload check |

The Node suite resets 30 TCP connections after sending partial portmapper
requests, then checks that a new NULL call gets a reply. If a connection
fails, the error identifies its position in the burst. The native
`socket_callback_test` checks the pending connection queue separately.
It queues 30 loopback connections before the first accept on a listener
with the portmapper's three worker slots. This distinguishes a full
listen queue from a shortage of active workers.

On local and UNC exports, the Node suite overwrites the middle of separate
files over TCP and UDP. It checks WRITE and COMMIT replies, then verifies
the size and all bytes over the same transport. A separate TCP test drops
a successful WRITE reply before the RPC client decodes it. With no other
writer, repeating the same request on a new connection must leave the
file unchanged from the first attempt.

For both local and UNC exports, the Node suite kills only its own server
immediately after a full FILE_SYNC acknowledgement, without a separate
COMMIT. It restarts on the same export, mounts again and checks the old
handle is stale. GETATTR and READ with the new handle verify a middle
overwrite and then an extension past EOF, including the zero-filled gap.
This tests server process failure. The host and storage remain powered.

UNC needs a writable test directory. The runner creates a private subdirectory
under `--unc-root` or `WINNFSD_TEST_UNC_ROOT`. By default it uses the local
drive share for the run's log directory. It never creates an SMB share or
changes permissions. Supply a standard UNC path if the administrative
share is unavailable. The Node suite exercises paths over 1,024 characters.
The runner logs the export parent length.

The UNC storage check exercises CREATE and timestamped MKDIR rollback
with normal rights and injected delete denial. To check a real ACL, run
`tests\run_tests.cmd` with `WINNFSD_TEST_UNC_ROOT` pointing to an ordinary
writable test share and `WINNFSD_RESTRICTED_UNC_ROOT` pointing to a separate
disposable standard UNC directory. Use an identity allowed to create and
set times but denied DELETE on children and FILE_DELETE_CHILD on the parent.
Each variable selects its own run. When both are set, the ordinary share
is tested first. The restricted run uses real opens and leaves its printed
creation directory for the share owner to remove. It never changes permissions.

For the [Samba 4.19.5 run](../../ROADMAP.md#creation-results), the test
account had share access mask `0x001e01bf` and an inheritable deny ACE for
`0x00010040` on the restricted directory with `acl_xattr`. An object ACL
alone allowed the first create with DELETE on the initial Samba fixture.
The assertion that creation takes two opens detects that mismatch.
Use a separate disposable share for this test and a distinct cleanup identity.

The file-table suite starts a fresh process with `--remote-sweep`. With
`WINNFSD_TEST_UNC_ROOT` set it creates 274 temporary files and a nested
directory on that share.
Otherwise the native suite exercises the same worker on local files.
The test holds a speculative probe until the triggering lookup and a
second insertion return. It prints the first lookup's elapsed time in
`native-unc.log`. The pass condition is the order of those events, so it
does not depend on network speed. The test also checks slot reuse,
resumption after a slow first probe, direct checks during backoff, and
delayed results after the original file returns, a child of a restored
directory is reopened or a new generation occupies a slot.

The Vagrant group creates its own headless VirtualBox machine and leaves
`tests/Vagrantfile` and existing VMs alone. The VM uses NAT, no synced folders
and two loopback SSH forwards to the temporary WinNFSd instance. It verifies
the mount source, type and a per-run marker before running tests. Only the
guest installs dependencies. Composer plugins and scripts are disabled.

The runner prepares 33,000 empty files in the temporary export. The guest
checks replacement of empty and nonempty directories, an open descriptor
across rename, hard and symbolic links, the 255-byte name limit and four
parallel submounts with distinct markers.

For each of READDIR and READDIRPLUS, nine independent read-only mounts
pause after 18,500 to 30,788 names, 1,536 names apart. A tenth mount
restarts the listing to discard the warm windows. The nine readers
then resume together, and an eleventh mount restarts the listing during
the kernel's retry delay. Each reader must return all 33,000 names
exactly once. The runner checks `vagrant-server.log` for 9 or 10 JUKEBOX
replies per procedure. The ninth reader may need an extra retry if it
cannot continue a search left by one of the first eight.

Connectathon uses commit dc52579 with WINNFSD=yes, CIFS=yes, HARDLINKS=no
and GB2=yes. With nolock, Locking exercises local locks only. Read the log
for the mmap warning, the CIFS open/rename skip and unavailable F_FREESP.

## Results and cleanup

The runner prints the directory under `build/integration/` containing
`results.json` and per-command logs. Failed groups set a nonzero exit code.
A build failure stops the run. A missing UNC check, missing guest result
or failed VM cleanup also fails its group. A transient VirtualBox
'unknown' state at boot allows one retry with a separate log.

Normal cleanup unmounts NFS, stops the temporary servers and destroys the
test VM. If interrupted, inspect the printed run's `guest` directory and
its Vagrant status before removing any files. Only destroy the instance
belonging to that run. Never run cleanup in the original `tests` environment.

## GitHub Actions

[Build and Release](../../.github/workflows/build-and-release.yml) calls
[integration](../../.github/workflows/integration-pr.yml) on every push,
pull request and manual run. Both Windows jobs must pass before the release
build, artifact upload and any publication for a `v*` tag. Other tags
run the tests only.
One runs all five native suites and the concurrent native runner regression.
The other runs the integration runner unit tests and the Node and Python
suites. It retains per-command logs and the JSON summary for seven days,
including after test failures.

The build job also runs `tests\run_tests.cmd --storage-win32` and
`node tests/rpc_tcp_node_test.js --release src/Release/WinNFSd.exe`
before uploading that same executable. Use a clean Windows host with
ports 111, 1058 and 2049 free and sparse file support. The test verifies
listener ownership, MOUNT, LOOKUP, writes spanning 4 GiB, GETATTR,
readback, COMMIT and orderly exit. For a diagnostic build with a compiled
port offset use `--smoke` and set `WINNFSD_TEST_PORT_OFFSET` accordingly.

[Windows UNC integration](../../.github/workflows/integration-dedicated.yml)
runs every Sunday at 03:17 UTC on a fresh GitHub-hosted Windows Server 2025
VM. To run it manually, use **Actions → WinNFSd UNC integration → Run
workflow** on the default branch. The job checks both UNC aliases on the
VM's local drive share, then runs the Node RPC tests on the same share.
It keeps command logs and `results.json` for seven days.

The native tests exercise both standard and extended UNC paths. No runner
registration, repository variable or external share is required.

Run Vagrant locally with `py -B tests/run_integration.py --suites vagrant`.
The GitHub-hosted trial timed out waiting for SSH to the nested guest.
A green UNC run does not cover Vagrant, Connectathon, Git or Composer.

## UNC LOOKUP at 278 characters

Run `py -B tests/run_integration.py --suites unc` and inspect `node-unc.log`.
The Node test mounts parents of different lengths and looks up the same
child name. Each successful handle must also identify a directory via
GETATTR. The test counts UTF-16 code units in the standard UNC path,
including the two initial backslashes. A custom export path too long to
construct the shortest case produces an explicit skip for this matrix.

On Windows 10.0 build 26300, localhost SMB created and opened all four
directories. An independent probe called GetFinalPathNameByHandle with
FILE_NAME_NORMALIZED on directory handles, both with and without
FILE_FLAG_OPEN_REPARSE_POINT. The ANSI and Unicode calls agreed.

| UNC length | Normalized final path | LOOKUP at 1baa80e | LOOKUP after fix |
| ---: | --- | --- | --- |
| 277 | OK | 0 | 0 |
| 278 | ERROR_BAD_NET_RESP (58) | NFS3ERR_ACCES (13) | 0 |
| 279 | OK | 0 | 0 |
| 299 | OK | 0 | 0 |

At 278, Windows still returned the full normalized name through
GetFileInformationByHandleEx with FileNormalizedNameInfo. On error 58
only, the file table accepts an extended UNC name from FILE_NAME_OPENED
when its server, share and complete path match that normalized name on
the same handle. The usual export boundary and reparse checks still
apply. Missing or inconsistent evidence leaves the lookup denied.
Other Windows builds and SMB providers may succeed on the first call.
