#!/bin/sh
# qemu-nested-arm64.sh : run the aarch64 Linux smoke suite without an arm64
# host, by booting an aarch64 Debian guest under QEMU (TCG, with EL2 so the
# guest can be a KVM hypervisor) and running jotun's KVM backend inside it.
# This is the arm64 analog of qemu-nested.sh. It is the same code path CI would
# run on a real arm64 KVM host, twice emulated, so it is very slow.
#
# Preconditions this environment may not meet (the script checks and fails
# early with an actionable message):
#   - QEMU aarch64 system emulation (qemu-system-aarch64);
#   - docker, and an arm64 binfmt handler so `docker run --platform linux/arm64`
#     can run emulated arm64 containers. Register one with, e.g.:
#         docker run --privileged --rm tonistiigi/binfmt --install arm64
#   - network, to apt-get the arm64 build deps, debootstrap an arm64 rootfs,
#     and install an arm64 kernel (linux-image-arm64).
#
# Knobs mirror qemu-nested.sh: NESTED_ONLY="linuxhello ...", NESTED_FORCE_BUILD=1,
# NESTED_VCPUS, NESTED_ENV (default JOTUN_HZ=100), NESTED_RAM (outer VM MiB),
# NESTED_TIMEOUT. NESTED_GO=1 also builds and runs a Go hello (installs golang
# in the builder), covering linux-go on aarch64.
#
# Artifacts live in build/nested-arm64 (gitignored): the builder container
# (nested-builder-arm64), the packed initramfs, and the QEMU serial log.
set -eu
cd "$(dirname "$0")/.."
STAGE=build/nested-arm64
mkdir -p "$STAGE"
CONTAINER=nested-builder-arm64

# Preconditions.
command -v qemu-system-aarch64 >/dev/null 2>&1 || {
  echo "qemu-nested-arm64: qemu-system-aarch64 not found"; exit 1; }
command -v docker >/dev/null 2>&1 || {
  echo "qemu-nested-arm64: docker not found"; exit 1; }
if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ] && [ "$(uname -m)" != aarch64 ]; then
  echo "qemu-nested-arm64: no arm64 binfmt handler for emulated arm64 containers."
  echo "  register one, e.g.: docker run --privileged --rm tonistiigi/binfmt --install arm64"
  exit 1
fi

# The guest init: arm64 KVM is usually built into the kernel, so there is no
# kvm-amd-style module chain to load; just confirm /dev/kvm, run the payload,
# power off. Any stray kvm module is loaded if present.
cat > "$STAGE/init" <<'EOS'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || mdev -s
KV=$(ls /lib/modules | head -1)
for m in /lib/modules/$KV/kernel/virt/lib/irqbypass.ko /lib/modules/$KV/kernel/arch/arm64/kvm/kvm.ko; do
  [ -e "$m" ] && { echo "insmod $m"; /bin/busybox insmod "$m" 2>&1; }
done
dmesg | grep -i -E 'kvm|hyp|el2' | tail -5
ls -l /dev/kvm 2>&1
cd /opt/jotun && sh run.sh
echo NESTED-DONE
/bin/busybox poweroff -f
echo o > /proc/sysrq-trigger
while true; do sleep 3600; done
EOS

# The smoke program list, matching the Makefile's SMOKE_PROGS: every
# example/linux*.c minus linuxtmp (not a standalone program), linuxchurn (a long
# stress run) and linuxhighmem (needs a >4 GiB guest, run separately). linuxitimer
# is excluded only here: its getitimer remaining-time read is unreliable under TCG
# time dilation (SIGALRM delivery, repeat and disarm still pass); recheck on real
# arm64 hardware. Built on the host so the run.sh generated just below reads the
# right list; a stale programs.txt from a prior run must not leak in.
ls example/linux*.c | xargs -n1 basename | sed 's/\.c$//' \
  | grep -vE '^(linuxtmp|linuxchurn|linuxhighmem|linuxitimer)$' > "$STAGE/programs.txt"

# The payload runner: kprot self-test first, then each guest program under its
# own manifest, with the same pass criteria as linux-smoke. Arch-independent.
{
  echo '#!/bin/sh'
  echo 'printf "bundle bundle-depot\nref root\nsubtree /\ninit bin /linuxhello\ncmdline debug kprot=require kprot.test\n" > kptest.manifest'
  echo 'timeout 600 ./jotun -m kptest.manifest libos.elf 2>&1 | grep -E "kprot|hello|halting"'
  echo 'echo kptest-rc=$?'
  if [ -n "${NESTED_ONLY:-}" ]; then
    progs=$NESTED_ONLY
  elif [ -f "$STAGE/programs.txt" ]; then
    progs=$(tr '\n' ' ' < "$STAGE/programs.txt")
  else
    progs="linuxhello linuxel0 linuxfork"
  fi
  echo "for p in $progs; do"
  echo '  case $p in linuxitimer|linuxpreempt) lim=1800 ;; *) lim=360 ;; esac'
  cat <<'EOS'
  printf 'bundle bundle-depot\nref root\nsubtree /\ninit bin /%s\ncmdline debug\n' "$p" > smoke.manifest
  out=$(env JOTUN_VCPUS=__NVCPUS__ __ENV__ timeout $lim ./jotun -m smoke.manifest libos.elf 2>&1); rc=$?
  ok=1
  [ $rc -eq 0 ] || ok=0
  echo "$out" | tr -d '\n' | sed 's/\[vcpu [0-9]* powered off\]//g' | grep -q 'libos halting' || ok=0
  echo "$out" | grep -Eq 'not found in bundle|open failed|unhandled|EL1 fault|panic' && ok=0
  echo "$out" | grep -Eq 'FAIL|SURVIVED' && ok=0
  case $p in linuxstackov|linuxkmem)
    echo "$out" | grep -q 'pid 1 killed by signal 11' || ok=0 ;;
  *)
    echo "$out" | grep -q 'pid 1 killed by signal' && ok=0
    echo "$out" | grep -q '\[bin\] pid 1 exited, status=0' || ok=0 ;;
  esac
  if [ $ok -eq 1 ]; then pass=$((pass+1)); echo "ok $p"; else fail=$((fail+1)); echo "FAIL $p rc=$rc"; echo "$out" | grep FAIL; echo "$out" | tail -20; fi
done
echo "SMOKE passed=$pass failed=$fail"
EOS
  if [ "${NESTED_GO:-0}" = 1 ]; then
    cat <<'EOS'
printf 'bundle bundle-depot\nref root\nsubtree /\ninit bin /gohello\ncmdline debug\n' > go.manifest
goout=$(timeout 600 ./jotun -m go.manifest libos.elf 2>&1)
if echo "$goout" | grep -q 'go: ok' && echo "$goout" | grep -q '\[bin\] pid 1 exited, status=0'; then
  echo "GO ok"
else
  echo "GO FAIL"; echo "$goout" | tail -20
fi
EOS
  fi
} > "$STAGE/run.sh"
# pass/fail counters must exist before the loop; prepend after the shebang.
{ head -1 "$STAGE/run.sh"; echo 'pass=0; fail=0'; tail -n +2 "$STAGE/run.sh"; } | sed "s/__NVCPUS__/${NESTED_VCPUS:-1}/g; s/__ENV__/${NESTED_ENV:-JOTUN_HZ=100}/g" > "$STAGE/run2.sh"
mv "$STAGE/run2.sh" "$STAGE/run.sh"

GO_APT=""
[ "${NESTED_GO:-0}" = 1 ] && GO_APT="golang"
if ! docker container inspect $CONTAINER >/dev/null 2>&1; then
  docker run -d --platform linux/arm64 --name $CONTAINER \
    -v "$PWD:/src:ro" -v "$PWD/$STAGE:/out" debian:stable-slim sleep infinity >/dev/null
  docker exec $CONTAINER sh -c "apt-get update -qq && apt-get install -y -qq --no-install-recommends build-essential clang lld libcurl4-openssl-dev libzstd-dev libusb-1.0-0-dev musl-tools zstd cpio kmod debootstrap linux-image-arm64 busybox-static xz-utils $GO_APT >/dev/null 2>&1"
fi

if [ ! -f "$STAGE/initramfs.cpio.gz" ] || [ "${NESTED_FORCE_BUILD:-0}" = 1 ]; then
  echo "== building aarch64 payload and rootfs (this takes a while, emulated)"
  docker exec $CONTAINER sh -c '
    set -e
    KV=$(ls /lib/modules | head -1); cp /boot/vmlinuz-$KV /out/Image
    rm -rf /work && mkdir -p /work && cp -a /src/. /work/
    cd /work && rm -rf .git build bundle-depot bundle-staging jotun libos.elf hello.elf joci castool jbundle
    # The compiler can crash at random when arm64 is itself emulated, so retry.
    for i in 1 2 3 4 5; do make -k -j2 all linux-progs >/dev/null 2>&1 && break; done
    make all linux-progs
    make -s bundle BUNDLE_ARCHS=aarch64 EXTRA_BUNDLE_FILES="$(echo build/linux*)" >/dev/null 2>&1 || make bundle BUNDLE_ARCHS=aarch64 EXTRA_BUNDLE_FILES="$(echo build/linux*)"
    # Go links arm64 binaries at a 0x10000 text base, below the guest user-window
    # floor (VM_USER_LO 0x400000), so the ELF loader rejects them. -T lifts the
    # image above the floor; -R=0x1000 keeps 4 KiB segment rounding so the first
    # LOAD keeps a zero file offset (the default 64 KiB rounding puts the headers
    # at a negative file offset the loader cannot read). -buildmode=pie is no good
    # here: it emits a dynamic PIE needing ld-linux, which is not in the bundle.
    # The 4 KiB rounding matches the granule of this nested guest. (x86 links
    # high enough on its own.)
    if [ -n "'"$GO_APT"'" ]; then CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -ldflags="-T=0x410000 -R=0x1000" -o build/gohello example/gohello.go && make -s bundle BUNDLE_ARCHS=aarch64 EXTRA_BUNDLE_FILES="$(echo build/linux*) build/gohello" >/dev/null 2>&1; fi
    rm -rf /rootfs
    debootstrap --variant=minbase trixie /rootfs http://deb.debian.org/debian >/dev/null 2>&1
    mkdir -p /rootfs/lib/modules
    cp -a /lib/modules/$KV /rootfs/lib/modules/
    find /rootfs/lib/modules/$KV -name "*.ko.xz" | while read f; do xz -dkf "$f" && rm -f "$f"; done
    mkdir -p /rootfs/opt/jotun
    cp jotun libos.elf /rootfs/opt/jotun/
    cp -a bundle-depot /rootfs/opt/jotun/
    for so in $(ldd jotun | awk "{print \$3}" | grep "^/"); do mkdir -p /rootfs$(dirname $so); cp -L $so /rootfs$so; done
    chroot /rootfs ldconfig || true
    cp /bin/busybox /rootfs/bin/busybox
  '
fi

docker exec $CONTAINER sh -c 'cp /out/init /rootfs/init && chmod +x /rootfs/init && cp /out/run.sh /rootfs/opt/jotun/run.sh && chmod +x /rootfs/opt/jotun/run.sh && cd /rootfs && find . -print0 | cpio --null -o -H newc -R root:root 2>/dev/null | gzip -6 > /out/initramfs.cpio.gz'

# -M virt,virtualization=on gives the guest EL2, so Linux-KVM can run as a
# hypervisor (nested KVM under TCG). -cpu max enables EL2 and all features. One
# TCG thread keeps the weaker arm64 memory ordering consistent.
echo "== booting nested guest (QEMU TCG aarch64 + EL2); log at $STAGE/qemu.log"
timeout ${NESTED_TIMEOUT:-5400} qemu-system-aarch64 \
  -M virt,virtualization=on,gic-version=3 -cpu max -m ${NESTED_RAM:-6144} -smp 2 \
  -accel tcg,thread=single \
  -kernel "$STAGE/Image" -initrd "$STAGE/initramfs.cpio.gz" \
  -append 'console=ttyAMA0 panic=-1 loglevel=4' \
  -display none -serial stdio -monitor none -nic none \
  > "$STAGE/qemu.log" 2>&1 || true

grep -E '^SMOKE|^GO |NESTED-DONE' "$STAGE/qemu.log" || true
if grep -q '^SMOKE passed=[0-9]* failed=0' "$STAGE/qemu.log" &&
   grep -q 'kprot.test: identity-nowrite=ok physmap-nowrite=ok data-noexec=ok user-noaccess=ok' "$STAGE/qemu.log"; then
  echo "linux-nested-arm64: ok"
else
  echo "linux-nested-arm64: FAILURES (see $STAGE/qemu.log)"
  exit 1
fi
