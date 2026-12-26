# NFSv3 GETATTR latency on VirtualBox

On 26 December 2026, an isolated Vagrant guest recorded **394 operations
taking at least 100 ms with e1000 and zero with virtio-net**, out of 211,200
timed operations per adapter. The stalls followed e1000 when we swapped the
adapter models between slots. Test virtio-net on the NFS interface if a
similar setup shows intermittent 200 ms delays.

## Results

Each row covers 52,800 operations per adapter. A stall is a single open/close
or forced attribute query lasting at least 100 ms. The last column compares
elapsed time for the entire block, including any scheduled pauses.

| Series | e1000 stalls | virtio-net stalls | e1000 max (ms) | virtio-net max (ms) | Faster blocks for virtio-net |
| --- | ---: | ---: | ---: | ---: | ---: |
| steady | 98 | 0 | 209.090 | 9.106 | 11/12 |
| spaced | 230 | 0 | 210.446 | 7.326 | 12/12 |
| reverse-steady | 26 | 0 | 210.870 | 8.882 | 12/12 |
| reverse-forced | 40 | 0 | 209.467 | 6.492 | 12/12 |

The [per-block measurements](virtualbox-getattr.csv) contain all 48 pairs
in execution order. The median of `100 * (virtio elapsed / e1000 elapsed - 1)`
was −52.56% across those pairs. The effect varied by workload. In the
reverse-steady series, median open latency was nearly identical (0.547 ms
for e1000 and 0.552 ms for virtio-net), yet virtio-net completed all 12
blocks faster. The slowest calls made a material difference.

The forced series isolated attribute queries. Both mounts recorded 52,803
GETATTR calls for 52,800 timed queries each. Dividing cumulative kernel RPC
round-trip time by call count gives 0.935 ms for e1000 and 0.461 ms for
virtio-net. GETATTR was the only NFS procedure recorded during the measured
blocks. The guest reported no extra RPC transmissions or interface drops.

## Repeating the comparison

1. Use a disposable VM with two vCPUs and 2 GiB RAM. This run used Vagrant
   2.4.6, VirtualBox 7.1.8, `bento/ubuntu-22.04` version `202309.08.0`,
   Linux 5.15.0-83-generic and WinNFSd `6fe36a2` Release x64 on Windows.
2. Keep slot 1 on NAT for SSH. Connect two host-only adapters to the same
   Windows host. Start with `82540EM` in slot 2 and `virtio` in slot 3.
   Use MTU 1500 and a distinct IP and MAC per slot. Put each interface in
   its own Linux network namespace to keep the routes independent.
3. Mount the same export twice, using the corresponding network namespace
   for each mount. Use direct TCP to port 2049 and mountd on 1058, with
   `ro,nosuid,nodev,noexec,vers=3,proto=tcp,mountproto=tcp,hard,nolock,nosharecache,rsize=32768,wsize=32768`.
   Confirm the drivers, source addresses and established TCP connections.
   SSH only starts the guest process. Forwarding NFS through SSH changes
   the measured transport.
4. Sort a stable list of 55 regular PHP files across three directories.
   Verify that relative paths, sizes and modification times match on both
   mounts before and after each series. Run 12 pairs per series, one
   adapter at a time. Alternate which adapter starts each pair. Warm each
   block with two untimed passes, then time 80 passes of 55 operations.
5. For **steady**, use `open(O_RDONLY | O_NOFOLLOW)` followed by `close`
   without reading file contents. For **spaced**, also call `stat` without
   following symlinks before each open, sleep 1 ms before files 1, 12, 23,
   34 and 45, and sleep 5 ms after each pass. Time only open/close for
   each individual sample. Include the extra work in block elapsed time.
6. Unmount, swap the adapter models between slots and reboot. Keep the
   addresses tied to the slots. Verify routes and drivers again. Repeat
   steady as **reverse-steady**, then run **reverse-forced** using
   `statx(AT_FDCWD, path, AT_STATX_FORCE_SYNC | AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, ...)`
   instead of open/close.
7. Measure with a monotonic guest clock. Check deltas in
   `/proc/self/mountstats` and interface counters around each block.
   Verify that the idle mount generated no RPCs and the active mount
   generated at least one GETATTR per operation on average. Unmount both
   test mounts before removing the VM.

CSV pair and order numbers start at one within each series and pair,
respectively. Elapsed and process CPU times are in seconds. Individual
operation statistics are in microseconds, with p99 at the nearest rank
rounded up. The RPC round-trip column is a cumulative kernel counter delta
in milliseconds. A few extra GETATTR calls can occur during path validation.

These measurements cover one shared Windows host and a read-only workload.
They do not identify which layer in the network stack caused the stalls or
predict the speedup of an application test suite. No existing VM or server
configuration was changed.
