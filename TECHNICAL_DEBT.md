# Technical debt

See the [roadmap](ROADMAP.md) for priorities, proposed checks and known limits.

## Remaining work

**Creation on restricted shares.** The [real ACL check](ROADMAP.md#creation-results)
passed on Samba 4.19.5. CREATE and MKDIR can leave a new entry in place
if initialization fails after retrying without delete access. Clients must
check the name after an error. On the tested Samba 4.15.13 configuration,
changing directory creation times caused stale handles. Compatibility
with servers that report unstable creation times remains a limitation.

## RPC concurrency and handle lifetime

[`checkIndependentRpc`](tests/nfs_storage_test.cpp) pauses WRITE after
the seek. Portmapper NULL, a mount handle lookup and a separate GETATTR
must finish before the writer resumes. The registry protects program
lifetime during dispatch. MOUNT and NFS share a namespace lock so a mount
cannot observe a rename halfway through its file table update.
Namespace changes and guarded SETATTR remain exclusive. RENAME releases
the namespace lock during retries and rechecks both parents on return.

MOUNT keeps the RPC streams and client address local to each request.
The registry lock protects the client records and the published aliases.
MNT copies the longest matching alias before resolving Windows paths
and getting a handle. It records a successful mount after that work.
Path-file checks and reloads still serialize with each other under a
separate lock. Refresh can add aliases but cannot rebind an existing one.
The [mount suite](tests/mount_policy_test.cpp) pauses path resolution and
requires DUMP, UMNT, refresh, a second MNT and UMNTALL to finish before
the first request resumes. It checks both the returned paths and records.

The [READ race test](tests/nfs_setattr_race_test.cpp) pauses a request
between resolving a handle and opening the file. A second thread must be
able to reuse the slot before READ resumes. The file table checks the full
handle again after opening so the older request leaves the new slot intact.

The same test moves a file away just before WRITE opens it for data.
The reply must be `NFS3ERR_STALE` with both weak cache consistency fields
absent. A missing child name in LOOKUP still returns `NFS3ERR_NOENT`.
In the [storage suite](tests/nfs_storage_test.cpp), `checkMetadata`
replaces a name after FSINFO or PATHCONF opens the original file. Each
reply must describe the original file ID and size. Both procedures use
the same validated Windows handle for identity and attributes.

A failed handle lookup preserves the Windows error through metadata
open, path resolution and the final identity check on a data handle.
Access and sharing failures return NFS3ERR_ACCES. A network I/O failure
returns NFS3ERR_IO. Missing objects and mismatched generations return
NFS3ERR_STALE. The [storage suite](tests/nfs_storage_test.cpp) injects
failures during open and at both stages of WRITE, verifies unchanged
contents and reuses the same handle after recovery.

The [file table test](tests/file_table_test.cpp) retires and reacquires the
same live file 2,000 times in one slot. Each reuse changes the generation
in bytes 16–23 of the handle. The server epoch stays in bytes 24–31.
Both fields fit the 32-byte MOUNT v1 handle. The storage suite also checks
that GETATTR rejects the previous generation after REMOVE and CREATE.

After a host-side deletion, a missing handle lookup checks the path and
export again outside the table lock. Retirement requires the same handle
generation at the same path. A sharing violation or a concurrent rename
keeps the handle live. The table also samples older slots when new names
arrive, so files deleted outside NFS need not be requested again. Starting
at 256 occupied slots, it normally checks one slot per 16 new entries.
A confirmed deletion accelerates the next 32 probes to at most two per
addition. This is incremental reclamation, with no background timer or
hard limit on live handles. A probe lasting at least 32 ms suspends
speculative work for one second across the table. Direct stale-handle
checks continue during the pause.

The table checks the sampled path, which can belong to a different
export from the triggering request. Local probes run inline. A standard
or extended UNC path sends the rest of the batch to one asynchronous
task. It owns copies of the paths, export roots and handles. Insertions
skip speculative work while the task is running. There is no queue.
A later insertion collects the result without waiting and retires a
missing entry only if its path and handle still match and no successful
open has revalidated it or a descendant since sampling. A slot therefore becomes
available one or more insertions later than with an inline check.

The [native file-table test](tests/file_table_test.cpp) checks 2,048
host deletions with a live sibling. Its separate `--remote-sweep` case
requires the triggering lookup and another insertion to finish while
the probe is paused. It advances a test clock through backoff and
checks both a restored file and a replacement in the same slot. If a
slow first probe stops a two-slot batch, the next sweep must revisit
the second slot. The [UNC integration suite](tests/integration/README.md)
runs that case against an SMB export.

In six alternating pairs against `91d0b97` on a Windows loopback SMB
share (MSVC x64, /O2), an in-process NFSv3 LOOKUP added the 256th
entry and triggered the first probe. With a 100 ms pause injected
after the SMB call, the synchronous version took a median of 105.22 ms
per LOOKUP and the asynchronous version took 5.38 ms. Without the delay,
medians were 4.31 ms and 4.64 ms respectively. The fast-share timings
overlapped. This measures the effect of waiting for a slow probe,
with no NFS transport or physical network in the measurement.
In a separate run on the same share, 2,048 create, lookup and delete
cycles reused 1,628 slots and reached slot 420. The export handle
remained valid and the first deleted file's handle was stale.

In a separate local MSVC x64 comparison with `75627aa`, creating,
acquiring and deleting 20,000 distinct files reached slot 271 instead
of 20,000. Process private memory was 768 KiB at each 5,000-file sample
and 6,992 KiB at the baseline endpoint. Both processes held 61 Windows
handles. Across five alternating runs of 4,096 live files, median cold
metadata lookup time was 319 ms versus 295 ms on the baseline. Warm
medians were 287 ms versus 319 ms. These timings varied between runs.
The extra probes can cost more on a remote share.

## Directory pagination

`checkIndependentListings` pauses a READDIR scan while READDIRPLUS
lists another directory. The cache lock protects window lookup, transfer
of a search handle and publication. Scans run outside that lock. An active
reply holds its window until it finishes, even if the cache evicts it.

`checkConcurrentScan` pauses a cold scan until a second request joins.
READDIR and READDIRPLUS share a scan for the same directory, verifier,
window and restart mode. In the 3,300-file fixture the two late requests
visit 3,302 native entries in total, including the two dot entries. Each reply still
checks its own size budget and final verifier. Only the first successful
reply publishes the window. Tests cover a small first reply budget, an
invalid late cookie and simultaneous first pages.

In the [native storage suite](tests/nfs_storage_test.cpp),
`checkDirectoryWindows` saves a READDIR cursor beyond entry 3,072 and
lists eight small sibling directories. READDIR and READDIRPLUS must resume
with the same names, cookies and EOF without another scan. A fresh handler
reconstructs the prefix once and reuses it on retry. A jump from the first
window to the fourth continues at entry 1,024.

On slow storage each file ID can cost a network round trip. Both procedures
check the elapsed metadata time every 16 entries and return a partial
page once it reaches 250 ms. This is a soft budget. An individual Windows
call can take longer. The native test advances a simulated clock and checks
the complete sequence of names, cookies and EOF across shortened pages.

The cache retains at most eight open searches and 64 windows of up to
1,024 names, with an estimated 2 MiB budget including IDs and search buffers.
READDIR uses the batch ID when available. Reparse points and missing IDs
still need per-name opens. A directory search retains its current native
batch across window boundaries. A failure after the first batch returns
an error instead of restarting in the middle of a listing.

UNC listings retain the extra open before calculating the cookie verifier.
On the [tested SMB share](ROADMAP.md#directory-optimizations-after-rm09),
the first open could report timestamps from before a child was added.
`checkUncFirstPage` populates a directory after LOOKUP, checks both listing
procedures and compares the returned child ID with a separate open.

A cold cookie with no retained window still requires walking the prefix.
The server checks the elapsed time every 1,024 skipped names. If more
prefix remains after 250 ms or 16,384 skipped names, it rechecks the
directory verifier and saves the open search and next name. It returns
[`NFS3ERR_JUKEBOX`](https://www.rfc-editor.org/rfc/rfc1813.html#section-2.6)
so the client can retry the same cookie. READDIR and READDIRPLUS can
resume each other's work. A new listing of the same unchanged directory
keeps unfinished searches. Only a retry for the same target window can
consume one.
A changed verifier takes precedence and returns `NFS3ERR_BAD_COOKIE`.
The storage suite simulates a slow scan, interleaves a second reader
between retries and checks that the original request resumes at entry
2,048. A separate case changes the directory before the checkpoint.
In a separate 18,000-file native check, a fresh handler received cookie
17,800, stopped at 16,384 names, then served READDIRPLUS and a READDIR
replay with 18,002 names visited in total, including the two dot entries.

Nine late readers used to evict each other's unfinished searches in
round-robin order. In `checkLateReaders`, each reader requests cookie
2,048 in a separate directory with 2,050 files. The simulated clock
limits prefix scans to 1,024 entries per call. After three rounds on
`5328df2`, the server had visited 27,648 entries, returned 27 JUKEBOX
replies and completed zero listings. The same schedule now finishes all
nine in three rounds with 10 JUKEBOX replies and 18,468 entries visited,
including the dot entries, with no repeated prefix work.

The cache reserves a slot before starting a scan that might need a
checkpoint. If all eight slots hold unfinished work, another such scan
returns JUKEBOX without walking the prefix. Cached pages, short scans and
retries of the reserved windows can proceed. Under pressure the oldest
checkpoint can be reclaimed after 30 seconds without progress. The test
also pauses the eighth scan while the ninth arrives and advances the
clock to simulate abandoned readers.

The [Vagrant suite](tests/integration/README.md) checks both procedures
with nine Linux readers paused in different windows of the same directory.
Two more mounts restart the listing before the readers resume and during
the retry delay. On Linux 5.15.0-83-generic each reader returned all
33,000 names exactly once. Across two runs the server logged nine
or ten JUKEBOX replies per procedure. The ninth reader can need a
second retry if no other reader left a usable search.

The original mounted-client check used Ubuntu 22.04.3, Linux 5.15.0-83-generic
and three independent read-only NFSv3 TCP mounts with `hard,nolock,nosharecache`.
After reading 20,000 of 24,000 names through the first mount, start a
fresh listing on the second mount. Start another listing on the third
mount two seconds later, during the kernel's retry delay. Before the
fix, the third listing discarded the checkpoint, causing a second
JUKEBOX reply for the same cookie. With the fix, READDIR and READDIRPLUS
each needed one retry after five seconds, with a new RPC XID and unchanged
cookie and verifier. Both listings returned all 24,000 names exactly once.

In five paired local runs against `f2bacb7`, four
resumes at cookie 8,800 in a 9,000-file directory, each after listing
eight siblings, went from 36,008 extra native entries scanned to zero.

`checkCp932Pagination` tests READDIRPLUS with three-, four- and five-byte
names ending in the CP932 character whose last byte is `0x5c`. A `dircount`
one byte short must return `NFS3ERR_TOOSMALL`. The exact budget must
return the intact name at the same cursor, match the LOOKUP file ID and
handle, and stay within `maxcount`. The suite reports a skip when Windows
cannot select CP932.

`checkPlusPagination` also covers READDIRPLUS byte limits, EOF, rename
and handle reuse since `1dea81c`.

## ACCESS cost

The [metadata benchmark](tests/benchmarks/README.md) compared `dbc4450`
with `66cf08f` on local NTFS, Windows 11 Pro, Core i7-9700F, MSVC 19.44
x64 `/O2 /MT`. Each cell gives median microseconds per call across
alternating A/B and B/A runs, with the range of run means in brackets.
The direct handler used ten pairs of 2,048 calls. TCP used six pairs of
1,024 sequential calls per case over a persistent loopback connection
after 256 warm-up calls. Both used 256 previously looked-up files or
their parent directory. No cache flush, VM or mounted client was involved.

| Request | Direct before | Direct after | TCP before | TCP after |
| --- | ---: | ---: | ---: | ---: |
| No bits | 101 [91–119] | 102 [90–181] | 196 [177–205] | 203 [185–212] |
| Read | 95 [81–126] | 143 [131–193] | 193 [175–202] | 255 [217–283] |
| All file rights | 100 [90–154] | 153 [129–186] | 190 [159–201] | 260 [254–266] |
| All directory rights | 92 [84–107] | 139 [119–233] | 169 [148–206] | 250 [245–260] |
| File, sharing denies write and delete | 100 [92–163] | 338 [311–575] | 194 [158–210] | 445 [412–472] |

Separate instrumented builds counted one Windows open per call before the
change. With the new checks an empty mask still needs one open. A successful
combined probe needs two in total. The sharing case needs six attempts
and three successful file information queries. The old server echoed
`0x3d` even in that case. The new server returns `0x21` (read and execute).
Any optimization must preserve partial grants and reject a replacement
object. The measurements describe individual RPCs. Application impact
depends on the client's ACCESS frequency and permission cache.

### Reusing the identity open

The optimized handler asks for the predicted rights on the identity open.
The file table stores an attribute hint, never a grant. Validated ACCESS
requests refresh the hint even without an intervening LOOKUP. ACCESS recomputes
the mask from the open object and checks the resolved name after sampling
attributes. If the mask or name differs, it probes the path again and
compares file IDs. A sharing conflict can still leave read and execute
available. Separate instrumented builds counted one Windows open instead
of two for full grants, and four attempts instead of six for the shared
file. Both versions returned `0x21` for that file.

Compared with `db69041`, the following measurements used the same Windows
host and the same direct and TCP workloads as above. These runs predate
the hint refresh for read-only transitions and used stable attributes.
Times are medians of batch means in microseconds per call. The paired
change is the median of the percentage changes within alternating A/B
and B/A pairs.

| Workload | Before | Optimized | Paired change | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| Direct, no bits | 72.7 | 76.8 | +1.8% | 3/10 |
| Direct, read | 120.8 | 83.0 | −31.2% | 10/10 |
| Direct, all file rights | 121.9 | 82.4 | −30.8% | 10/10 |
| Direct, all directory rights | 112.1 | 69.8 | −32.1% | 10/10 |
| Direct, shared file | 250.6 | 167.5 | −32.0% | 10/10 |
| TCP, no bits | 141.2 | 137.4 | −1.7% | 3/6 |
| TCP, read | 202.6 | 149.6 | −24.7% | 6/6 |
| TCP, all file rights | 215.0 | 140.2 | −24.1% | 6/6 |
| TCP, all directory rights | 182.7 | 133.3 | −23.3% | 6/6 |
| TCP, shared file | 334.6 | 261.6 | −21.8% | 6/6 |
| Linux, write allowed | 667 | 655 | −7.0% | 24/32 |
| Linux, write denied by sharing | 775 | 690 | −10.4% | 27/32 |

The empty mask still needs one open. Its direct median increased by
4.1 µs and the TCP result went the other way. For Linux, comparing the
two medians directly gives −1.9% and −11.0%. The paired column compares
adjacent batches to limit the effect of changes in host load.

The mounted client was Ubuntu 22.04.3, kernel 5.15.0-83-generic, in a
two-vCPU VirtualBox VM using NAT. Both servers exported local NTFS files
over NFSv3/TCP with separate ports and `nosharecache,nolock` mounts.
After one warm-up pair, each round used a fresh non-root effective UID
and 128 paths per case. The client primed paths with `stat` and checked
the parent outside the timer. It timed `os.access(..., W_OK, effective_ids=True)`
and verified every result. An immediate read-permission pass succeeded
in both cases. Kernel `/proc/self/mountstats` deltas showed exactly 128
ACCESS calls per write-check batch, no retransmissions or other RPCs,
and zero RPCs for the repeat passes. Cached checks took roughly 1–2 µs.
These results measure permission checks on warm paths. A workload served
by the Linux permission cache sees little benefit.

## Startup, exports and removal

The [integration runner](tests/run_integration.py) checks missing arguments,
invalid IDs, IPv4 addresses, log values, unknown options and unusable
exports before listener startup. The [mount suite](tests/mount_policy_test.cpp)
also checks that unchanged path files are not reparsed, missing directories
are retried, and same-length edits with restored last-write times are
detected when the filesystem change time differs. Two writes can share
a clock tick. The test sets and verifies the timestamps after closing the
writer. It also checks that a second edit preserving all four stamp fields
is picked up by explicit `refresh`. The
[socket suite](tests/socket_callback_test.cpp) checks that TCP and UDP
reject ports outside the 16-bit range before conversion.

On local NTFS with MSVC x64 `/O2`, ten alternating pairs compared the
working tree with `84e8522`. For 500 aliases of one directory and 100
successive MOUNT v3 calls to the same alias after initial registration,
median time fell from 160.2 ms (137.9–207.3) to 37.0 ms (30.8–88.4).
This measures direct handler calls and excludes network and VM overhead.

The [mount suite](tests/mount_policy_test.cpp) compares the full MOUNT
EXPORT reply for versions 1 and 3, including an empty list, all four XDR
padding lengths and a single end marker. It also checks 105 clients and
selective unmounts. The [RPC suite](tests/rpc_tcp_node_test.js) verifies
the [MOUNT DUMP](https://www.rfc-editor.org/rfc/rfc1813.html#section-5.2.2)
reply over TCP and UDP after duplicate mounts, a failed mount, directory
removal, UMNT, UMNTALL and console reset. Records are in memory. There is
no client expiry. When the complete list exceeds the TCP output buffer or
the IPv4 UDP payload limit, the dispatcher returns RPC SYSTEM_ERR with
the original XID. The client can retry a large UDP query over TCP.

The [RPC suite](tests/rpc_tcp_node_test.js) compares portmapper DUMP with
GETPORT over TCP and UDP on offset ports, including MOUNT v1 and v3.
It waits for two console resets and reuses the original handle to check
file contents, UID/GID and service availability after each reset.

The same suite checks `PROG_MISMATCH` and the supported version range
before dispatch. MOUNT accepts only versions 1 and 3, even though its
range spans version 2. PORTMAP accepts only version 2. Invalid XDR
booleans in SETATTR, CREATE and MKDIR produce RPC `GARBAGE_ARGS`.
READ and WRITE on a directory return `NFS3ERR_INVAL` over TCP and UDP.
The storage suite checks the same status on symbolic links with both
missing and existing targets.

`checkRemovalTypes` in the [storage suite](tests/nfs_storage_test.cpp)
checks that RMDIR on a nonempty read-only directory returns
`NFS3ERR_NOTEMPTY` and preserves the flag and child data. After removing
the child, the same request must succeed. REMOVE also distinguishes a
sharing or access denial from a file disappearing during deletion, with
directory attributes before and after the operation.

## NFSv3 file types and directory operations

PATHCONF reports a 255-byte component limit with no truncation. For a
complete overlong name the decoder skips the padded string and continues
decoding the request. The [RPC suite](tests/rpc_tcp_node_test.js) checks
NFS3ERR_NAMETOOLONG over TCP and UDP and RPC GARBAGE_ARGS for missing
data, padding or trailing arguments. See the [RFC 1813 filename rules](https://www.rfc-editor.org/rfc/rfc1813.html#section-3).

LINK opens the source by handle and holds it without delete sharing
through CreateHardLink. The [race suite](tests/nfs_setattr_race_test.cpp)
replaces the source before that open and checks for STALE and no new
link. The storage suite checks that the name cannot move during creation
and can disappear immediately afterwards.

MKDIR and SYMLINK derive the optional handle and attributes from one
validated post-creation open. The storage suite replaces the name after
the handle lookup and checks the original file ID, type and subsequent
handle invalidation. SYMLINK and MKDIR without timestamp requests still
create the entry and open it for metadata in separate operations.

For [MKDIR](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.9)
with client or server timestamps, WinNFSd uses
[`NtCreateFile`](https://learn.microsoft.com/en-us/windows/win32/api/winternl/nf-winternl-ntcreatefile)
with `FILE_CREATE` relative to the open parent. A junction requires a
separate validated handle to its target. The creation handle identifies
the directory for timestamp updates and cleanup even if its name moves.
If setting the times fails, Windows checks emptiness when marking that
handle for deletion. WinNFSd never retries deletion by name.

`checkMkdirRollback` in the [storage suite](tests/nfs_storage_test.cpp)
injects a timestamp failure, verifies absence and retries the same request.
It also adds a child or replaces the directory just before the update.
The child and replacement survive. If the original is renamed and the
update succeeds, the reply omits both optional fields for the replacement.
The [RPC suite](tests/rpc_tcp_node_test.js) checks timestamps and duplicate
names over TCP and UDP. The [junction suite](tests/junction_isolation_test.js)
verifies creation through an internal junction, including a CP932 name.

For [RENAME](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.14)
over an existing directory, Windows checks emptiness and replaces the
target in a single `FileRenameInfoEx` operation with POSIX semantics.
The [storage suite](tests/nfs_storage_test.cpp) checks mixed types and
nonempty targets, both of which return `NFS3ERR_EXIST`. Successful
replacement preserves the source and child handles and retires the old
target handle. The [RPC suite](tests/rpc_tcp_node_test.js) verifies the
result over TCP and UDP. The Windows redirector rejected this operation
both on loopback and against the [Samba VM](ROADMAP.md#separate-smb-host-results)
for empty and occupied targets. In that case WinNFSd returns `NFS3ERR_NOTSUPP` and
leaves both directories intact. It never removes the target first.

`checkCreationAttributes` in the [storage suite](tests/nfs_storage_test.cpp)
checks CREATE and MKDIR replies and subsequent GETATTR, including invalid
nanoseconds, client timestamps, size, configured identity and fixed mode.
It checks GUARDED duplicates and UNCHECKED updates with server time.
Invalid timestamps fail before creation. When a regular file needs size
or time initialization, WinNFSd requests delete access on the first open.
GUARDED uses `CREATE_NEW`. UNCHECKED uses the
[`OPEN_ALWAYS` result](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilea)
to distinguish creation from reuse in one call. If initialization fails,
only a newly created file can be marked for deletion on that same handle.
The test injects a timestamp failure after sizing the file to seven bytes.
Both modes must return IO and a subsequent LOOKUP must return NOENT.
The test checks that an UNCHECKED timestamp update preserves an existing
file's handle and bytes on failure and succeeds alongside a host writer.
It also simulates denial of delete access and checks ordinary creation
and GUARDED duplicates. Without delete access a later error can leave
the new file in place. Changes already made to an existing file are
not rolled back.

[CREATE](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.8),
MKDIR and [SYMLINK](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.10)
sample the same open parent directory before and after the operation.
`checkMkdir` replaces its name during a failed request and checks the
original file ID in the reply. `checkSymlink` checks both snapshots
on success and on a duplicate name. Over TCP and UDP the
[RPC suite](tests/rpc_tcp_node_test.js) checks the parent ID on a
successful GUARDED CREATE, its duplicate and a failed SYMLINK with
an empty target. Both failure replies carry 120 bytes including status.

The [storage suite](tests/nfs_storage_test.cpp) checks that GETATTR and
LOOKUP report regular files as `NF3REG` even when Windows sets only
READONLY or HIDDEN. The [RPC suite](tests/rpc_tcp_node_test.js) uses a
regular file as a parent over TCP and UDP and checks `NFS3ERR_NOTDIR`
for LOOKUP, CREATE, MKDIR, SYMLINK, REMOVE, RMDIR, both sides of RENAME
and LINK. A stale parent still returns `NFS3ERR_STALE`. A validated
directory junction remains traversable even though its own type is a
link. See [RFC 1813 §3.3.3](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.3).

`checkMkdir` simulates a failed creation while another creator supplies
the name. The reply must preserve the failure and only include directory
cache consistency data. `checkHardLink` checks duplicate names, injected
Windows errors, the shared file ID and a successful link whose source
name disappears before optional attributes can be read. Both tests check
the encoded reply layouts for [MKDIR](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.9)
and [LINK](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.15).

## Covered since the WRITE mutation experiment

The [Node suite](tests/rpc_tcp_node_test.js) checks a middle overwrite
over TCP and UDP in separate files. Both transports must return the byte
count, FILE_SYNC, full file sizes in WCC and a verifier matching COMMIT.
`checkLostWriteReply` discards a successful TCP reply before RPC decoding
and repeats the same extending WRITE on a fresh connection. GETATTR and
READ verify the exact file after each attempt.

In [`checkSharedWrites`](tests/nfs_storage_test.cpp), a Windows writer
appends four bytes while the NFS WRITE is in progress. WCC must report
8 bytes before and 12 after. GETATTR, READ and the host file confirm
the final size and contents (`DANEXTSTTAIL`).

The [native runner regression](tests/test_native_runner.py) forces two
concurrent builds to compete for the same workspace. Each run reserves its
own directory for binaries and test data. Where available, one run uses
the 8.3 alias of the shared parent. The storage suite now registers the
normalized export path used for handles, fixing the [CREATE failure with
status 70](https://github.com/catalinux/winnfsd/actions/runs/52103775005).

The two cases missed at `1200180` are covered by
[`checkWriteBoundaries`](tests/nfs_storage_test.cpp) as of `1dea81c`.
A zero-byte WRITE beyond EOF preserves the file, and a middle overwrite
reports the full file size in WCC. Both cases verify subsequent GETATTR
and READ results.

[`checkLargeWrites`](tests/nfs_storage_test.cpp) issues two four-byte
FILE_SYNC writes to a sparse file, starting two bytes below 4 GiB and
four bytes above it. The test checks the acknowledged counts, verifier,
64-bit GETATTR sizes, READ data, EOF and zero-filled gap. An unchanged
marker at offset 4 guards against a second write wrapping to 32 bits.
The test reports a skip when the filesystem does not support sparse files.

[`checkRenameDuringScan`](tests/nfs_storage_test.cpp) renames a file on
the host during both READDIR and READDIRPLUS enumeration. Each request
must return NFS3ERR_BAD_COOKIE without a partial page. Restarting at
cookie zero must list the new name and its sibling exactly once, with
no stale name.

[`checkFileSyncRestart`](tests/rpc_tcp_node_test.js) verifies an acknowledged
FILE_SYNC overwrite and extension across forced server restarts on local
and UNC exports. It checks stale handles, fresh GETATTR sizes and the full
READ result. Power loss remains outside this process-level test.

The [UNC LOOKUP regression](tests/integration/README.md#unc-lookup-at-278-characters)
covers four path lengths, including the 278-character case where Windows
returned error 58 during final path resolution. The file table checks the
normalized name on the same handle before accepting an alternative result.

The [native storage test](tests/nfs_storage_test.cpp) pauses one writer
after seeking, completes the other write, then releases the first. Both
Windows-last and NFS-last runs verify the two-byte overlap, adjacent
ranges, file size and readback. The [Node test](tests/rpc_tcp_node_test.js)
also sends overlapping FILE_SYNC requests on two TCP connections and
checks that the host and NFS agree on one of the two complete results.
