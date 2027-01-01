# exFAT, FAT and ext cases; sourced by run.sh. Every volume is checked by an independent
# implementation: the format's own fsck and, for file contents, the Linux kernel's driver.
S=$R/usr/sbin

make_vol() { # file type megabytes options...
  local f=$1 t=$2 m=$3; shift 3
  rm -f "$f" "$f.4k"; truncate -s ${m}M "$f"
  if [ "$1" = 4kn ]; then shift; : > "$f.4k"; on_4k "$f" $S/mkfs.exfat -L big "$@" @ > "$f.mk" 2>&1 || { echo "FAIL mkfs $f: $(tail -1 "$f.mk")"; return 1; }; return; fi
  case $t in
    exfat) $S/mkfs.exfat -L "ছবি ভলিউম" "$@" "$f";;
    vfat) $S/mkfs.vfat -n TESTVOL "$@" "$f";;
    ext*) mkfs.$t -q -F -L testvol "$@" "$f";;
  esac > "$f.mk" 2>&1 || { echo "FAIL mkfs $f: $(tail -1 "$f.mk")"; return 1; }
}
check_vol() { # file type -> silent when clean
  case $2 in
    exfat) if [ -f "$1.4k" ]; then on_4k "$1" timeout 30 $S/fsck.exfat -n @; else timeout 30 $S/fsck.exfat -n "$1"; fi;;
    vfat) timeout 30 $S/fsck.vfat -n "$1";;
    ext*) timeout 30 e2fsck -fn "$1";;
  esac > "$1.ck" 2>&1 && ! grep -qiE 'corrupt|error|mismatch|wrong|orphan|reclaim|dirty' "$1.ck" || { tail -4 "$1.ck" | tr '\n' ' '; return 1; }
}
kmount() { # file type ro|rw
  local o=loop,$3; [ $2 = vfat ] && o=$o,utf8
  mkdir -p "$1.m"; if [ -f "$1.4k" ]; then mount -o $3 -t $2 $(losetup -f --show --sector-size 4096 "$1") "$1.m"; else mount -o $o -t $2 "$1" "$1.m"; fi || return 1; }
on_4k() { # file command... @ stands for a loop device with 4096-byte sectors
  local f=$1 d r; shift; d=$(losetup -f --show --sector-size 4096 "$f") || return 1
  "${@//@/$d}"; r=$?; losetup -d $d; return $r; }

fs_stress() { # name type megabytes seed ops mkfs-options...
  local n=$1 t=$2 m=$3 seed=$4 ops=$5 f=$W/$1.img; shift 5
  make_vol $f $t $m "$@" || return
  out=$(MANIFEST=$f.sum timeout 100 $B/fstool stress $f none - $seed $ops 2>&1 | tail -1)
  case "$out" in ok*) echo "PASS stress $n: $out";; *) echo "FAIL stress $n: $out"; return;; esac
  if c=$(check_vol $f $t); then echo "PASS fsck $n"; else echo "FAIL fsck $n: $c"; fi
  if kmount $f $t ro; then
    if (cd $f.m && sha256sum --quiet -c $f.sum) > $f.kc 2>&1; then echo "PASS Linux reads the same $n ($(wc -l < $f.sum) files)"; else echo "FAIL Linux differs $n: $(tail -1 $f.kc)"; fi
    kumount $f
  else echo "FAIL Linux can't mount $n"; fi
}

fs_interop() { # name type megabytes mkfs-options...   files written by Linux, then changed by us
  local n=$1 t=$2 m=$3 f=$W/$1.img; shift 3
  make_vol $f $t $m "$@" && kmount $f $t rw || { echo "FAIL prepare $n"; return; }
  (cd $f.m; mkdir -p deep/a/b/c many "বাংলা ফোল্ডার"
   for i in $(seq 1 400); do echo "file $i" > "many/entry number $i.txt"; done
   for i in 1 2 3 4 5 6; do head -c $((i * 333333)) /dev/urandom > deep/a/b/r$i; done
   # two files growing in turn end up fragmented
   for i in $(seq 1 40); do head -c 50000 /dev/urandom >> frag1; head -c 50000 /dev/urandom >> deep/frag2; sync -f .; done
   echo "হ্যালো" > "বাংলা ফোল্ডার/নোট 😀.txt"; : > empty
   head -c 100000 /dev/urandom > gone; rm gone; truncate -s 700000 holes; printf end >> holes
   case $t in ext*) ln -s deep/a link; ln frag1 hard; mkfifo pipe; fallocate -l 600000 prealloc; setfattr -n user.a -v b frag1;; esac
   true) 2>$f.err
  sync -f $f.m
  find $f.m -type f -printf './%P\0' | (cd $f.m; xargs -0 sha256sum) | sort > $f.k
  kumount $f
  $B/fstool sums $f none - 2>&1 | sort > $f.o
  if [ $(wc -l < $f.k) -gt 400 ] && cmp -s $f.k $f.o; then echo "PASS reads Linux files $n ($(wc -l < $f.k))"; else echo "FAIL reading $n: $(diff $f.k $f.o | head -2 | tr '\n' ' ')"; fi
  case $t in ext4) # writing into preallocated space must make it visible
    $B/fstool put $f none - /prealloc 100000 200000; kmount $f $t ro
    h=$( (head -c 100000 /dev/zero; head -c 200000 /dev/zero | tr '\0' x; head -c 300000 /dev/zero) | sha256sum); [ "$h" = "$(sha256sum < $f.m/prealloc)" ] && echo "PASS preallocated $n" || echo "FAIL preallocated $n"
    kumount $f;; esac
  out=$(MANIFEST=$f.sum timeout 60 $B/fstool stress $f none - 11 500 2>&1 | tail -1)
  case "$out" in ok*) echo "PASS stress on Linux volume $n";; *) echo "FAIL stress on Linux volume $n: $out";; esac
  if c=$(check_vol $f $t); then echo "PASS fsck after $n"; else echo "FAIL fsck after $n: $c"; fi
  kmount $f $t ro; [ $t != ${t#ext} ] && sed -i '/prealloc/d' $f.k
  if (cd $f.m && sha256sum --quiet -c $f.k $f.sum) > $f.kc 2>&1; then echo "PASS nothing else changed $n"; else echo "FAIL damaged $n: $(tail -1 $f.kc)"; fi
  kumount $f
}

fs_full() { # name type megabytes options...
  local n=$1 t=$2 f=$W/$1.img; make_vol $f $t "${@:3}" || return
  out=$(timeout 80 $B/fstool fill $f none - 2>&1 | tail -1)
  case "$out" in ok*) echo "PASS full $n: $out";; *) echo "FAIL full $n: $out";; esac
  if c=$(check_vol $f $t); then echo "PASS fsck full $n"; else echo "FAIL fsck full $n: $c"; fi
}

fs_huge() { # name type terabytes mkfs-options...   a sparse disk with a 2.2 TB file in front of ours
  local n=$1 t=$2 f=$W/$1.img; make_vol $f $t $(($3 * 1048576)) "${@:4}" && kmount $f $t rw || { echo "FAIL prepare $n"; return; }
  case $t in ext4) fallocate -l 2200G $f.m/huge;; *) truncate -s 2200G $f.m/huge;; esac || echo "FAIL huge file $n"
  kumount $f; local a=$(date +%s%N)
  out=$(MANIFEST=$f.sum timeout 90 $B/fstool stress $f none - 21 150 2>&1 | tail -1); a=$((($(date +%s%N) - a) / 1000000))
  case "$out" in ok*) echo "PASS stress $n in ${a}ms: $out";; *) echo "FAIL stress $n: $out"; return;; esac
  if c=$(check_vol $f $t); then echo "PASS fsck $n"; else echo "FAIL fsck $n: $c"; fi
  kmount $f $t ro && (cd $f.m && sha256sum --quiet -c $f.sum) > $f.kc 2>&1 && echo "PASS Linux reads the same $n" || echo "FAIL Linux differs $n: $(tail -1 $f.kc)"; kumount $f
}

ext_unplug() { # cable pulled: by us in mid-change, and by Linux with an unfinished journal
  local f=$W/unplug.img; make_vol $f ext4 64 || return
  $B/fstool crash $f none -
  $B/fstool ls $f none - rw | grep -q 'ro=1 note=2' && echo "PASS unfinished change opens read-only" || echo "FAIL unfinished change: $($B/fstool ls $f none - rw | head -1)"
  e2fsck -fy $f > $f.fix 2>&1; $B/fstool ls $f none - rw | grep -q 'ro=0 note=0' && echo "PASS writable after fsck" || echo "FAIL after fsck"
  make_vol $f ext4 64; kmount $f ext4 rw
  for i in $(seq 1 50); do echo $i > $f.m/j$i; done; sync -f $f.m; for i in $(seq 1 20); do rm $f.m/j$i; done; sync $f.m; sync -f $f.m
  cp $f $W/journal.img; kumount $f
  dumpe2fs -h $W/journal.img 2>/dev/null | grep -q needs_recovery || echo "FAIL journal test: journal is clean"
  c=$($B/fstool ls $W/journal.img none - rw); [ "$(grep -c ' j[0-9]*$' <<< "$c")" = 30 ] && grep -q 'ro=0' <<< "$c" && echo "PASS journal replayed" || echo "FAIL journal: $(head -1 <<< "$c") $(grep -c ' j' <<< "$c")"
  if c=$(check_vol $W/journal.img ext4); then echo "PASS fsck after replay"; else echo "FAIL fsck after replay: $c"; fi
}
kumount() { local d; d=$(findmnt -no SOURCE "$1.m"); umount "$1.m"; [ ! -f "$1.4k" ] || losetup -d $d; }
export -f kumount make_vol check_vol kmount on_4k fs_stress fs_interop fs_full fs_huge ext_unplug
export S

q fs_stress exfat-4k   exfat 100 1 1500 -c 4K
q fs_stress exfat-32k  exfat 100 2 1500 -c 32K
q fs_stress exfat-128k exfat 200 3 1500 -c 128K
q fs_stress exfat-512b exfat 60  4 1000 -c 512
q fs_stress exfat-4kn  exfat 200 5 1000 4kn
q fs_stress fat12      vfat  4   6 1000 -F 12
q fs_stress fat16      vfat  60  7 1500 -F 16
q fs_stress fat32-512b vfat  60  8 1500 -F 32 -s 1
q fs_stress fat32-4k   vfat  300 9 1500 -F 32 -s 8
q fs_stress fat32-4kn  vfat  300 10 1000 -F 32 -S 4096
q fs_stress ext2-1k    ext2  60  1 1500 -b 1024
q fs_stress ext3-4k    ext3  100 2 1500 -b 4096
q fs_stress ext4-4k    ext4  100 3 1500 -b 4096
q fs_stress ext4-1k    ext4  60  4 1500 -b 1024
q fs_stress ext4-plain ext4  100 5 1000 -O ^metadata_csum,^64bit,^flex_bg -I 128
q fs_stress ext4-inline ext4 100 6 1500 -O inline_data -I 256
q fs_interop i-exfat   exfat 100
q fs_interop i-fat32   vfat  300 -F 32
q fs_interop i-ext2    ext2  100
q fs_interop i-ext4    ext4  100
q fs_interop i-ext4-1k ext4  80 -b 1024
q fs_full f-exfat exfat 40 -c 4K
q fs_full f-fat16 vfat  40 -F 16
q fs_full f-fat32 vfat  40 -F 32 -s 1
q fs_full f-ext4  ext4  40
q fs_full f-ext2  ext2  40 -m 0
q ext_unplug
q fs_huge h-exfat exfat 4 -c 128K
q fs_huge h-ext4 ext4 4
