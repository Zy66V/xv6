#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PAYLOAD_DIR="$ROOT_DIR/tests/ext2/payload"
IMAGE_PATH="${1:-$ROOT_DIR/tests/ext2/sample.ext2}"
TMP_DIR="$(mktemp -d)"

cleanup() {
  rm -rf "$TMP_DIR"
}
trap cleanup EXIT

mkdir -p "$(dirname "$IMAGE_PATH")"

if ! command -v mke2fs >/dev/null 2>&1; then
  echo "missing dependency: mke2fs" >&2
  exit 1
fi

if ! command -v debugfs >/dev/null 2>&1; then
  echo "missing dependency: debugfs" >&2
  exit 1
fi

if [[ ! -f "$PAYLOAD_DIR/hello.txt" || ! -f "$PAYLOAD_DIR/demo/note.txt" ]]; then
  echo "payload files are incomplete under $PAYLOAD_DIR" >&2
  exit 1
fi

rm -f "$IMAGE_PATH"
BLOCK_SIZE="${EXT2_BLOCK_SIZE:-1024}"
IMAGE_KIB="${EXT2_IMAGE_KIB:-512}"
case "$BLOCK_SIZE" in
  1024|2048|4096) ;;
  *)
    echo "unsupported EXT2_BLOCK_SIZE=$BLOCK_SIZE, expected 1024, 2048, or 4096" >&2
    exit 1
    ;;
esac
dd if=/dev/zero of="$IMAGE_PATH" bs=1K count="$IMAGE_KIB" status=none
mke2fs -q -F -t ext2 -b "$BLOCK_SIZE" -I 128 -N 64 "$IMAGE_PATH"

debugfs -w -R "write $PAYLOAD_DIR/hello.txt /hello.txt" "$IMAGE_PATH" >/dev/null 2>&1
debugfs -w -R "mkdir /demo" "$IMAGE_PATH" >/dev/null 2>&1
debugfs -w -R "write $PAYLOAD_DIR/demo/note.txt /demo/note.txt" "$IMAGE_PATH" >/dev/null 2>&1

RW_FILE="$TMP_DIR/rw.txt"
SEQ_FILE="$TMP_DIR/seq.txt"
: > "$RW_FILE"
: > "$SEQ_FILE"
for i in $(seq 0 31); do
  printf 'rw-file block %02d: abcdefghijklmnopqrstuvwxyz0123456789\n' "$i" >> "$RW_FILE"
done
for i in $(seq 0 95); do
  printf 'seq-file block %02d: the quick brown fox jumps over the lazy dog.\n' "$i" >> "$SEQ_FILE"
done

debugfs -w -R "write $RW_FILE /rw.txt" "$IMAGE_PATH" >/dev/null 2>&1
debugfs -w -R "write $SEQ_FILE /seq.txt" "$IMAGE_PATH" >/dev/null 2>&1

echo "ext2 sample image created at: $IMAGE_PATH"
echo "root directory entries:"
debugfs -R "ls -p /" "$IMAGE_PATH"
