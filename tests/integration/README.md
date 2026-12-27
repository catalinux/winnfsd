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

## GitHub Actions

[PR integration](../../.github/workflows/integration-pr.yml) runs the runner
unit tests and the Node and Python suites on GitHub-hosted Windows for every
pull request, regardless of target branch. It retains per-command logs and
the JSON summary for seven days, including after test failures.

[Dedicated integration](../../.github/workflows/integration-dedicated.yml)
runs UNC and Vagrant together on Sundays at 03:17 UTC. Manual runs use
**Actions → WinNFSd dedicated integration → Run workflow**. Only the default
branch is eligible. The job is skipped until explicitly enabled. A skipped
job does not verify either suite.

### Enabling the dedicated job

1. Use an isolated, disposable Windows x64 runner with the labels
   `self-hosted`, `windows`, `x64` and `winnfsd-integration`. For a public
   fork, keep personal and persistent machines disconnected. Restrict
   runner provisioning to the trusted workflow and default branch outside
   the repository. Labels and workflow conditions alone do not control
   which jobs may reach a runner. See [GitHub's runner guidelines](https://docs.github.com/en/actions/reference/security/secure-use#hardening-for-self-hosted-runners).
2. Install the prerequisites above in the runner image, including the
   Python launcher (`py -3`), Node 22 for the UNC checks, PowerShell 7
   and a current Actions runner. Allow virtualization, the guest downloads
   and loopback ports. Under the runner account, set
   `WINNFSD_TEST_UNC_ROOT` to an isolated writable test share if needed.
   Use disposable data and non-sensitive paths since failures can appear
   in public job logs. Verify locally with
   `py -3 -B tests/run_integration.py --suites unc vagrant`.
3. Once the workflow is on the default branch, enable scheduled workflows
   in the fork and set the Actions repository variable
   `WINNFSD_DEDICATED_CI` to `true`. Dispatch the workflow on that branch
   and check that build, UNC and Vagrant all passed in `results.json`.
   Only the JSON summary is uploaded for seven days. The two suites
   run sequentially and a new run waits for the active job to finish.
   Destroy the disposable host after the job, including on cancellation.
