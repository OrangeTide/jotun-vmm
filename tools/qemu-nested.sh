#!/bin/sh
# qemu-nested.sh : run the x86-64 Linux smoke suite without a Linux x86-64
# host, by booting an x86-64 Debian guest under QEMU (TCG, nested SVM) and
# running jotun's KVM backend inside it. This is the same code path CI runs
# on a real KVM host, twice emulated, so it is slow: the full suite takes
# roughly 15-25 minutes. NESTED_ONLY="linuxhello ..." limits the guest
# programs; NESTED_FORCE_BUILD=1 rebuilds the payload from current sources.
# NESTED_VCPUS sets the guest's vcpu count, NESTED_ENV adds environment for
# jotun (default JOTUN_HZ=100, which the timer tests need), and NESTED_RAM sizes the outer VM in MiB.
#
# Artifacts live in build/nested (gitignored): a persistent Docker builder
# container (nested-builder, amd64 under Rosetta on macOS), the packed
# initramfs, and the QEMU serial log. The guest init mounts no host shares;
# everything it needs is inside the initramfs.
set -eu
cd "$(dirname "$0")/.."
STAGE=build/nested
mkdir -p "$STAGE"
CONTAINER=nested-builder

# The guest init: load KVM (ccp, irqbypass, kvm, kvm-amd in that order),
# report the nested state, run the payload, power off.
cat > "$STAGE/init" <<'EOS'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || mdev -s
KV=$(ls /lib/modules | head -1)
for m in /lib/modules/$KV/kernel/drivers/crypto/ccp/ccp.ko /lib/modules/$KV/kernel/virt/lib/irqbypass.ko /lib/modules/$KV/kernel/arch/x86/kvm/kvm.ko /lib/modules/$KV/kernel/arch/x86/kvm/kvm-amd.ko; do
  [ -e "$m" ] && { echo "insmod $m"; /bin/busybox insmod "$m" 2>&1; }
done
dmesg | grep -i -E 'kvm|svm' | tail -5
ls -l /dev/kvm; echo "nested=$(cat /sys/module/kvm_amd/parameters/nested 2>/dev/null)"
grep -m1 flags /proc/cpuinfo | tr ' ' '\n' | grep -x svm
cd /opt/jotun && sh run.sh
echo NESTED-DONE
/bin/busybox poweroff -f
echo o > /proc/sysrq-trigger
while true; do sleep 3600; done
EOS

# The payload runner: kprot self-test first, then each guest program under
# its own manifest, with the same pass criteria as linux-smoke. The two
# timing tests get longer timeouts: emulated time dilates wall-clock here.
{
  echo '#!/bin/sh'
  echo 'printf "bundle bundle-depot\nref root\nsubtree /\ninit bin /linuxhello\ncmdline debug kprot=require kprot.test\n" > kptest.manifest'
  echo 'timeout 300 ./jotun -m kptest.manifest libos.elf 2>&1 | grep -E "kprot|hello|halting"'
  echo 'echo kptest-rc=$?'
  if [ -n "${NESTED_ONLY:-}" ]; then
    progs=$NESTED_ONLY
  elif [ -f "$STAGE/programs.txt" ]; then
    progs=$(tr '\n' ' ' < "$STAGE/programs.txt")
  else
    progs="linuxhello linuxel0 linuxfork"
  fi
  echo "for p in $progs; do"
  echo '  case $p in linuxitimer|linuxpreempt) lim=900 ;; *) lim=180 ;; esac'
  cat <<'EOS'
  printf 'bundle bundle-depot\nref root\nsubtree /\ninit bin /%s\ncmdline debug\n' "$p" > smoke.manifest
  out=$(env JOTUN_VCPUS=__NVCPUS__ __ENV__ timeout $lim ./jotun -m smoke.manifest libos.elf 2>&1); rc=$?
  ok=1
  [ $rc -eq 0 ] || ok=0
  # With several vcpus the host's power-off notices can land inside this line.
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
} > "$STAGE/run.sh"
# pass/fail counters must exist before the loop; prepend after the shebang.
{ head -1 "$STAGE/run.sh"; echo 'pass=0; fail=0'; tail -n +2 "$STAGE/run.sh"; } | sed "s/__NVCPUS__/${NESTED_VCPUS:-1}/g; s/__ENV__/${NESTED_ENV:-JOTUN_HZ=100}/g" > "$STAGE/run2.sh"
mv "$STAGE/run2.sh" "$STAGE/run.sh"

if ! docker container inspect $CONTAINER >/dev/null 2>&1; then
  docker run -d --platform linux/amd64 --name $CONTAINER \
    -v "$PWD:/src:ro" -v "$PWD/$STAGE:/out" debian:stable-slim sleep infinity >/dev/null
  docker exec $CONTAINER sh -c 'apt-get update -qq && apt-get install -y -qq --no-install-recommends build-essential clang lld libcurl4-openssl-dev libzstd-dev libusb-1.0-0-dev musl-tools zstd cpio kmod debootstrap linux-image-amd64 busybox-static xz-utils >/dev/null 2>&1'
fi

if [ ! -f "$STAGE/initramfs.cpio.gz" ] || [ "${NESTED_FORCE_BUILD:-0}" = 1 ]; then
  echo "== building x86-64 payload and rootfs (this takes a few minutes)"
  docker exec $CONTAINER sh -c '
    set -e
    KV=$(ls /lib/modules | head -1); cp /boot/vmlinuz-$KV /out/bzImage
    rm -rf /work && mkdir -p /work && cp -a /src/. /work/
    cd /work && rm -rf .git build bundle-depot bundle-staging jotun libos.elf hello.elf joci castool jbundle
    # The compiler can crash at random when amd64 is itself emulated, so retry.
    for i in 1 2 3 4 5; do make -k -j2 all linux-progs >/dev/null 2>&1 && break; done
    make all linux-progs
    make -s bundle EXTRA_BUNDLE_FILES="$(echo build/linux*)" >/dev/null 2>&1 || make bundle EXTRA_BUNDLE_FILES="$(echo build/linux*)"
    ls build/linux* | xargs -n1 basename | grep -v '^linuxtmp$' > /out/programs.txt
    rm -rf /rootfs
    debootstrap --variant=minbase trixie /rootfs http://deb.debian.org/debian >/dev/null 2>&1
    mkdir -p /rootfs/lib/modules
    cp -a /lib/modules/$KV /rootfs/lib/modules/
    for f in /rootfs/lib/modules/$KV/kernel/drivers/crypto/ccp/ccp.ko.xz /rootfs/lib/modules/$KV/kernel/virt/lib/irqbypass.ko.xz /rootfs/lib/modules/$KV/kernel/arch/x86/kvm/kvm.ko.xz /rootfs/lib/modules/$KV/kernel/arch/x86/kvm/kvm-amd.ko.xz; do xz -dkf $f; rm -f $f; done
    mkdir -p /rootfs/opt/jotun
    cp jotun libos.elf /rootfs/opt/jotun/
    cp -a bundle-depot /rootfs/opt/jotun/
    for so in $(ldd jotun | awk "{print \$3}" | grep "^/"); do mkdir -p /rootfs$(dirname $so); cp -L $so /rootfs$so; done
    chroot /rootfs ldconfig || true
    cp /bin/busybox /rootfs/bin/busybox
  '
fi

docker exec $CONTAINER sh -c 'cp /out/init /rootfs/init && chmod +x /rootfs/init && cp /out/run.sh /rootfs/opt/jotun/run.sh && chmod +x /rootfs/opt/jotun/run.sh && cd /rootfs && find . -print0 | cpio --null -o -H newc -R root:root 2>/dev/null | gzip -6 > /out/initramfs.cpio.gz'

# x86 memory ordering is stronger than arm64's, and with one host thread per
# emulated cpu QEMU does not fully preserve it: the outer kernel itself panics.
# One thread for all of them interleaves the cpus but keeps the ordering.
case "$(uname -m)" in x86_64) THREAD=multi ;; *) THREAD=single ;; esac
THREAD=${NESTED_THREAD:-$THREAD}

echo "== booting nested guest (QEMU TCG + SVM); log at $STAGE/qemu.log"
timeout ${NESTED_TIMEOUT:-2400} qemu-system-x86_64 \
  -machine pc -cpu max,+svm -m ${NESTED_RAM:-6144} -smp 2 -accel tcg,thread=$THREAD \
  -kernel "$STAGE/bzImage" -initrd "$STAGE/initramfs.cpio.gz" \
  -append 'console=ttyS0 panic=-1 loglevel=4' \
  -display none -serial stdio -monitor none -nic none \
  > "$STAGE/qemu.log" 2>&1 || true

grep -E '^SMOKE|NESTED-DONE' "$STAGE/qemu.log" || true
if grep -q '^SMOKE passed=[0-9]* failed=0' "$STAGE/qemu.log" &&
   grep -q 'kprot.test: identity-nowrite=ok physmap-nowrite=ok data-noexec=ok user-noaccess=ok' "$STAGE/qemu.log"; then
  echo "linux-nested: ok"
else
  echo "linux-nested: FAILURES (see $STAGE/qemu.log)"
  exit 1
fi
