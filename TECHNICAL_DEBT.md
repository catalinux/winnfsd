# Technical debt

Reviewed against `aa7a1a7`. Commit `1dea81c` already covers READDIRPLUS byte
limits, retry after a small buffer, EOF, rename and handle reuse in the
[native storage suite](tests/nfs_storage_test.cpp). The remaining pagination
items below are test gaps. The Windows findings describe observed failures.

## High priority

- [ ] **Verify acknowledged FILE_SYNC writes after a server crash.**
  The [storage suite](tests/nfs_storage_test.cpp) checks flush errors and
  stale handles after restart. Add a test that waits for a successful
  FILE_SYNC reply, terminates the disposable server process without a clean
  shutdown, then restarts it on the same export. Obtain a fresh handle and
  verify the acknowledged bytes, file size and surrounding data through
  READ and GETATTR. This covers process failure only. Power loss requires
  a separate storage test.

- [ ] **Check valid writes across the 4 GiB boundary.**
  `checkWriteBoundaries` rejects offset 2^63, but a truncated valid offset
  could silently overwrite the start of a file. On a sparse test file,
  write distinct bytes across 4 GiB and again above it. Verify the returned
  counts, READ data, 64-bit GETATTR size and an unchanged sentinel at the
  corresponding low offset. Skip explicitly if sparse files are unavailable.

- [ ] **Detect a directory change while a page is being built.**
  Existing tests rename files between requests. Use `NfsTestDirectoryScan`
  to trigger a single host-side rename during enumeration and ensure the
  directory timestamp changes. Exercise both READDIR and READDIRPLUS.
  Verify that [ReadDirectoryEntries](src/NFS3Prog.cpp) returns
  `NFS3ERR_BAD_COOKIE` without a partial success body. Restart at cookie zero
  and check that the new name appears exactly once and the old name is absent.

- [ ] **Pin down the UNC long-path LOOKUP failure.**
  In the [localhost SMB experiment](tests/integration/README.md), Windows
  created a 278-character directory path but returned error 58 when asked
  for its final path, even without WinNFSd. A 299-character case passed.
  The [manual UNC run](https://github.com/catalinux/winnfsd/actions/runs/52105108529)
  passed with a different export depth. Keep the 1,024+ character test and
  add a focused reproducer that varies only the export depth. Record the
  Windows version, path lengths, final-path result and NFS LOOKUP status
  for each case before attributing the failure to the server.

## Medium priority

- [ ] **Retry a WRITE after losing its reply.**
  Extend the [TCP tests](tests/rpc_tcp_node_test.js) to discard a successful
  WRITE reply before the client consumes it. Reconnect and repeat the same
  write at the same offset with no intervening writer. Check the returned
  count and verifier, then confirm through READ and GETATTR that the file
  grew only once and adjacent bytes are intact.

- [ ] **Exercise overlapping writes to the same file.**
  `checkSharedWrites` exercises disjoint Windows and NFS writes. Use a
  barrier to pause one writer before its write, complete the other, then
  resume the first. Repeat in reverse order. Verify both byte counts, the
  last writer's bytes in the overlap and both non-overlapping regions.

- [ ] **Isolate concurrent native test runs.**
  Concurrent runs hit a temporary directory collision during mutation
  testing. The [native runner](tests/run_tests.cmd) also shares one build
  directory across invocations. Retry fixture creation on a name collision
  and isolate build outputs per invocation. Start two runs in the same checkout
  with the same temporary root and verify that both complete all five suites
  without sharing binaries or deleting each other's fixtures.

- [ ] **Make native storage tests work under a short Windows temp path.**
  The [hosted trial](https://github.com/catalinux/winnfsd/actions/runs/52103775005)
  failed in `nfs_storage_test` when CREATE returned `NFS3ERR_STALE` (70).
  A local run with an 8.3 alias for the temporary directory reproduced it.
  The [UNC workflow](.github/workflows/integration-dedicated.yml) uses
  `runner.temp` to avoid that alias. Run the same fixture via both names and
  check how the export root and handles are constructed. The READLINK fix
  in `813529f` covers a different operation.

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

- [ ] **Check metadata when a Windows writer extends the file.**
  Reuse the deterministic `OpenHostWriter` interleaving in
  `checkSharedWrites`. It checks bytes on disk but discards the WRITE weak
  cache consistency (WCC) attributes. Verify that WCC reports 8 bytes
  before the operation and 12 afterwards. Once both writes finish, GETATTR
  must report 12 and READ must return `DANEXTSTTAIL`.

- [ ] **Check WRITE replies over TCP and UDP.**
  The [Node suite](tests/rpc_tcp_node_test.js) writes the existing first
  byte over TCP. Its UDP probe calls the portmapper. For each transport,
  overwrite a middle range with different bytes in an isolated file.
  Check the acknowledged count, FILE_SYNC commitment, full size in WCC and
  matching COMMIT verifier. Read the file back and verify the changed
  range and untouched prefix and suffix.

## Covered since the WRITE mutation experiment

The two cases missed at `1200180` are covered by
[`checkWriteBoundaries`](tests/nfs_storage_test.cpp) as of `1dea81c`.
A zero-byte WRITE beyond EOF preserves the file, and a middle overwrite
reports the full file size in WCC. Both cases verify subsequent GETATTR
and READ results.
