# Technical debt

All seven items from this review have regression coverage. No items from
the review remain open.

## Directory pagination

In the [native storage suite](tests/nfs_storage_test.cpp),
`checkDirectoryWindows` saves a READDIR cursor beyond entry 1,024 and
lists eight other directories to evict the cached windows. Resuming must
trigger a new scan. Both the resume and a retry from the same cursor must
reproduce the uninterrupted listing's names, cookies and EOF.

`checkCp932Pagination` tests READDIRPLUS with three-, four- and five-byte
names ending in the CP932 character whose last byte is `0x5c`. A `dircount`
one byte short must return `NFS3ERR_TOOSMALL`. The exact budget must
return the intact name at the same cursor, match the LOOKUP file ID and
handle, and stay within `maxcount`. The suite reports a skip when Windows
cannot select CP932.

`checkPlusPagination` also covers READDIRPLUS byte limits, EOF, rename
and handle reuse since `1dea81c`.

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
