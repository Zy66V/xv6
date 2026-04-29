#!/usr/bin/env bash
set -euo pipefail

image="${2:-ext2.img}"
mode="${1:-}"

usage() {
  cat <<'EOF'
usage: scripts/ext2_corrupt.sh metadata|filetype|tree-meta|tree-missing|orphan-file|orphan-dir|orphan-symlink|orphan-invalid-file|orphan-dup-file|reachable-invalid-file|reachable-dup-file|reachable-invalid-symlink|reachable-invalid-hardlink|reachable-dup-hardlink|free-bitmap|set-error|clear-error [image]

modes:
  metadata   corrupt superblock/group-descriptor free-count fields
  filetype   corrupt one root-directory dirent file_type field
  tree-meta  corrupt one child directory '..' target and inode nlink
  tree-missing remove one child directory '.'/'..' entries and inflate nlink
  orphan-file remove one root regular-file dirent without freeing its inode
  orphan-dir remove one root child-directory dirent without freeing its inode
  orphan-symlink create one root symlink then remove its dirent without freeing inode
  orphan-invalid-file create one orphan regular file and poison its first block pointer
  orphan-dup-file create one orphan regular file whose first data block duplicates a live file
  reachable-invalid-file create a reachable regular file and poison its first block pointer
  reachable-dup-file create a reachable regular file whose first data block duplicates a live file
  reachable-invalid-symlink create a reachable long symlink and poison its first block pointer
  reachable-invalid-hardlink create a reachable hardlinked regular file pair and poison their shared first block pointer
  reachable-dup-hardlink create a reachable hardlinked regular file pair whose shared first block duplicates a live file
  free-bitmap clear one referenced data block's bitmap bit without touching inode refs
  set-error  force superblock s_state to ERROR_FS
  clear-error force superblock s_state to VALID_FS
EOF
}

if [[ -z "${mode}" ]]; then
  usage
  exit 1
fi

if [[ ! -f "${image}" ]]; then
  echo "ext2_corrupt: image not found: ${image}" >&2
  exit 1
fi

read_u32() {
  local off="$1"
  od -An -tu4 -N4 -j "${off}" "${image}" | tr -d ' \n'
}

write_u32() {
  local off="$1"
  local value="$2"
  perl -e 'print pack("V", shift)' "${value}" | dd of="${image}" bs=1 seek="${off}" conv=notrunc status=none
}

write_u16() {
  local off="$1"
  local value="$2"
  perl -e 'print pack("v", shift)' "${value}" | dd of="${image}" bs=1 seek="${off}" conv=notrunc status=none
}

super_off=1024
log_block_size="$(read_u32 $((super_off + 24)))"
block_size=$((1024 << log_block_size))
if [[ "${block_size}" -eq 1024 ]]; then
  gd_off=$((2 * block_size))
else
  gd_off=$((1 * block_size))
fi

case "${mode}" in
  metadata)
    write_u32 $((super_off + 12)) 77
    write_u32 $((super_off + 16)) 7
    write_u16 $((gd_off + 12)) 166
    write_u16 $((gd_off + 14)) 16
    write_u16 $((gd_off + 16)) 88
    echo "ext2_corrupt: injected metadata count corruption into ${image}"
    ;;
  filetype)
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 {
  return unpack("v", read_at($_[0], $_[1], 2));
}

sub read_u32 {
  return unpack("V", read_at($_[0], $_[1], 4));
}

sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name ne "." && $name ne "..") {
      my $new_type = ($file_type == 2) ? 1 : 2;
      write_u8($fh, $entry_off + 7, $new_type);
      print "ext2_corrupt: changed root dirent '$name' file_type $file_type -> $new_type in $image\n";
      close $fh;
      exit 0;
    }
  }
  $off += $rec_len;
}

die "no candidate root dirent found\n";
EOF
    ;;
  tree-meta)
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $inodes_per_group = read_u32($fh, $super_off + 40);
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);

sub inode_off {
  my ($inum) = @_;
  return $inode_table * $block_size + ($inum - 1) * $inode_size;
}

my $root_off = inode_off(2);
my $root_block = read_u32($fh, $root_off + 40);
die "root directory has no data block\n" if !$root_block;

my ($child_inum, $child_name) = (0, "");
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name ne "." && $name ne ".." && $file_type == 2) {
      $child_inum = $inode;
      $child_name = $name;
      last;
    }
  }
  $off += $rec_len;
}
die "no child directory found in root\n" if !$child_inum;

my $child_off = inode_off($child_inum);
my $child_block = read_u32($fh, $child_off + 40);
die "child directory has no data block\n" if !$child_block;

my $child_dir_off = $child_block * $block_size;
$off = 0;
my $patched = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $child_dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid child rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "..") {
      write_u32($fh, $entry_off, $child_inum);
      $patched = 1;
      last;
    }
  }
  $off += $rec_len;
}
die "child directory missing .. entry\n" if !$patched;

write_u16($fh, $child_off + 26, 7);
print "ext2_corrupt: changed dir '$child_name'(..->$child_inum, nlink=7) in $image\n";
close $fh;
EOF
    ;;
  tree-missing)
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub inode_off {
  my ($inum, $inode_table, $block_size, $inode_size) = @_;
  return $inode_table * $block_size + ($inum - 1) * $inode_size;
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);

my $root_off = inode_off(2, $inode_table, $block_size, $inode_size);
my $root_block = read_u32($fh, $root_off + 40);
die "root directory has no data block\n" if !$root_block;

my ($child_inum, $child_name) = (0, "");
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name ne "." && $name ne ".." && $file_type == 2) {
      $child_inum = $inode;
      $child_name = $name;
      last;
    }
  }
  $off += $rec_len;
}
die "no child directory found in root\n" if !$child_inum;

my $child_off = inode_off($child_inum, $inode_table, $block_size, $inode_size);
my $child_block = read_u32($fh, $child_off + 40);
die "child directory has no data block\n" if !$child_block;

my $child_dir_off = $child_block * $block_size;
$off = 0;
my ($dot_removed, $dotdot_removed) = (0, 0);
while ($off + 8 <= $block_size) {
  my $entry_off = $child_dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid child rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq ".") {
      write_u32($fh, $entry_off, 0);
      $dot_removed = 1;
    } elsif ($name eq "..") {
      write_u32($fh, $entry_off, 0);
      $dotdot_removed = 1;
    }
  }
  $off += $rec_len;
}
die "child directory missing . entry\n" if !$dot_removed;
die "child directory missing .. entry\n" if !$dotdot_removed;

write_u16($fh, $child_off + 26, 9);
print "ext2_corrupt: removed . and .. from dir '$child_name' and set nlink=9 in $image\n";
close $fh;
EOF
    ;;
  orphan-file)
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name ne "." && $name ne ".." && $file_type == 1) {
      write_u32($fh, $entry_off, 0);
      write_u8($fh, $entry_off + 7, 0);
      print "ext2_corrupt: orphaned root file '$name' (inode $inode) in $image\n";
      close $fh;
      exit 0;
    }
  }
  $off += $rec_len;
}

die "no root regular file found\n";
EOF
    ;;
  orphan-dir)
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name ne "." && $name ne ".." && $name ne "lost+found" && $file_type == 2) {
      write_u32($fh, $entry_off, 0);
      write_u8($fh, $entry_off + 7, 0);
      print "ext2_corrupt: orphaned root dir '$name' (inode $inode) in $image\n";
      close $fh;
      exit 0;
    }
  }
  $off += $rec_len;
}

die "no eligible root child directory found\n";
EOF
    ;;
  orphan-symlink)
    debugfs -w -R "symlink /orphan-link /hello.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "orphan-link") {
      write_u32($fh, $entry_off, 0);
      write_u8($fh, $entry_off + 7, 0);
      print "ext2_corrupt: orphaned root symlink '$name' (inode $inode) in $image\n";
      close $fh;
      exit 0;
    }
  }
  $off += $rec_len;
}

die "orphan-link symlink not found in root directory\n";
EOF
    ;;
  orphan-invalid-file)
    debugfs -w -R "write tests/ext2/payload/hello.txt /invalid-orphan.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $blocks_count = read_u32($fh, $super_off + 4);
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $target_inode = 0;
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "invalid-orphan.txt") {
      $target_inode = $inode;
      write_u32($fh, $entry_off, 0);
      write_u8($fh, $entry_off + 7, 0);
      last;
    }
  }
  $off += $rec_len;
}
die "invalid-orphan.txt not found in root directory\n" if !$target_inode;

my $inode_off = $inode_table * $block_size + ($target_inode - 1) * $inode_size;
my $old_block = read_u32($fh, $inode_off + 40);
die "invalid-orphan.txt has no first data block\n" if !$old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $old_block, $super_off);
write_u32($fh, $inode_off + 40, $blocks_count + 17);
print "ext2_corrupt: orphaned invalid file 'invalid-orphan.txt' (inode $target_inode) old_block=$old_block invalid_block=" . ($blocks_count + 17) . " in $image\n";
close $fh;
EOF
    ;;
  orphan-dup-file)
    debugfs -w -R "write tests/ext2/payload/hello.txt /dup-orphan.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $hello_inode = 0;
my $dup_inode = 0;
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "hello.txt") {
      $hello_inode = $inode;
    } elsif ($name eq "dup-orphan.txt") {
      $dup_inode = $inode;
      write_u32($fh, $entry_off, 0);
      write_u8($fh, $entry_off + 7, 0);
    }
  }
  $off += $rec_len;
}
die "hello.txt not found\n" if !$hello_inode;
die "dup-orphan.txt not found in root directory\n" if !$dup_inode;

my $hello_inode_off = $inode_table * $block_size + ($hello_inode - 1) * $inode_size;
my $dup_inode_off = $inode_table * $block_size + ($dup_inode - 1) * $inode_size;
my $hello_block = read_u32($fh, $hello_inode_off + 40);
my $dup_old_block = read_u32($fh, $dup_inode_off + 40);
die "hello.txt has no first data block\n" if !$hello_block;
die "dup-orphan.txt has no first data block\n" if !$dup_old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $dup_old_block, $super_off);
write_u32($fh, $dup_inode_off + 40, $hello_block);
print "ext2_corrupt: orphaned duplicate file 'dup-orphan.txt' (inode $dup_inode) old_block=$dup_old_block shared_block=$hello_block with hello.txt (inode $hello_inode) in $image\n";
close $fh;
EOF
    ;;
  reachable-invalid-file)
    debugfs -w -R "write tests/ext2/payload/hello.txt /invalid-live.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}
sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);
my $super_off = 1024;
my $blocks_count = read_u32($fh, $super_off + 4);
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $target_inode = 0;
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "invalid-live.txt") {
      $target_inode = $inode;
      last;
    }
  }
  $off += $rec_len;
}
die "invalid-live.txt not found in root directory\n" if !$target_inode;

my $inode_off = $inode_table * $block_size + ($target_inode - 1) * $inode_size;
my $old_block = read_u32($fh, $inode_off + 40);
die "invalid-live.txt has no first data block\n" if !$old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $old_block, $super_off);
write_u32($fh, $inode_off + 40, $blocks_count + 33);
print "ext2_corrupt: reachable invalid file 'invalid-live.txt' (inode $target_inode) old_block=$old_block invalid_block=" . ($blocks_count + 33) . " in $image\n";
close $fh;
EOF
    ;;
  reachable-dup-file)
    debugfs -w -R "write tests/ext2/payload/hello.txt /dup-live.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}
sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);
my $super_off = 1024;
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $hello_inode = 0;
my $dup_inode = 0;
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "hello.txt") {
      $hello_inode = $inode;
    } elsif ($name eq "dup-live.txt") {
      $dup_inode = $inode;
    }
  }
  $off += $rec_len;
}
die "hello.txt not found\n" if !$hello_inode;
die "dup-live.txt not found in root directory\n" if !$dup_inode;

my $hello_inode_off = $inode_table * $block_size + ($hello_inode - 1) * $inode_size;
my $dup_inode_off = $inode_table * $block_size + ($dup_inode - 1) * $inode_size;
my $hello_block = read_u32($fh, $hello_inode_off + 40);
my $dup_old_block = read_u32($fh, $dup_inode_off + 40);
die "hello.txt has no first data block\n" if !$hello_block;
die "dup-live.txt has no first data block\n" if !$dup_old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $dup_old_block, $super_off);
write_u32($fh, $dup_inode_off + 40, $hello_block);
print "ext2_corrupt: reachable duplicate file 'dup-live.txt' (inode $dup_inode) old_block=$dup_old_block shared_block=$hello_block with hello.txt (inode $hello_inode) in $image\n";
close $fh;
EOF
    ;;
  reachable-invalid-symlink)
    debugfs -w -R 'symlink /invalid-live-link /this/is/a/very/long/ext2/symlink/target/used/to/force/an/external/data/block/for/recovery/testing/payload.txt' "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}
sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);
my $super_off = 1024;
my $blocks_count = read_u32($fh, $super_off + 4);
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $target_inode = 0;
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "invalid-live-link") {
      $target_inode = $inode;
      last;
    }
  }
  $off += $rec_len;
}
die "invalid-live-link not found in root directory\n" if !$target_inode;

my $inode_off = $inode_table * $block_size + ($target_inode - 1) * $inode_size;
my $old_block = read_u32($fh, $inode_off + 40);
die "invalid-live-link has no first data block\n" if !$old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $old_block, $super_off);
write_u32($fh, $inode_off + 40, $blocks_count + 41);
print "ext2_corrupt: reachable invalid symlink 'invalid-live-link' (inode $target_inode) old_block=$old_block invalid_block=" . ($blocks_count + 41) . " in $image\n";
close $fh;
EOF
    ;;
  reachable-invalid-hardlink)
    debugfs -w -R "write tests/ext2/payload/hello.txt /invalid-hl-a.txt" "${image}" >/dev/null 2>&1
    debugfs -w -R "link /invalid-hl-a.txt /invalid-hl-b.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}
sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);
my $super_off = 1024;
my $blocks_count = read_u32($fh, $super_off + 4);
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my ($target_inode, $found_a, $found_b) = (0, 0, 0);
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "invalid-hl-a.txt") {
      $target_inode = $inode;
      $found_a = 1;
    } elsif ($name eq "invalid-hl-b.txt") {
      $target_inode = $inode if !$target_inode;
      $found_b = 1;
    }
  }
  $off += $rec_len;
}
die "hardlink pair not found in root directory\n" if !$target_inode || !$found_a || !$found_b;

my $inode_off = $inode_table * $block_size + ($target_inode - 1) * $inode_size;
my $old_block = read_u32($fh, $inode_off + 40);
die "invalid-hl inode has no first data block\n" if !$old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $old_block, $super_off);
write_u32($fh, $inode_off + 40, $blocks_count + 57);
print "ext2_corrupt: reachable invalid hardlink pair 'invalid-hl-a.txt'/'invalid-hl-b.txt' (inode $target_inode) old_block=$old_block invalid_block=" . ($blocks_count + 57) . " in $image\n";
close $fh;
EOF
    ;;
  reachable-dup-hardlink)
    debugfs -w -R "write tests/ext2/payload/hello.txt /dup-hl-a.txt" "${image}" >/dev/null 2>&1
    debugfs -w -R "link /dup-hl-a.txt /dup-hl-b.txt" "${image}" >/dev/null 2>&1
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}
sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u16 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("v", $val), 2) == 2 or die "write failed\n";
}
sub write_u32 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("V", $val), 4) == 4 or die "write failed\n";
}
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}
sub clear_block_bit {
  my ($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group, $blockno, $super_off) = @_;
  my $group = int(($blockno - $first_data_block) / $blocks_per_group);
  my $bi = ($blockno - $first_data_block) % $blocks_per_group;
  my $group_off = $gd_off + $group * 32;
  my $bitmap_block = read_u32($fh, $group_off + 0);
  my $byte_off = $bitmap_block * $block_size + int($bi / 8);
  my $byte = unpack("C", read_at($fh, $byte_off, 1));
  my $mask = 1 << ($bi % 8);
  if ($byte & $mask) {
    $byte &= ~$mask;
    write_u8($fh, $byte_off, $byte);
    my $sb_free = read_u32($fh, $super_off + 12);
    write_u32($fh, $super_off + 12, $sb_free + 1);
    my $gd_free = read_u16($fh, $group_off + 12);
    write_u16($fh, $group_off + 12, $gd_free + 1);
  }
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);
my $super_off = 1024;
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my ($hello_inode, $target_inode, $found_a, $found_b) = (0, 0, 0, 0);
my $dir_off = $root_block * $block_size;
my $off = 0;
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name eq "hello.txt") {
      $hello_inode = $inode;
    } elsif ($name eq "dup-hl-a.txt") {
      $target_inode = $inode;
      $found_a = 1;
    } elsif ($name eq "dup-hl-b.txt") {
      $target_inode = $inode if !$target_inode;
      $found_b = 1;
    }
  }
  $off += $rec_len;
}
die "hello.txt not found\n" if !$hello_inode;
die "hardlink pair not found in root directory\n" if !$target_inode || !$found_a || !$found_b;

my $hello_inode_off = $inode_table * $block_size + ($hello_inode - 1) * $inode_size;
my $target_inode_off = $inode_table * $block_size + ($target_inode - 1) * $inode_size;
my $hello_block = read_u32($fh, $hello_inode_off + 40);
my $old_block = read_u32($fh, $target_inode_off + 40);
die "hello.txt has no first data block\n" if !$hello_block;
die "dup-hl inode has no first data block\n" if !$old_block;
clear_block_bit($fh, $gd_off, $block_size, $first_data_block, $blocks_per_group,
                $old_block, $super_off);
write_u32($fh, $target_inode_off + 40, $hello_block);
print "ext2_corrupt: reachable duplicate hardlink pair 'dup-hl-a.txt'/'dup-hl-b.txt' (inode $target_inode) old_block=$old_block shared_block=$hello_block with hello.txt (inode $hello_inode) in $image\n";
close $fh;
EOF
    ;;
  free-bitmap)
    perl - "${image}" <<'EOF'
use strict;
use warnings;

my $image = shift @ARGV;

sub read_at {
  my ($fh, $off, $len) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  sysread($fh, my $buf, $len) == $len or die "read failed\n";
  return $buf;
}

sub read_u16 { unpack("v", read_at($_[0], $_[1], 2)); }
sub read_u32 { unpack("V", read_at($_[0], $_[1], 4)); }
sub write_u8 {
  my ($fh, $off, $val) = @_;
  sysseek($fh, $off, 0) or die "seek failed\n";
  syswrite($fh, pack("C", $val), 1) == 1 or die "write failed\n";
}

open my $fh, "+<", $image or die "open failed\n";
binmode($fh);

my $super_off = 1024;
my $blocks_count = read_u32($fh, $super_off + 4);
my $first_data_block = read_u32($fh, $super_off + 20);
my $log_block_size = read_u32($fh, $super_off + 24);
my $block_size = 1024 << $log_block_size;
my $blocks_per_group = read_u32($fh, $super_off + 32);
my $inode_size = read_u16($fh, $super_off + 88);
$inode_size = 128 if $inode_size == 0;
my $gd_off = ($block_size == 1024) ? (2 * $block_size) : $block_size;
my $inode_table = read_u32($fh, $gd_off + 8);
my $block_bitmap_block = read_u32($fh, $gd_off + 0);
my $root_inode_off = $inode_table * $block_size + (2 - 1) * $inode_size;
my $root_block = read_u32($fh, $root_inode_off + 40);
die "root directory has no data block\n" if !$root_block;

my $dir_off = $root_block * $block_size;
my $off = 0;
my $target_inode = 0;
my $target_name = "";
while ($off + 8 <= $block_size) {
  my $entry_off = $dir_off + $off;
  my $inode = read_u32($fh, $entry_off);
  my $rec_len = read_u16($fh, $entry_off + 4);
  my $name_len = unpack("C", read_at($fh, $entry_off + 6, 1));
  my $file_type = unpack("C", read_at($fh, $entry_off + 7, 1));
  die "invalid rec_len\n" if $rec_len < 8 || $off + $rec_len > $block_size;
  if ($inode != 0) {
    my $name = read_at($fh, $entry_off + 8, $name_len);
    if ($name ne "." && $name ne ".." && $file_type == 1) {
      $target_inode = $inode;
      $target_name = $name;
      last;
    }
  }
  $off += $rec_len;
}
die "no root regular file found\n" if !$target_inode;

my $inode_off = $inode_table * $block_size + ($target_inode - 1) * $inode_size;
my $data_block = read_u32($fh, $inode_off + 40);
die "target file has no first data block\n" if !$data_block;
die "data block out of range\n" if $data_block < $first_data_block || $data_block >= $blocks_count;

my $group = int(($data_block - $first_data_block) / $blocks_per_group);
die "free-bitmap currently only supports group 0 targets\n" if $group != 0;
my $bi = ($data_block - $first_data_block) % $blocks_per_group;
my $byte_off = $block_bitmap_block * $block_size + int($bi / 8);
my $byte = unpack("C", read_at($fh, $byte_off, 1));
$byte &= ~(1 << ($bi % 8));
write_u8($fh, $byte_off, $byte);
print "ext2_corrupt: cleared bitmap bit for block $data_block referenced by '$target_name' (inode $target_inode) in $image\n";
close $fh;
EOF
    ;;
  set-error)
    write_u16 $((super_off + 58)) 2
    echo "ext2_corrupt: forced ERROR_FS state in ${image}"
    ;;
  clear-error)
    write_u16 $((super_off + 58)) 1
    echo "ext2_corrupt: forced VALID_FS state in ${image}"
    ;;
  *)
    usage
    exit 1
    ;;
esac
