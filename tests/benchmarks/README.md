# WinNFSd in-process benchmarks

From the repository root in an x64 Visual Studio Developer Command Prompt, run

```bat
tests\benchmarks\build.cmd
cd build\benchmarks
perf-meta.exe
perf-meta.exe --access
perf-tree.exe 1100
```

Both programs reuse the NFSv3 storage test helpers. They create temporary
files in the current directory and remove them on success. No server, mount
or pre-existing test data is required.

* `perf-meta` reports mean microseconds per request for GETATTR (1), LOOKUP
  (3), ACCESS (4) and READ (6), each over 2,048 requests to 256 files.
* `perf-meta --access` reports five separate 2,048-request means with the
  requested and returned masks in hex. It rotates through 256 files or
  reuses their parent for the directory case. The last case holds readers
  with `FILE_SHARE_READ` open across the timed batch. Setup, opening those
  readers and cleanup are outside the timer.
* `perf-tree` takes a positive file count and reports four READDIR passes
  in milliseconds. Each pass checks the returned names. Pass 0 follows
  setup and does not guarantee a cold cache.

Compare runs on the same filesystem with the same compiler flags and file
count. Save stdout separately for each executable and workload. These
measurements exclude network transport and client caching.

For an ACCESS comparison, build both revisions with the same
`perf-meta.cpp` and alternate their order. Use a directory with full
access on local NTFS. Check grants before comparing times. With full
rights, expect `none=00`, `read=01`, `file=3d`, `directory=1f` and
`shared=21` on the current server. The old implementation echoes `3d`
even for `shared`. Other permissions can exercise a different fallback.
Keep this output separate from the four-line default benchmark logs.
