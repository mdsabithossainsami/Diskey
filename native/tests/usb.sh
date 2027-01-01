#!/bin/bash
# Boots small virtual machines with simulated USB drives and runs usbtest in them (about 40 s).
# Needs $T/vm/root with QEMU, a kernel with its modules, and a static busybox, unpacked from packages.
T=${T:-/root/nvme-test-tools}; V=$T/vm; R=$V/root; W=$V/work
[ -d "$R/boot" ] || { echo "SKIP usb: no $R"; exit 0; }
K=$(basename "$R"/boot/vmlinuz-*); K=${K#vmlinuz-}
rm -rf "${V:?}/work"; mkdir -p "$W"/fs/{proc,sys,dev,m}
cp "$R/usr/bin/busybox" "$T/build/usbtest" "$W/fs/"
L=usr/lib/x86_64-linux-gnu; export LD_LIBRARY_PATH=$R/$L:$R/lib/x86_64-linux-gnu:$T/root/$L:$T/root/lib/x86_64-linux-gnu
for m in usb/storage/usb-storage usb/storage/uas usb/host/xhci-pci-renesas usb/host/xhci-pci; do
  "$R/usr/bin/zstd" -dqf "$R/lib/modules/$K/kernel/drivers/$m.ko.zst" -o "$W/fs/m/$(basename $m).ko" 2>/dev/null
done
cat > "$W/fs/init" <<'INIT'
#!/busybox sh
/busybox mount -t proc p /proc; /busybox mount -t sysfs s /sys; /busybox mount -t devtmpfs d /dev
for m in usb-storage uas xhci-pci-renesas xhci-pci; do [ -f /m/$m.ko ] && /busybox insmod /m/$m.ko; done
/busybox sleep 3
for a in $(/busybox cat /proc/cmdline); do case $a in how=*) how=${a#how=};; mode=*) mode=${a#mode=};; esac; done
for i in /sys/bus/usb/devices/*:1.0; do
  [ "$(/busybox cat $i/bInterfaceClass)" = 08 ] || continue
  d=${i%:1.0}; echo "driver $(/busybox basename $(/busybox readlink $i/driver)), speed $(/busybox cat $d/speed)"
  /usbtest $(/busybox printf /dev/bus/usb/%03d/%03d $(/busybox cat $d/busnum) $(/busybox cat $d/devnum)) $how $mode
done
/busybox poweroff -f
INIT
chmod +x "$W/fs/init"
(cd "$W/fs" && find . | "$R/usr/bin/cpio" -o -H newc 2>/dev/null) | gzip -1 > "$W/initrd"
vm() { # name how mode drive devices...
  local n=$1 how=$2 mode=$3 drive=$4; shift 4
  timeout 55 "$R/usr/bin/qemu-system-x86_64" -L "$R/usr/share/qemu" -L "$R/usr/share/seabios" -enable-kvm -cpu host -m 384 -smp 2 \
    -display none -nodefaults -serial "file:$W/$n.log" -no-reboot -kernel "$R/boot/vmlinuz-$K" -initrd "$W/initrd" \
    -append "console=ttyS0 quiet loglevel=4 how=$how mode=$mode" -drive "if=none,id=d,format=raw,$drive" "$@" > "$W/$n.err" 2>&1
  if grep -aq '^PASS' "$W/$n.log"; then echo "PASS usb $n: $(grep -aE '^driver|operations|bytes' "$W/$n.log" | tr -d '\r' | tr '\n' ' ')"
  else echo "FAIL usb $n: $(cat "$W/$n.log" "$W/$n.err" 2>/dev/null | tail -n 8 | tr -d '\r' | tr '\n' '|')"; fi
}
disk() { truncate -s 64M "$W/$1.img"; echo "file=$W/$1.img,cache=unsafe"; }
printf '[inject-error]\nevent = "read_aio"\nerrno = "5"\nsector = "2048"\n' > "$W/bad.conf"; disk bad > /dev/null
# A BitLocker drive with NTFS inside, as in run.sh
truncate -s 100M "$W/plain.src"; "$T/root/sbin/mkntfs" -q -F -Q -c 4096 "$W/plain.src" > /dev/null 2>&1
cp --sparse=always "$T/images/bitlk-images/bitlk-aes-xts-128.img" "$W/bitlk.img"
"$T/build/fstool" format "$W/bitlk.img" pw anaconda "$W/plain.src" > "$W/format.log" 2>&1 || echo "FAIL usb format: $(cat "$W/format.log")"
X="-device qemu-xhci,id=x"; H="-device usb-ehci,id=x"; U="-device usb-uas,id=u,bus=x.0"; S="-device scsi-hd,bus=u.0,drive=d,rotation_rate=5400"
vm uas3       uas plain "$(disk uas3)" $X $U $S &
vm uas3-reset uas reset "$(disk uas3r)" $X $U $S &
vm uas3-4k    uas plain "$(disk uas4k)" $X $U $S,logical_block_size=4096,physical_block_size=4096 &
vm uas2       uas plain "$(disk uas2)" $H $U $S &
vm uas2-reset uas reset "$(disk uas2r)" $H $U $S &
wait
vm bot3       bot plain "$(disk bot3)" $X -device usb-storage,bus=x.0,drive=d &
vm bot3-reset bot reset "$(disk bot3r)" $X -device usb-storage,bus=x.0,drive=d &
vm uas3-bad   uas bad "file=blkdebug:$W/bad.conf:$W/bad.img" $X $U $S &
vm uas3-bitlocker uas bitlocker "file=$W/bitlk.img,cache=unsafe" $X $U $S &
wait
