#!/bin/bash
# Full native test suite (WSL/Linux, root for the cryptsetup cross-check). Touches copies only.
T=${T:-/root/nvme-test-tools}; I=$T/images/bitlk-images; B=$T/build; W=$T/work; R=$T/root
export T I B W R LD_LIBRARY_PATH=$R/usr/lib/x86_64-linux-gnu:$R/lib/x86_64-linux-gnu
for m in $(awk -v w="$W/" 'index($2,w)==1{print $2}' /proc/mounts); do umount "$m"; done  # left by an interrupted run
rm -rf "$W"; mkdir -p "$W"; HERE=$(cd "$(dirname "$0")" && pwd); cd "$W" || exit 1

conf() { sed -n "/^\[$1\]\$/,/^\$/p" $I/images.conf | sed -n "s/^$2=//p"; }
sha_case() { # image mode secret expected
  got=$(timeout 50 $B/fstool sha $I/$1.img $2 "$3" 2>&1)
  if [ -z "$4" ]; then echo "INFO $1/$2 no reference: $got"; elif [ "$got" = "$4" ]; then echo "PASS sha $1/$2"; else echo "FAIL sha $1/$2: $got"; fi
}
stress_case() { # name image mode secret seed ops [plain]
  local o=0
  f=$W/$1.img; cp --sparse=always "$2" "$f"
  if [ "$3" != none ]; then o=$($B/fstool format "$f" $3 "$4" $W/$7.src 2>&1) || { echo "FAIL format $1: $o"; return; }; fi
  out=$(timeout 55 $B/fstool stress "$f" $3 "$4" $5 $6 2>&1 | tail -1)
  case "$out" in ok*) echo "PASS stress $1: $out";; *) echo "FAIL stress $1: $out"; return;; esac
  dev=$f
  if [ "$3" != none ]; then
    if printf %s "$4" | timeout 30 $R/sbin/cryptsetup bitlkOpen -r --key-file - "$f" t_$1 >/dev/null 2>$W/$1.cs; then
      dev=/dev/mapper/t_$1
      a=$(sha256sum < $dev | cut -d' ' -f1); b=$($B/fstool sha "$f" $3 "$4")
      [ "$a" = "$b" ] && echo "PASS cryptsetup agrees after writes: $1" || echo "FAIL cryptsetup differs: $1"
    else echo "SKIP cryptsetup $1: $(tail -1 $W/$1.cs)"; dev=; fi
  fi
  if [ -n "$dev" ]; then
    timeout 20 $T/ck/ntfsck $dev > $W/$1.ck 2>&1; echo "INFO ntfsck $1 rc=$? $(sort $W/$1.ck | uniq -c | sort -rn | head -5 | tr '\n' '|' | cut -c1-260)"
    timeout 20 $R/bin/ntfsinfo -m $dev >/dev/null 2>$W/$1.ni && echo "PASS ntfsinfo $1" || echo "FAIL ntfsinfo $1: $(head -1 $W/$1.ni)"
    timeout 25 $R/sbin/ntfsresize --info --force --no-progress-bar $dev > $W/$1.rs 2>&1
    # Clusters the format step set aside for BitLocker belong to no file, so exactly that many are "extra".
    want=$(( ${o##*=} / 4096 )); bad=$(sed -n "s/.*Totally \([0-9]*\) cluster accounting.*/\1/p" $W/$1.rs); grep -q "Accounting clusters" $W/$1.rs || bad=not-run
    other=$(grep "accounting failed" $W/$1.rs | grep -vc "extra cluster")
    [ "${bad:-0}" = "$want" ] && [ $other = 0 ] && echo "PASS cluster accounting $1 (reserved $want)" || echo "FAIL cluster accounting $1: mismatches=${bad:-0} reserved=$want other=$other"
  fi
  [ "$dev" = "/dev/mapper/t_$1" ] && $R/sbin/cryptsetup close t_$1
}
export -f conf sha_case stress_case

jobs=$W/jobs; q() { printf '%q ' "$@" >> $jobs; echo >> $jobs; }
q $B/scsitest
for n in $(sed -n 's/^\[\(.*\)\]$/\1/p' $I/images.conf); do
  s=$(conf $n SHA256SUM)
  p=$(conf $n PW); [ -n "$p" ] && q sha_case $n pw "$p" "$s"
  p=$(conf $n RP); [ -n "$p" ] && q sha_case $n rp "$p" "$s"
  p=$(conf $n RP2); [ -n "$p" ] && q sha_case $n rp "$p" "$s"
  case $n in *clearkey*) q sha_case $n clear - "$s";; esac
done
for c in 512 4096 65536; do truncate -s 100M $W/plain$c.src; $R/sbin/mkntfs -q -F -Q -c $c $W/plain$c.src >/dev/null 2>&1; q stress_case plain$c $W/plain$c.src none - $c 1500; done
truncate -s 100M $W/plain4k.src; $R/sbin/mkntfs -q -F -Q -s 4096 -c 4096 $W/plain4k.src >/dev/null 2>&1
for n in xts-128 xts-256 cbc-128 cbc-256 cbc-elephant-128 cbc-elephant-256 xts-128-4k cbc-128-4k; do case $n in *4k) s=plain4k;; *) s=plain4096;; esac; q stress_case $n $I/bitlk-aes-$n.img pw anaconda 7 1500 $s; done
# BitLocker To Go: exFAT inside the encrypted volume
make_exfat() { truncate -s 90M $W/xf.src; $R/usr/sbin/mkfs.exfat -c 4K $W/xf.src > /dev/null 2>&1; }; make_exfat
stress_inner() { f=$W/$1.img; cp --sparse=always "$2" "$f"; $B/fstool format "$f" pw anaconda $W/xf.src > $f.fmt || { echo "FAIL format $1: $(cat $f.fmt)"; return; }
  out=$(timeout 80 $B/fstool stress "$f" pw anaconda 5 1000 2>&1 | tail -1); case "$out" in ok*) echo "PASS stress $1: $out";; *) echo "FAIL stress $1: $out";; esac; }
export -f stress_inner
q stress_inner bitlocker-exfat $I/bitlk-aes-xts-128.img
. "$HERE/formats.sh"
[ -n "$ONLY" ] && grep -E "$ONLY" $jobs > $jobs.o && mv $jobs.o $jobs
tac $jobs > $jobs.r  # longest cases first
runner_status=0
xargs -d "\n" -P 14 -I{} bash -c 's=$EPOCHREALTIME; {}; e=$EPOCHREALTIME; echo "TIME $(( (${e/./} - ${s/./}) / 1000 ))ms {}" | cut -c1-90 >> $W/times' < $jobs.r > $W/results 2>&1 || runner_status=$?
r=$($B/fstool sha $I/bitlk-aes-xts-128.img pw wrong; echo $?); echo "$([ "${r##*$'\n'}" = 2 ] && echo PASS || echo FAIL) wrong password rejected" >> $W/results
grep -v "^PASS sha" $W/results | sort; echo "slowest:"; sort -t" " -k2 -rn $W/times | sed "s/^TIME //" | sort -rn | head -5
failures=$(grep -c "^FAIL" "$W/results")
count_status=$?
echo "--- PASS $(grep -c -E "^(PASS|scsi ok)" $W/results)  FAIL $failures"
[ -n "$KEEP" ] || rm -f $W/*.img $W/*.src
# grep returns 1 for zero matches and 2 for a read error.
if (( runner_status != 0 || count_status > 1 || failures != 0 )); then
  exit 1
fi
