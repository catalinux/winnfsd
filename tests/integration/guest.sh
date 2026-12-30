#!/usr/bin/env bash
# Runs inside a disposable Ubuntu guest only.
set -euo pipefail
mount_port=$1
nfs_port=$2
marker=$3

sudo -n apt-get -o Acquire::Retries=2 update
sudo -n env NEEDRESTART_MODE=a DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    nfs-common libtirpc-dev build-essential git composer php-curl php-zip unzip

cd "$(mktemp -d)"
git clone --quiet --branch connectathon-winnfsd https://github.com/marcharding/connectathon-winnfsd.git cthon
git -C cthon checkout --quiet --detach dc5257903fcb02ad0c873a0daf9be7cc9a530456
make -C cthon -j2 CFLAGS="-DLINUX -DHAVE_SOCKLEN_T -DGLIBC=22 -DMMAP -DSTDARG -I/usr/include/tirpc -fcommon" LIBS="-ltirpc -lm"

mnt=$PWD/mnt
mkdir "$mnt"
opts="vers=3,proto=tcp,mountproto=tcp,mountvers=3,hard,nolock,nosharecache,nosuid,nodev"
opts+=",rsize=32768,wsize=32768,retry=0,mountport=$mount_port,port=$nfs_port"
sudo -n mount -t nfs -o "$opts" 127.0.0.1:/lab "$mnt"
trap 'sudo -n umount "$mnt"' EXIT
findmnt -rn -M "$mnt" -o SOURCE,FSTYPE,OPTIONS
test "$(findmnt -rn -M "$mnt" -o SOURCE,FSTYPE)" = "127.0.0.1:/lab nfs"
test "$(cat "$mnt/marker")" = "$marker"

uname -sr
timeout 900 python3 -u - "$mnt" "$opts" "$marker" <<'PY'
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import errno
import os
from pathlib import Path
import subprocess
import sys
import time

root, opts, marker = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
src, dst = root / 'src', root / 'dst'
src.mkdir()
dst.mkdir()
child = src / 'child'
child.write_bytes(b'preserved')
(dst / 'keep').write_bytes(b'original')
try:
    src.rename(dst)
except OSError as exc:
    assert exc.errno in (errno.EEXIST, errno.ENOTEMPTY), exc
else:
    raise AssertionError('replaced a nonempty directory')
assert (dst / 'keep').read_bytes() == b'original'
(dst / 'keep').unlink()
with child.open('rb') as current:
    parent, inode = src.stat().st_ino, os.fstat(current.fileno()).st_ino
    src.rename(dst)
    assert not src.exists() and dst.stat().st_ino == parent
    assert (dst / 'child').stat().st_ino == inode
    assert (dst / 'child').read_bytes() == current.read() == b'preserved'
print('PASS Linux RENAME')

alias, link = dst / 'alias', dst / 'link'
os.link(dst / 'child', alias)
assert alias.stat().st_ino == inode and alias.stat().st_nlink == 2
(dst / 'child').unlink()
link.symlink_to('alias')
assert link.read_bytes() == b'preserved' and link.lstat().st_ino != inode
alias.unlink()
assert os.readlink(link) == 'alias' and not link.exists()
(dst / ('x' * 255)).write_bytes(b'limit')
assert (dst / ('x' * 255)).read_bytes() == b'limit'
try:
    (dst / ('x' * 256)).touch()
except OSError as exc:
    assert exc.errno == errno.ENAMETOOLONG, exc
else:
    raise AssertionError('accepted an overlong name')
print('PASS Linux links and names')

def submount(index):
    source = f'127.0.0.1:/lab/sub-{index}'
    path = Path.cwd() / f'sub-{index}'
    path.mkdir()
    subprocess.run(['sudo', '-n', 'mount', '-t', 'nfs', '-o', opts, source, path], check=True)
    try:
        assert (path / 'marker').read_text() == f'{marker}-{index}'
    finally:
        subprocess.run(['sudo', '-n', 'umount', path], check=True)

with ThreadPoolExecutor(4) as pool:
    list(pool.map(submount, range(4)))
assert (root / 'marker').read_text() == marker
print('PASS Linux concurrent MOUNT')

# Separate superblocks keep the readers out of each other's page cache.
def first_page(path):
    with os.scandir(path) as entries:
        next(entries)

def consume(entries, expected, mode, limit=None):
    for count, item in enumerate(entries, 1):
        expected.remove(item.name)  # Reject duplicates and unexpected names.
        if mode == 'READDIRPLUS':
            assert item.stat().st_size == 0
        if count == limit:
            return
    assert limit is None and not expected, len(expected)

readers = 9
names = {f'{i:05d}' for i in range(33000)}
for mode in ('READDIR', 'READDIRPLUS'):
    # Linux 5.15 rejects rdirplus=force. Its default client chooses PLUS
    # when the caller uses entry attributes. The host checks both RPCs.
    options = f'{opts},ro' + (',nordirplus' if mode == 'READDIR' else '')
    with ExitStack() as mounts, ThreadPoolExecutor(readers) as pool:
        paths = []
        for i in range(readers + 2):
            point = Path.cwd() / f'reader-{i}'
            point.mkdir(exist_ok=True)
            subprocess.run(['sudo', '-n', 'mount', '-t', 'nfs', '-o', options,
                            '127.0.0.1:/lab', point], check=True)
            mounts.callback(subprocess.run, ['sudo', '-n', 'umount', point], check=True)
            assert (point / 'marker').read_text() == marker
            paths.append(point / 'large')
        # Pause in distinct late windows so the server cannot coalesce the
        # nine misses. A fresh listing evicts all their warm windows.
        paused = []
        for i in range(readers):
            entries = mounts.enter_context(os.scandir(paths[i]))
            expected = names.copy()
            consume(entries, expected, mode, 18500 + 1536 * i)
            paused.append((entries, expected))
        first_page(paths[-2])
        tails = [pool.submit(consume, entries, expected, mode) for entries, expected in paused]
        time.sleep(2)  # Restart again during the kernel's JUKEBOX retry delay.
        first_page(paths[-1])
        for tail in tails:
            tail.result()
        print('PASS Linux listing', mode)
PY

export WINNFSD=yes HARDLINKS=no CIFS=yes GB2=yes
export MNTOPTIONS=rw,vers=3,proto=tcp,mountproto=tcp,hard,nolock
cd cthon
failed=0
for group in b g s l; do
    if timeout 360 sh ./runtests "-$group" -t "$mnt/cthon-$group"; then
        echo "PASS Connectathon $group"
    else
        echo "FAIL Connectathon $group"
        failed=1
    fi
done

timeout 120 git clone --quiet -b 1.19.0 https://github.com/Seldaek/monolog.git "$mnt/monolog"
test "$(git -C "$mnt/monolog" describe --tags --exact-match)" = 1.19.0
echo "PASS Git"

mkdir "$mnt/composer-test"
timeout 180 composer --working-dir="$mnt/composer-test" require --no-plugins --no-scripts --no-interaction monolog/monolog
test -s "$mnt/composer-test/vendor/autoload.php"
echo "PASS Composer"
sudo -n umount "$mnt"
trap - EXIT
exit "$failed"
