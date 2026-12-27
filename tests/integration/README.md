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
The existing `tests\run_tests.cmd` remains the native-only entry point.

## What runs

| Group | Checks |
| --- | --- |
| node | RPC over TCP and UDP, directory pagination, junctions and a second junction run with the CP932 manifest |
| python | Each case in RpcTcpTests against a temporary server whose PID owns the loopback listeners |
| unc | All five native suites with both UNC aliases enabled, followed by the Node RPC suite on that share |
| vagrant | Four Connectathon groups, Git checkout of Monolog 1.19.0 and Composer installation with an autoload check on NFSv3 |

UNC needs a writable test directory. The runner creates a private subdirectory
under `--unc-root` or `WINNFSD_TEST_UNC_ROOT`. By default it uses the local
drive share for the run's log directory. It never creates an SMB share or
changes permissions. Supply a standard UNC path if the administrative
share is unavailable. The Node suite exercises paths over 1,024 characters.
Windows path resolution can depend on the share and the length of the path.
In one localhost SMB test, Windows error 58 prevented resolution of a
278-character path even though directory creation succeeded. A failing
LOOKUP remains a test failure. The runner logs the export parent length.

The Vagrant group creates its own headless VirtualBox machine and leaves
`tests/Vagrantfile` and existing VMs alone. The VM uses NAT, no synced folders
and two loopback SSH forwards to the temporary WinNFSd instance. It verifies
the mount source, type and a per-run marker before running tests. Only the
guest installs dependencies. Composer plugins and scripts are disabled.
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
