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
