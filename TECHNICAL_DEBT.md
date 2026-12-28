# Technical debt

Commit `1dea81c` already covers READDIRPLUS byte
limits, retry after a small buffer, EOF, rename and handle reuse in the
[native storage suite](tests/nfs_storage_test.cpp). The remaining items
below are test gaps.

## Medium priority

- [ ] **Resume an unchanged listing after cache eviction.**
  Extend `checkDirectoryWindows` to save a cursor beyond the first 1,024
  entries. List enough other directories to evict all eight cached windows,
  then resume and retry the saved cursor. Compare the returned names and
  cookies with an uninterrupted listing. Check for gaps, duplicates, names
  from another directory and premature EOF.

- [ ] **Check multibyte names at XDR size boundaries.**
  Extend `checkCp932` with names whose encoded lengths straddle a four-byte
  boundary, including the existing character with trailing byte `0x5c`.
  Exercise READDIRPLUS with `dircount` one byte below the required entry
  size and then at the exact size. Expect `NFS3ERR_TOOSMALL` followed by
  the intact name at the same cursor. Verify the file ID against LOOKUP and
  the response size against `maxcount`. Record a skip if CP932 is unavailable.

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
