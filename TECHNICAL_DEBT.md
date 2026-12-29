# Technical debt

## RPC concurrency and handle lifetime

[`checkIndependentRpc`](tests/nfs_storage_test.cpp) pauses WRITE after
the seek. Portmapper NULL, a mount handle lookup and a separate GETATTR
must finish before the writer resumes. The registry protects program
lifetime during dispatch. MOUNT and NFS share a namespace lock so a mount
cannot observe a rename halfway through its file table update.
Namespace changes and guarded SETATTR remain exclusive. RENAME releases
the namespace lock during retries and rechecks both parents on return.

The [READ race test](tests/nfs_setattr_race_test.cpp) pauses a request
between resolving a handle and opening the file. A second thread must be
able to reuse the slot before READ resumes. The file table checks the full
handle again after opening so the older request leaves the new slot intact.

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
hard limit on live handles. The file table test deletes 2,048 unique host
files and verifies slot reuse while retaining a live sibling.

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
window and restart mode. In the 2,200-file fixture the two late requests
visit 2,202 native entries in total, down from 4,404. Each reply still
checks its own size budget and final verifier. Only the first successful
reply publishes the window. Tests cover a small first reply budget, an
invalid late cookie and simultaneous first pages.

In the [native storage suite](tests/nfs_storage_test.cpp),
`checkDirectoryWindows` saves a READDIR cursor beyond entry 2,048 and
lists eight small sibling directories. READDIR and READDIRPLUS must resume
with the same names, cookies and EOF without another scan. A fresh handler
reconstructs the prefix once and reuses it on retry. A jump from the first
window to the third continues at entry 1,024.

On slow storage each file ID can cost a network round trip. Both procedures
check the elapsed metadata time every 16 entries and return a partial
page once it reaches 250 ms. This is a soft budget. An individual Windows
call can take longer. The native test advances a simulated clock and checks
the complete sequence of names, cookies and EOF across shortened pages.

The cache retains at most eight open searches and 64 windows of up to
1,024 names, with an estimated 2 MiB budget for windows and names.
A cold cookie with no retained window or earlier search still requires
walking the prefix. In five paired local runs against `f2bacb7`, four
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

## Startup, exports and removal

The [integration runner](tests/run_integration.py) checks missing arguments,
invalid IDs, IPv4 addresses, log values, unknown options and unusable
exports before listener startup. The [mount suite](tests/mount_policy_test.cpp)
also adds an export to a running server's path file and mounts it. The
[socket suite](tests/socket_callback_test.cpp) checks that TCP and UDP
reject ports outside the 16-bit range before conversion.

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

`checkRemovalTypes` in the [storage suite](tests/nfs_storage_test.cpp)
checks that RMDIR on a nonempty read-only directory returns
`NFS3ERR_NOTEMPTY` and preserves the flag and child data. After removing
the child, the same request must succeed. REMOVE also distinguishes a
sharing or access denial from a file disappearing during deletion, with
directory attributes before and after the operation.

## NFSv3 file types and directory operations

`checkCreationAttributes` in the [storage suite](tests/nfs_storage_test.cpp)
checks CREATE and MKDIR replies and subsequent GETATTR, including invalid
nanoseconds, client timestamps, size, configured identity and fixed mode.
It checks GUARDED duplicates and UNCHECKED updates with server time.
Invalid timestamps fail before creation. Windows creation and timestamp
updates are separate operations, so an I/O failure during the update can
leave the new entry in place.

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
