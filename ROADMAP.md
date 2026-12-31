# WinNFSd roadmap and technical debt

Inventory as of 2026-12-30, based on `master` at `c5c8bc6`. The order below
is a proposal. Only the restricted SMB case was already listed as
[remaining work](TECHNICAL_DEBT.md#remaining-work). The other items come
from comparing the implementation, tests and release workflow.

Use [RFC 1813](https://www.rfc-editor.org/rfc/rfc1813.html) as the NFSv3
interoperability reference. It is an Informational RFC. The priorities,
benchmark sizes and release checks below are project recommendations.

## Execution register

Scope frozen before implementation at Git blob
`7ff4d42516bea3535c2c747be62db57587c277c7` on
`c5c8bc6b670c3ae4ad27bb70dcf9cd41f83302be`. IDs group the original
acceptance checks by deliverable. The baseline, measurement method and
previously covered cases are supporting evidence. Use the ID in the Git
log to find each change. Remote timing requires a separate SMB host.

| ID | Deliverable | Dependency | Status and evidence |
| --- | --- | --- | --- |
| RM01 | Restricted CREATE and MKDIR | Independent | Done. The [real ACL run](tests/integration/README.md#what-runs) and ordinary rollback passed on Samba 4.19.5 at 4f49e4e. See the [creation results](#creation-results) for the Samba 4.15 limitation. |
| RM02 | Win32 release binary and large offsets | Independent | Done. [Actions run 38](https://github.com/catalinux/winnfsd/actions/runs/52820646487/job/163506268347) verified the stamped ae4c7ab Win32 binary on standard ports. Native sparse and CP932 tests passed. MOUNT, LOOKUP, WRITE, READ, the 4 GiB sentinel, GETATTR and COMMIT passed before upload of artifact 18269262422. |
| RM03 | Release notes and CI instructions | Independent | Done. Reviewed 31 commits. GitHub returned no commit status contexts for c5c8bc6. AppVeyor activation remains unconfirmed and its configuration is retained. |
| RM04 | Linux candidate validation | Candidate after code changes | Done. Candidate 1372b40 passed Linux NFSv3 and all four Connectathon groups. See [candidate validation](#candidate-validation) for skips and warnings. |
| RM05 | Conditional test reporting | Independent | Done. Win32 native summary recorded both passes. Six integration runner tests passed, including simulated skips, conflicting and missing results. |
| RM06 | Independent SMB host comparison | RM07, RM09, RM10 and a separate SMB host | Done on a separate Samba VM at 1372b40. [Five profile pairs and five controls](#separate-smb-host-results) showed shorter lock hold and mixed p95 changes. Physical LAN performance remains unmeasured. |
| RM07 | LOOKUP and ACCESS timing | Independent | Done. Five loopback pairs and deterministic replacement test passed. See RM07 evidence below. |
| RM08 | UNC sweep lifetime | Independent | Done. Injected system error reproduced before fix. Table, revalidation and shutdown checks passed. Child exited 1.53 ms after release on loopback SMB and 1.65 ms in simulation. |
| RM09 | Directory scan profiling | RM04 for mounted results | Done. READDIRPLUS budget 56 bytes accepted, 55 rejected. Direct profiles on loopback and [Samba](#separate-smb-host-results). Mounted readers passed both procedures with nine JUKEBOX replies each. |
| RM10 | Synchronous write profiling | SMB fixture | Done on loopback and [Samba](#separate-smb-host-results). 768 writes per run, full byte readback and matching verifiers. Native short write and failed flush tests passed. |
| RM11 | File table retention | Independent | Done. At 512 through 2,048 host deletions the table held 255 occupied and 70 free slots, capacity 474, private bytes 1,056,768 and 78–79 OS handles. Generation checks passed. |
| RM12 | MOUNT record sizes | Independent | Done. DUMP payloads for 8 and 32 retained paths were 356 and 1,412 bytes on TCP and UDP, v1 and v3. UMNTALL emptied each list. No expiry added. |
| RM13 | SMB directory replacement | SMB fixture | Done on Windows loopback (Win32) and the [Samba 4.19.5 VM](#separate-smb-host-results) (x64 at 1372b40). TCP and UDP returned NOTSUPP for empty and occupied destinations, preserving both trees and directory identities. |

## Directory optimizations after RM09

Follow-up scope at `ae4c7ab` (roadmap blob `dbd798f`). RD01 changes the
shared scanner and READDIR. RD02 depends on RD01 for READDIRPLUS file IDs
when optional handles do not fit. Neither change requires the separate
SMB host for local correctness tests.

**RD01 — READDIR.** The scanner reads names and file IDs together with
[FileIdBothDirectoryInfo](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_id_both_dir_info).
It keeps unread records with the search. If the first query is unavailable,
the original name scan and per-entry opens remain available. Native tests
compare 3,300 IDs with handle-based reads, check hard links on both paths,
and exercise pagination, mutation, concurrent scans and late retries.

Six alternating x64 MSVC C++14 /O2 /MT pairs of `perf-tree 1100` on local
NTFS, direct handler, one client, no cache flush. Median first traversal
fell from 32.83 ms (27.67–42.18) to 3.28 ms (2.80–3.81). Median of the
three subsequent passes' mean fell from 33.44 to 3.24 ms. Each pass
checked the complete set of names. No network speedup is inferred.

**RD02 — READDIRPLUS.** Both listings sample local directories on the
initial verified open and revalidate them after assembly. PLUS uses the
batch ID if the optional handle cannot fit. A handle still requires a
validated child open. Tests cover a 56-byte reply, the one-byte-short
case, ID agreement with a full reply, and failure on final validation.

Direct x64 MSVC /O2 /MT NTFS results against RD01 with the same
[perf-tree harness](tests/benchmarks/README.md). Times are medians of
four-pass totals. Counts are per pass. Every pass checked all names.

| Files / maxcount | Alternating pairs | Pages / handles | Path resolutions before → after | Total ms before → after |
| --- | ---: | --- | --- | --- |
| 256 / 256 | 6 | 197 / 196 | 788 → 591 | 348.72 → 239.10 |
| 1,100 / 4,096 | 12 | 53 / 1,050 | 1,210 → 1,157 | 434.13 → 398.36 |

All six small-page pairs improved (280.55–399.83 vs 226.42–286.07 ms).
The 4 KiB runs were noisy (294.07–1,486.06 vs 277.83–914.82 ms). The
first six pairs gave medians of 559.29 and 567.79 ms, the next six 348.26
and 302.75 ms. The reduction of one resolution per page was consistent.
Both RD01 and RD02 passed all five x64 suites and Win32 storage with CP932.

**RD02 SMB review.** On signed SMB 3.1.1 with Samba 4.19.5, five of five
long-path listings at `4f49e4e` returned BAD_COOKIE on the first page
after populating a directory. All five passed at RD01. The first open
still reported old mtime and ctime, even when resampled on that handle.
UNC listings now reopen the directory before computing the verifier and
retain the independent check after assembly. The new `checkUncFirstPage`
test failed on the old code and passed after the fix. The local reduction
in path resolutions above does not apply to UNC directories.

After the fix the standard Samba UNC run passed all five native suites
and the complete Node RPC suite. Win32 storage passed both shares and
CP932. Six more alternating NTFS pairs per READDIRPLUS case used the
same RD01 baseline and perf-tree driver. Median four-pass totals fell
from 200.77 to 148.61 ms at 256 bytes and from 357.93 to 316.11 ms at
4 KiB. Only four of six 4 KiB pairs improved. The page, handle and path
resolution counts were unchanged from the table above.

**Final READDIR comparison.** The first post-fix comparison used different
reply parsers inside the timer. The following measurements replace it.
Both builds used the same `tests` tree from `02220d4` with `src` from
`ae4c7ab` or `02220d4`. Ten alternating pairs of `perf-tree 1100` ran on
local NTFS with x64 MSVC C++14 /O2 /MT, one client and no cache flush.
All 20 runs passed the name, file ID presence and cookie checks.

| READDIR pass | Baseline ms, median [range] | Candidate ms, median [range] |
| --- | ---: | ---: |
| 0 | 30.980 [27.468–56.707] | 2.854 [2.442–4.970] |
| 1 | 28.798 [26.629–80.662] | 2.901 [2.305–3.574] |
| 2 | 29.611 [26.350–67.772] | 2.799 [2.423–4.204] |
| 3 | 29.084 [27.521–72.656] | 2.782 [2.309–3.594] |

First-pass time fell in all ten pairs. The median paired saving was
27.974 ms (23.799–53.962 ms). The reduction between medians was 90.79%.

## Acceptance checks

### 1. Verify creation on restricted SMB shares (P1)

[CREATE and MKDIR](src/NFS3Prog.cpp) can retry without
delete access. If initialization then fails, the new entry can remain on
disk even though the client received an error. A retry may find that name
already taken.

The [storage suite](tests/nfs_storage_test.cpp) simulates denied delete
access for CREATE and checks rollback in other cases. The regular
[UNC run](tests/integration/README.md#what-runs) uses a writable share and
does not configure restrictive permissions.

**What to verify.** [CREATE §3.3.8](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.8)
and [MKDIR §3.3.9](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.9)
both carry parent weak cache consistency (WCC) data on failure. A failed
request can change the directory. Decode the before and after presence
flags independently and check available attributes against the original
parent. Check the name separately through LOOKUP and on the host.

- [x] On a disposable SMB export, verify the server identity can create
  files and directories and [set timestamps](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-setfiletime).
  Check both [ways to delete](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-deletefilea)
  (`DELETE` on the child and `FILE_DELETE_CHILD` on the parent). Confirm
  the initial request for delete access actually fails and the fallback
  succeeds. Arrange cleanup under a separate identity.
- [x] Run the following cases with and without delete access. First verify
  ordinary success, then inject failure in `SetRequestedTimes` after creation.

| Case | Expected observation |
| --- | --- |
| GUARDED CREATE or timestamped MKDIR, new name | With successful rollback the name is absent and retry succeeds. If the entry survives, retry returns `NFS3ERR_EXIST`. |
| UNCHECKED CREATE, new name | Record whether a sized file remains. Retry may reopen it. Verify identity, size and timestamps after retry. |
| UNCHECKED CREATE, existing file | Never delete the existing object. Record any size change applied before the failure. Do not assume transactional rollback. |

- [x] Keep cleanup on the creation handle. [FileDispositionInfo](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-setfileinformationbyhandle)
  requires delete access. Preserve the immediate [OPEN_ALWAYS result](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilea)
  in `CreateRegularFile` to distinguish reuse from creation. In
  `CreateTimedDirectory`, retain the parent-relative [NtCreateFile](https://learn.microsoft.com/en-us/windows/win32/api/winternl/nf-winternl-ntcreatefile)
  call. A replacement or a newly added child must survive cleanup.
  Keep EXCLUSIVE verifier replay in its own tests.

#### Creation results

The x64 storage binary at `4f49e4e` passed both creation modes against
Samba 4.19.5 on ext4 in a disposable Ubuntu VM over signed SMB 3.1.1.
The restricted share granted mask `0x001e01bf` and inherited a deny ACE
for `0x00010040` on files and directories. The test accounted for both
opens, confirmed denial on parent and child, verified timestamps on
success and checked parent WCC after injected initialization failures.
The SMB account left the restricted fixtures for independent VM cleanup.

With rollback, new names disappeared and retries succeeded. Without it,
GUARDED and MKDIR left names and retries returned `NFS3ERR_EXIST`.
UNCHECKED retained the seven-byte file and reused its identity on retry.
An existing eight-byte file survived as `PRESERV` under both policies.
Inspection from the guest confirmed the surviving names and sizes.

In the earlier Samba 4.15.13 fixture the directory's creation time changed
after a child mutation while the file index stayed constant. LOOKUP returned
`NFS3ERR_STALE`. That configuration did not pass. Identity checks were
retained for both runs.

### 2. Exercise the binary that ships (P1)

**Release check.** The [integration build](tests/integration/build.cmd)
uses x64 and a test port offset. The [release workflow](.github/workflows/build-and-release.yml)
builds Win32 separately and [verifies its version](scripts/version.ps1).
The [smoke test](tests/rpc_tcp_node_test.js) now runs against that exact executable.

- [x] Before upload, start the stamped Win32 executable on an isolated
  Windows runner with a temporary loopback export. Verify MOUNT, LOOKUP,
  a WRITE/READ round trip and clean shutdown. Use the actual service ports
  on a clean runner. Fail the job on any mismatch and upload the same file.
- [x] Run the existing [sparse WRITE cases](tests/nfs_storage_test.cpp)
  in a Win32 native build too. Add a wire test on the stamped executable
  spanning 4 GiB with a low-offset sentinel, GETATTR size and readback.
  [XDR §4.5](https://www.rfc-editor.org/rfc/rfc4506.html#section-4.5)
  fixes the wire width at 64 bits. Keep offsets fixed-width and
  [pointer-sized types](https://learn.microsoft.com/en-us/windows/win32/winprog64/rules-for-using-pointers)
  for native handles. Report a filesystem without sparse support explicitly.

### 3. Bring release notes and CI instructions up to date (P2)

At the inventory revision, 31 commits followed the
[changelog](CHANGELOG.md) update at `2e84945`. The [README](README.md)
now links this fork's build and test matrix.

- [x] Summarize user-visible changes in `2e84945..c5c8bc6`, including
  ACCESS grants, create failure handling, directory retries, handle reuse
  and startup diagnostics. Separate unreleased changes from tagged releases.
- [x] Link the fork's build status and [current test matrix](tests/integration/README.md#github-actions).
  Verify whether [AppVeyor](appveyor.yml) still runs for this fork before
  describing it as active or retiring its configuration.

## Follow-up validation

The table lists the original release checks. Results follow below.

| Area | Current coverage | Completion criterion |
| --- | --- | --- |
| Linux client | [Vagrant](tests/integration/README.md#github-actions) runs locally. The scheduled [UNC job](.github/workflows/integration-dedicated.yml) uses Windows SMB. | Record a Vagrant run for the candidate SHA with guest kernel, Connectathon results, skipped cases and the nine-reader READDIR and READDIRPLUS results. |
| Conditional tests | [Storage tests](tests/nfs_storage_test.cpp) can skip sparse writes across 4 GiB or CP932 filesystem calls. [The runner](tests/run_tests.cmd) counts passing suites. | Record pass, skip with reason, or failure per case. Surface the results in the [Actions job summary](https://docs.github.com/en/actions/reference/workflows-and-actions/workflow-commands#adding-a-job-summary). Verify both a supported run and a simulated skip. |
| Remote performance | The [UNC comparison](TECHNICAL_DEBT.md#rpc-concurrency-and-handle-lifetime) used loopback SMB with an injected delay. [ACCESS measurements](TECHNICAL_DEBT.md#access-cost) used local NTFS. | Reproduce the [measurement plan](#measurement-plan) on a separate SMB host before making remote performance claims. |

### Separate SMB host results

Candidate `1372b40` passed the [standard UNC suite](tests/integration/README.md#what-runs)
on a dedicated VirtualBox guest, including 5/5 native suites, RPC over
TCP and UDP, directory pagination, long paths and FILE_SYNC restart.
The guest ran Samba 4.19.5 on ext4 with Linux 5.15.0-83-generic, two
vCPUs and 1,536 MiB RAM. Signed SMB 3.1.1 used a host-only adapter.
The guest shared the Windows host's i7-9700F. The 20 ICMP samples
bracketing the profile rounded to 0 ms. Windows CPU load was 100% at
the start and 43% at the end. These results do not predict LAN latency.

The [A/B comparison](tests/benchmarks/README.md#separate-smb-host-comparison)
used x64 MSVC 19.44, C++14, /O2 /MT, direct handlers, no external trace,
five alternating pairs and no failed pairs. Only A forced the locked
reopen. Each run issued 128 requests per ACCESS case, then 128 LOOKUPs
per case with one and two clients. ACCESS grants were 0x3d for files, 0x1f
for directories and 0x21 for a shared file. Only the shared case fell
back, with 384 fallback attempts and initial error 32 per run. Existing
and inserted names had zero conflicts. Replaced names had 128 each.

Two-client replacements, in microseconds. Values are median [range]
across the five runs or five paired differences. Hold is a per-run
mean. Percentiles use individual request durations within each run.

| Measure | A locked | B candidate | B minus A |
| --- | ---: | ---: | ---: |
| Hold | 2,215 [1,880–2,879] | 7.64 [5.90–9.41] | −2,207 [−2,873 to −1,873] |
| LOOKUP p95 | 25,227 [13,210–28,216] | 17,194 [13,246–33,653] | +3,695 [−12,096 to +7,990] |
| GETATTR p95 | 6,636 [4,766–8,997] | 4,449 [4,006–10,268] | −456 [−4,990 to +3,632] |

GETATTR samples per run ranged from 387 to 417 in A and 490 to 515
in B. The median of the per-run mean lock waits was 0.41 µs in A and
0.79 µs in B. Hold time fell in every pair. The sign of the paired p95
change varied.

Five additional alternating pairs used the same metadata workload with
the server compiled without WINNFSD_PROFILE, starting with B. A temporary
harness checked grants and sample sizes in place of unavailable internal
counters. All reply and file size checks passed. GETATTR samples ranged
from 386 to 399 in A and 508 to 514 in B. CPU load at the boundaries was
22% and 5%. Two-client p95 in microseconds, as above.

| Control | A locked | B candidate | B minus A |
| --- | ---: | ---: | ---: |
| LOOKUP | 11,724 [7,053–18,189] | 12,002 [7,325–15,636] | +371 [−10,865 to +4,444] |
| GETATTR | 4,163 [2,821–6,023] | 3,257 [1,915–3,968] | −795 [−4,108 to +361] |

The independent GETATTR improved in four control pairs, LOOKUP in two.
Keep the shorter lock hold. Neither series establishes a general latency
improvement on remote filesystems.

Separate B runs passed with zero errors. With 1, 8 and 9 readers the
forced late-cookie workload scanned 2,052, 16,416 and 18,468 entries,
with 1, 8 and 10 JUKEBOX replies per procedure. READDIR took 66.54,
563.67 and 733.82 ms. READDIRPLUS took 98.58, 711.30 and 945.53 ms.
The test clock forces retries. These times exclude fixture creation.

All 768 WRITE requests passed the count, flush, verifier and content
checks. For one and two clients respectively, 4 KiB throughput was
0.27 and 0.42 MiB/s with p95 of 19.11 and 25.07 ms. At 32 KiB it was
2.46 and 3.10 MiB/s with p95 of 18.77 and 29.26 ms. Each client issued
128 requests per size. The mounted Linux suite uses local storage.
After testing, the temporary SMB mapping was removed and Vagrant destroyed
the fixture VM and its drives, including the restricted RM01 entries.

### Candidate validation

**After RD01 and RD02.** The server and test sources at
`1372b40fc250d76b805b8fd281daf74b26f9a1f0` passed Vagrant, Node, Python
and Windows loopback UNC in series. After an earlier guest boot timeout,
the temporary Vagrantfile allowed 720 seconds for boot and the launcher
allowed 1,200 seconds for `up`. The guest script, assertions and repository
timeouts were unchanged. The runner destroyed the VM after each attempt.

* **Linux NFSv3.** bento/ubuntu-22.04 202309.08.0, Linux 5.15.0-83-generic,
  local Windows export, TCP via SSH forwarding, hard, nolock, nosharecache,
  rsize and wsize 32,768. Nine readers each saw all 33,000 names once per
  procedure. Including restart mounts and retries, the large directory
  logged 1,470 READDIR and 9,381 READDIRPLUS calls, nine JUKEBOX replies
  per procedure. RENAME, links, name lengths and concurrent mounts passed.
* **Connectathon dc52579.** Groups b, g, s and l passed. CIFS mode skipped
  open/rename and F_FREESP was unavailable. Locking case 13.1 warned twice
  about mmap succeeding. With nolock these locks are client-local. Git and
  Composer passed. Packagist warned that the guest Composer was outdated.
* **Windows.** Node, Python and six integration runner tests passed. Two
  concurrent native builds each passed all five suites. Loopback UNC passed
  all five native suites, including the new first-page check, CP932 and
  sparse writes. Wire tests passed both FILE_SYNC restarts. Earlier attempts
  included RPC timeouts under load and one temporary directory cleanup
  failure. Neither recurred in the final run. The separate Win32 build
  with port offset 33,000 passed the smoke test across 4 GiB. RM02 records
  the last standard-port Actions run, on the older revision.

#### Earlier candidate

The [integration runner](tests/integration/README.md#what-runs) tested
`b5086138faf756e6ae018311b357bd39e9eb2b29` from a clean working tree.
The immediately following RM06 and RM04 commits documented that run.

* **Linux.** Vagrant with bento/ubuntu-22.04 202309.08.0 and Linux
  5.15.0-83-generic mounted a local Windows export over NFSv3 TCP via
  SSH forwarding, hard, nolock, nosharecache, rsize and wsize 32,768.
  RENAME, links, name lengths, concurrent mounts, Git and Composer passed.
  Packagist warned that the guest's Composer version was outdated.
  The runner destroyed the VM and its drives.
* **Mounted listings.** Nine readers each returned all 33,000 names once
  per procedure. Including restart mounts, the server logged 1,470 READDIR
  and 9,383 READDIRPLUS calls on the large directory. Each procedure had
  nine JUKEBOX replies. These counts include retries.
* **Connectathon dc52579.** Groups b, g, s and l passed. CIFS mode skipped
  the open/rename case and F_FREESP was unavailable. Locking test 13.1
  warned twice that mmap succeeded where EAGAIN was expected. With nolock
  the locking group covers client-local locks only.
* **Windows.** Node, Python and loopback UNC passed, including both
  FILE_SYNC process restart cases. All five UNC native suites and two
  concurrent local runs of five suites passed. Five runner tests passed.
  Win32 passed sparse WRITE and CP932. The stamped offset-33000 build passed
  the wire smoke test across 4 GiB and exited cleanly. The later RM02
  run in the register confirmed the standard-port case on a clean runner.

**RM01 and RM05 review.** The native runner now selects ordinary and
restricted creation fixtures independently. An invalid restricted path
no longer redirects the ordinary run. The integration runner requires a
separate UNC creation result and writes the conditional test summary even
when a required UNC result is missing. Regression tests reproduced both
issues before the fixes. Node, Python, loopback UNC, concurrent native
runs and Win32 storage passed after review. The [real ACL check](#creation-results)
subsequently passed.

## C++ and performance investigations

### Local baseline at c5c8bc6

Seven sequential runs of [perf-meta](tests/benchmarks/perf-meta.cpp),
`perf-meta --access` and [perf-tree 1100](tests/benchmarks/perf-tree.cpp)
on local NTFS, one client in process, MSVC 19.44.35229 x64,
`/std:c++14 /O2 /MT`. Each metadata cell summarizes seven **batch means**
of 2,048 calls each. The fixture preloads 256 file handles. No cache flush,
network transport, mounted client or tracing. Two exploratory sets of five
runs each (sandbox and host) are excluded from the timing table.

| Workload | Median (µs/call) | Min–max (µs/call) |
| --- | ---: | ---: |
| GETATTR | 70.86 | 65.73–81.73 |
| LOOKUP, existing name | 189.58 | 170.13–256.06 |
| ACCESS, read request in default run | 68.60 | 65.49–86.76 |
| READ, 3 KiB returned | 99.72 | 87.52–172.06 |
| ACCESS, file `0x3d → 0x3d` | 69.90 | 61.10–90.01 |
| ACCESS, shared file `0x3d → 0x21` | 181.65 | 135.05–796.85 |
| ACCESS, directory `0x1f → 0x0b` | 189.95 | 182.36–258.29 |

READDIR returned the expected 1,100 names in all four passes of every
run. Median pass times were 35.75, 33.88, 33.38 and 35.54 ms in order.
The first pass follows fixture creation and may already benefit from caching.

**Decision.** Profile shared ACCESS and existing-name LOOKUP first.
Two shared ACCESS batch means exceeded 700 µs. Their cause is unknown.
All 17 directory batches returned `0x0b`, including outside the sandbox.
The missing MODIFY and DELETE bits both depend on `FILE_DELETE_CHILD` in
[PlanAccess](src/NFS3Prog.cpp). Check the effective Windows rights and
per-open errors before comparing with the [full-grant fixture](tests/benchmarks/README.md).
These measurements describe one revision and cannot establish a speedup.

### Measurement plan

1. **Start with a comparable workload.** Record revision, toolset, flags,
   architecture, filesystem, effective grants, SMB dialect, RTT, client
   kernel, mount options and concurrency. Keep direct handler, TCP loopback
   and mounted Linux timings separate. Record RPC counts by procedure over
   the workload interval so client caching is visible.
2. **Compare one change at a time.** Use the [same harness](tests/benchmarks/README.md)
   and alternate A/B and B/A order for at least five successful pairs.
   Record failures separately. Report paired deltas, ranges and medians.
   If timing varies materially, repeat before deciding. Collect individual
   request durations with a monotonic clock for p95/p99 and report sample
   counts. Batch means cannot supply these percentiles.
3. **Attribute the cost.** Run an untraced control. For a short diagnostic
   run, use [WPR CPU, File I/O, Disk I/O and Networking profiles](https://learn.microsoft.com/en-us/windows-hardware/test/wpt/built-in-recording-profiles)
   as needed. Filter by PID and workload interval in WPA. Measure lock
   wait and hold times separately with [QPC](https://learn.microsoft.com/en-us/windows/win32/sysinfo/acquiring-high-resolution-time-stamps).
   On remote storage correlate with [SMB Client Shares counters](https://learn.microsoft.com/en-us/windows-server/administration/performance-tuning/role/file-server/smb-file-server).
   Confirm improvements without tracing and recheck client-visible results.

### P2. Identify slow LOOKUP and ACCESS paths

- [x] In [ProcedureLOOKUP](src/NFS3Prog.cpp), time parent resolution,
  name resolution, child open and final parent attribute refresh separately.
  Split existing names, insertions and host-side replacement. In
  [FindOrAdd](src/FileTable.cpp), the first open precedes the table lock,
  but an identity conflict can trigger another open under the lock.
  Measure conflict frequency and unrelated GETATTR latency with one and
  multiple clients before changing synchronization.
- [x] If the locked reopen dominates, prototype unlocking for I/O and
  rechecking path, generation and identity before publishing. Retain the
  [race tests](tests/nfs_setattr_race_test.cpp) and add a paused conflicting
  reopen with an independent reader. Follow [C++ Core Guidelines CP.43](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#Rconc-short).
- [x] For [ACCESS §3.3.4](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.4),
  record the `PlanAccess` mask and count combined and fallback opens in
  `OpenIdentity` and `GrantedAccess`. Compare identical requested and granted masks. Keep
  attribute hints advisory and revalidate object identity. Never cache a
  grant across sharing, attribute or object changes.

**RM07 evidence.** Five alternating pairs of the [metadata profile](tests/benchmarks/README.md#diagnostic-profiles)
compared the locked and unlocked conflict reopen on loopback SMB with
MSVC x64 /O2. Each pair forced 128 replacements alongside GETATTR.
Median mean hold time was 850.85 µs (760.85–943.68) before and 4.27 µs
(3.94–6.15) after. GETATTR p95 improved in all five pairs, with medians
of 2.57 and 1.18 ms. LOOKUP p95 varied and regressed in one pair.
Existing names and pure insertions had zero conflicts. The storage test
paused a reopen and verified a competing publication survived.

On the workspace fixture, 128 directory ACCESS calls each needed six
fallback opens after Windows error 5. A shared file needed three after
error 32. The full file grant required no fallback. These are diagnostic
in-process runs on this host. A remote workload may have a different mix.

### P2. Test the lifetime of an outstanding UNC probe

[SweepMissing](src/FileTable.cpp) uses a single `std::launch::async` task
and polls the [stored future](src/FileTable.h) without waiting on insertion.
The [C++ working draft](https://eel.is/c++draft/futures.state) permits
the last reference to block on release while an async task is unfinished.
[future::get](https://eel.is/c++draft/futures.unique.future) can propagate
a stored exception. The launch catch alone does not cover collection.
The child test reproduced a propagated worker error (exit 74). Collection
now discards that failed batch and enters backoff. On MSVC the child
waited at shutdown until the test released the worker. The existing
future owns the batch and drains without a table or namespace lock.

- [x] Extend the [remote sweep test](tests/file_table_test.cpp) in a child
  process. Pause a probe, request orderly shutdown, then release the probe
  and measure exit time. Separately inject a recoverable worker failure.
  Verify that the next insertion succeeds, stale results cannot retire a
  revalidated slot and a later sweep can run.
- [x] If needed, make draining explicit outside table and namespace locks.
  Keep the single outstanding batch and owned snapshots. Use scoped
  ownership per [C++ Core Guidelines R.1 and CP.20](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines).
  Keep the current [C++14 build](tests/integration/build.cmd) for this work.

### P3. Profile directory scans and synchronous writes on SMB

| Workload | What to measure | Correctness checks before accepting a change |
| --- | --- | --- |
| [READDIR](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.16) and [READDIRPLUS](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.17) | Compare one, eight and nine late readers around the eight-search limit. Count native entries scanned per returned name, metadata opens, page sizes, JUKEBOX retries and total completion time. The 250 ms budget is checked periodically and can be exceeded by one slow call. | Preserve names exactly once, EOF, cookie progress and BAD_COOKIE after mutation. Exclude attributes and handles from dircount. Test exact and one-byte-short maxcount against the encoded success arm including [XDR padding](https://www.rfc-editor.org/rfc/rfc4506.html#section-4.11). Repeat the [mounted-client scenario](tests/integration/README.md#what-runs). |
| [WRITE](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.7) and [COMMIT](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.21) | Separate write and [FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers) time in [WriteAndFlush](src/NFS3Prog.cpp). Report verified MiB/s, errors and latency by request size and concurrency. | Keep FILE_SYNC acknowledgements behind successful flushes for data writes. Recheck short writes, failed flushes, verifier agreement and [restart readback](tests/rpc_tcp_node_test.js). Deferring flushes would require a separate durability and COMMIT design. |

**RM09 results.** One [directory profile](tests/benchmarks/README.md#diagnostic-profiles)
on loopback SMB with interleaved cursors and forced scan budget expiry.
Both procedures scanned 513 native entries per returned name at this
late cookie. Each page returned four names. READDIR used 216 bytes per
page and READDIRPLUS used 856. Times include immediate retries. These
single samples do not establish a scaling trend.

| Readers | Scanned | OpenIdentity calls | JUKEBOX replies | READDIR ms | READDIRPLUS ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 2,052 | 6 | 1 | 13.80 | 10.52 |
| 8 | 16,416 | 48 | 8 | 97.72 | 84.57 |
| 9 | 18,468 | 55 | 10 | 90.10 | 136.79 |

**RM10 results.** [Direct WRITE profile](tests/benchmarks/README.md#diagnostic-profiles)
on loopback SMB, x64 MSVC C++14 /O2 /MT, one isolated run. Each writer
issued 128 FILE_SYNC requests on its own file. All 768 completed with
zero errors. An earlier run overlapped other tests and had higher p95
latency (up to 71.45 ms). Do not use these samples as regression thresholds.

| KiB | Writers | Verified MiB/s | Mean write µs | Mean flush µs | Request p50 / p95 / p99 ms |
| ---: | ---: | ---: | ---: | ---: | --- |
| 4 | 1 | 0.31 | 96.84 | 2,026.05 | 12.13 / 14.92 / 25.55 |
| 4 | 2 | 0.37 | 104.86 | 1,910.45 | 17.88 / 28.90 / 43.59 |
| 32 | 1 | 2.54 | 110.38 | 2,008.51 | 11.86 / 14.56 / 28.92 |
| 32 | 2 | 4.24 | 141.86 | 2,794.34 | 12.44 / 25.03 / 29.26 |

Flushing cost more than writing in every batch. Neither operation alone
accounts for the request latency. Keep the synchronous durability contract
and measure open, validation and close costs before considering changes.

## Limits to monitor

| Observed behavior | When to revisit |
| --- | --- |
| [File table](TECHNICAL_DEBT.md#rpc-concurrency-and-handle-lifetime) reclaims stale slots incrementally and has no hard cap on live handles. | Track occupied and free slots, peak vector capacity, process private bytes and Windows handle count through create/delete cycles. Preserve [opaque handle identity](https://www.rfc-editor.org/rfc/rfc1813.html#section-2.6) across slot reuse. |
| [MOUNT records](TECHNICAL_DEBT.md#startup-exports-and-removal) have no expiry. An oversized DUMP returns RPC SYSTEM_ERR. | [DUMP §5.2.2](https://www.rfc-editor.org/rfc/rfc1813.html#section-5.2.2) describes removal via UMNT or UMNTALL and anticipates stale records. Measure retained pairs and encoded sizes over both transports. Treat automatic expiry as a compatibility decision. |
| [Directory replacement](TECHNICAL_DEBT.md#nfsv3-file-types-and-directory-operations) can return NOTSUPP on SMB. | [RENAME §3.3.14](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.14) requires client-visible atomicity. Test empty and nonempty destinations on each target server. Preserve both directories on unsupported systems and avoid delete-then-rename. |

## Already covered in the repository

These entries point to existing tests and recorded results. They do not
certify a particular release build.

- [Directory pagination](TECHNICAL_DEBT.md#directory-pagination) covers
  concurrent readers, checkpoint pressure, cookie replay and CP932 boundaries.
- [Creation and directory operations](TECHNICAL_DEBT.md#nfsv3-file-types-and-directory-operations)
  cover handle-based rollback when permitted and parent metadata on errors.
- [WRITE and UNC regressions](TECHNICAL_DEBT.md#covered-since-the-write-mutation-experiment)
  cover overlapping writes, lost replies, process restart and long UNC paths.
  The restart test keeps the host and storage powered.
- [ACCESS](TECHNICAL_DEBT.md#reusing-the-identity-open) reuses validated
  opens. [Remote file-table probes](TECHNICAL_DEBT.md#rpc-concurrency-and-handle-lifetime)
  run asynchronously with regression tests for late results.
