# WinNFSd in-process benchmarks

From the repository root in an x64 Visual Studio Developer Command Prompt, run

```bat
tests\benchmarks\build.cmd
cd build\benchmarks
perf-meta.exe
perf-meta.exe --access
perf-tree.exe 1100
perf-tree.exe 1100 --plus
perf-tree.exe 256 --plus-small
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
* Use `--plus` for READDIRPLUS with 4,096-byte replies or `--plus-small`
  for 256-byte replies. Both use a 4,096-byte dircount. Compare like-sized
  fixtures and budgets. Check pages and handles before comparing elapsed
  times. Resolutions count calls to ResolveOpenPath, not all Windows opens.

For A/B comparisons, export each revision's `src` into a separate clean
directory and use one revision of `tests` for both builds. The timer
includes reply parsing in `readPage` from `tests/nfs_storage_test.cpp`.
Check that this file, `perf-tree.cpp` and `build.cmd` match across both
directories before compiling. Record both server revisions and the test
revision. Keep the first traversal separate from the three repeats.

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

## Diagnostic profiles

Run in an x64 Visual Studio developer prompt from the repository root.

~~~bat
tests\benchmarks\build.cmd profile
cd build\benchmarks
perf-profile.exe metadata
perf-profile.exe directories
perf-profile.exe writes
~~~

By default the fixture uses the current directory. For SMB, set
`WINNFSD_TEST_UNC_ROOT` to a standard UNC path for a disposable writable
test area. The program creates its own subdirectory. A failed check
leaves the fixture for inspection. Run the same command with the same
permissions on both revisions. Record the negotiated SMB dialect and
network round trip time separately.

The metadata profile reports direct request latency including the test
stream and reply checks. Stage means cover only the named portions of
LOOKUP. Lock wait, hold and conflict reopen are subdivisions of the child
stage. Each condition uses 128 requests. With one client GETATTR runs
before LOOKUP. With two, a second thread repeatedly reads an independent
file until the LOOKUP batch ends. The replacement workload forces an
identity conflict on every request. It does not estimate how frequently
production clients replace files.

ACCESS counts the initial combined identity opens and additional attempts
separately. The plan and initial Windows error describe the last observed
plan and most recent failed combined open in the batch. Compare identical
grants. A sharing violation (32) and an access denial (5) exercise different
paths. All timers and counters in server code require WINNFSD_PROFILE.

The directories profile creates nine directories with 2,050 files each.
It interleaves one, eight or nine independent cursors at cookie 2,048
against a fresh server cache. The test clock forces the prefix budget to
expire after 1,024 entries. The elapsed time uses a real steady clock
and includes immediate retries, without client backoff or fixture setup.
Each successful page must match a reference tail in order and reach EOF.
`opens` counts calls to OpenIdentity on the calling thread. Page sizes
sum the encoded success arms in bytes, excluding the status word.
Use the Linux integration suite for concurrent mounted readers.

The writes profile issues 128 sequential FILE_SYNC requests per writer
on independent files, with one and two writers at 4 and 32 KiB. Per-call
latency includes request encoding and reply reception. The write and flush
means cover the two calls inside WriteAndFlush. Throughput uses the wall
time from releasing the writers to joining both threads. Each request
must acknowledge the full payload after a flush and match the COMMIT
verifier. The profile checks file lengths and every byte outside the timed
interval. A failed check exits nonzero and invalidates the run. This does
not test recovery after loss of power.

## Separate SMB host comparison

Use an x64 Visual Studio Developer PowerShell in the repository root.
Set `WINNFSD_TEST_UNC_ROOT` to an authorized disposable test area on a
different SMB host. A loopback share only checks the procedure. Record
host and filesystem, dialect, RTT, compiler version, CPU, background
load and effective rights. First verify the fixture with
`py -B tests/run_integration.py --suites unc --unc-root $env:WINNFSD_TEST_UNC_ROOT`.
Keep those RPC results separate from direct timings.

For the RM07 comparison, build the same candidate and harness twice.
In the temporary A copy only, route identity conflicts through the
existing locked reopen branch. This controls for unrelated changes
between revisions. B uses the candidate unchanged. Neither executable
is a release binary.

~~~powershell
$ErrorActionPreference = 'Stop'
$lab = New-Item -ItemType Directory ("build\ab-" + [guid]::NewGuid().ToString('N').Substring(0,8))
git archive --format=zip --output="$lab\candidate.zip" b508613 src tests
if ($LASTEXITCODE) { throw 'git archive failed' }
foreach ($variant in 'A','B') {
    Expand-Archive "$lab\candidate.zip" "$lab\$variant"
    Push-Location "$lab\$variant"
    try {
        if ($variant -eq 'A') {
            $file = (Resolve-Path src\FileTable.cpp).Path
            $code = [IO.File]::ReadAllText($file)
            $branch = 'if (opened && added) {'
            if ([regex]::Matches($code, [regex]::Escape($branch)).Count -ne 1) { throw 'Check baseline' }
            [IO.File]::WriteAllText($file, $code.Replace($branch, 'if (false) {'))
        }
        tests\benchmarks\build.cmd profile
        if ($LASTEXITCODE) { throw "Build $variant failed" }
    } finally { Pop-Location }
}

if (!$env:WINNFSD_TEST_UNC_ROOT) { throw 'Specify a disposable UNC root' }
foreach ($pair in 1..5) {
    $order = if ($pair % 2) { 'A','B' } else { 'B','A' }
    foreach ($variant in $order) {
        $exe = "$lab\$variant\build\benchmarks\perf-profile.exe"
        & $exe metadata *> "$lab\$variant-$pair.log"
        if ($LASTEXITCODE) { throw "Inspect $variant-$pair.log" }
    }
}
~~~

Compare only pairs with the same ACCESS masks, fallback paths and
conflict counts. Keep failed logs, repeat incomplete pairs in a new lab
and report median, range and paired deltas for hold time and both p95
latencies. Run the B executable with `directories` and `writes` separately
on that share. Save their output, verify the exit codes and record
failure counts. Use the [measurement plan](../../ROADMAP.md#measurement-plan)
for untraced controls and mounted-client evidence. The default Vagrant
suite exports a local directory and cannot establish remote SMB timings.
