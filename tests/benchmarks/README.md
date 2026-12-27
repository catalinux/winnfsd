# WinNFSd in-process benchmarks

From the repository root in an x64 Visual Studio Developer Command Prompt, run

```bat
tests\benchmarks\build.cmd
cd build\benchmarks
perf-meta.exe
perf-tree.exe 1100
```

Both programs reuse the NFSv3 storage test helpers. They create temporary
files in the current directory and remove them on success. No server, mount
or pre-existing test data is required.

* `perf-meta` reports mean microseconds per request for GETATTR (1), LOOKUP
  (3), ACCESS (4) and READ (6), each over 2,048 requests to 256 files.
* `perf-tree` takes a positive file count and reports four READDIR passes
  in milliseconds. Each pass checks the returned names. Pass 0 follows
  setup and does not guarantee a cold cache.

Compare runs on the same filesystem with the same compiler flags and file
count. Save stdout separately for each executable and workload. These
measurements exclude network transport and client caching.
