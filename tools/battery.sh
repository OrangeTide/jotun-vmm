#!/bin/sh
# battery.sh : the guest verification battery (make linux-battery).
#
#   1. build every example/linux*.c, with LINUX_CC if it is installed, else with
#      the compiler inside BATTERY_ROOTFS (a distro tree), in the guest itself
#   2. run the suite as root, then as uid 1000
#   3. run the permission table on a real Linux kernel too, if docker is here,
#      which checks the table's expectations rather than the guest
#   4. time a compile on a host mount as root and as uid 1000; only the latter
#      pays for path-search checks
#
# Exits nonzero if any step that ran failed.
set -u
cd "$(dirname "$0")/.."
ROOTFS=${BATTERY_ROOTFS:-$HOME/debroot}
case "$(uname -m)" in
    x86_64) default_cc=musl-gcc ;;
    *)      default_cc=aarch64-linux-musl-gcc ;;
esac
LINUX_CC=${LINUX_CC:-$default_cc}
IMAGE=${BATTERY_IMAGE:-debian:stable-slim}
W=build/battery
mkdir -p "$W" build
W=$PWD/$W
fail=0

guest() {                       # guest <user or ""> <script>: run it under $ROOTFS
    printf 'rootfs host:%s\nmount t host:%s rw\n' "$ROOTFS" "$W" > "$W/m"
    [ -z "$1" ] || printf 'user %s\n' "$1" >> "$W/m"
    printf 'init bin /bin/sh /t/%s\n' "$2" >> "$W/m"
    JOTUN_HZ=100 ./jotun -m "$W/m" libos.elf 2>&1
}

echo "== build"
if command -v "$LINUX_CC" >/dev/null 2>&1; then
    make linux-progs LINUX_CC="$LINUX_CC" || exit 1
elif [ -x "$ROOTFS/usr/bin/gcc" ]; then
    todo=
    for s in example/linux*.c; do
        p=$(basename "$s" .c)
        [ "build/$p" -nt "$s" ] || { cp "$s" "$W/"; todo="$todo $p"; }
    done
    cat > "$W/build.sh" <<EOS
export PATH=/usr/bin:/bin
cd /t
for p in $todo; do gcc -w -static -no-pie -O2 -pthread -o \$p \$p.c || echo "BUILD FAIL \$p"; done
EOS
    guest "" build.sh | grep -a -A5 'BUILD FAIL\|error:'
    for p in $todo; do
        [ -f "$W/$p" ] || { echo "no binary for $p"; exit 1; }
        mv "$W/$p" build/ && touch "build/$p"
    done
else
    echo "need $LINUX_CC, or a rootfs with gcc in BATTERY_ROOTFS"; exit 1
fi

echo "== kprot self-test"
make -s linux-kprot || fail=1

echo "== RAM above 4 GiB"
make -s linux-highmem || fail=1

for u in "" 1000:1000; do
    echo "== suite as ${u:-root}"
    make -s linux-smoke SMOKE_USER="$u" || fail=1
done

echo "== the same tests on Linux"
if docker info >/dev/null 2>&1; then
    for p in linuxsecmatrix linuxuptr linuxmprotect linuxsysvshm; do
        docker run --rm -i "$IMAGE" sh -c 'cat > /m && chmod 755 /m && uname -sr && /m' \
            < build/$p || fail=1
    done
else
    echo "skipped: no docker"
fi

echo "== compile time on a host mount"
if [ -x "$ROOTFS/usr/bin/gcc" ]; then
    mkdir -p "$W/a/b/c/d/e"
    cp example/linuxsecmatrix.c "$W/a/b/c/d/e/x.c"
    cat > "$W/time.sh" <<'EOS'
export PATH=/usr/bin:/bin
cd /t/a/b/c/d/e
s=$(date +%s%N)
for i in 1 2 3 4 5 6 7 8 9 10; do gcc -w -O2 -c -o x.o x.c || echo COMPILE FAIL; done
e=$(date +%s%N)
echo "uid $(id -u): $(( (e - s) / 10000000 )) ms per compile"
EOS
    for u in "" 1000:1000; do
        out=$(guest "$u" time.sh)
        echo "$out" | grep -a 'per compile' || { echo "$out"; fail=1; }
        case $out in *FAIL*) fail=1 ;; esac
    done
else
    echo "skipped: no gcc in $ROOTFS"
fi

[ $fail -eq 0 ] && echo "battery: ok" || echo "battery: FAILURES above"
exit $fail
