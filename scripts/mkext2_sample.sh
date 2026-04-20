#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PAYLOAD_DIR="$ROOT_DIR/tests/ext2/payload"
IMAGE_PATH="${1:-$ROOT_DIR/tests/ext2/sample.ext2}"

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
dd if=/dev/zero of="$IMAGE_PATH" bs=1K count=256 status=none
mke2fs -q -F -t ext2 -b 1024 -I 128 -N 32 "$IMAGE_PATH"

debugfs -w -R "write $PAYLOAD_DIR/hello.txt /hello.txt" "$IMAGE_PATH" >/dev/null 2>&1
debugfs -w -R "mkdir /demo" "$IMAGE_PATH" >/dev/null 2>&1
debugfs -w -R "write $PAYLOAD_DIR/demo/note.txt /demo/note.txt" "$IMAGE_PATH" >/dev/null 2>&1

echo "ext2 sample image created at: $IMAGE_PATH"
echo "root directory entries:"
debugfs -R "ls -p /" "$IMAGE_PATH"
