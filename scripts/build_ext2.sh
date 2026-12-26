#!/bin/bash
set -euo pipefail

OUT_FILE="${1:-tests/userspace/ext2_blob.h}"
SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1700000000}"
export E2FSPROGS_FAKE_TIME="$SOURCE_DATE_EPOCH"

FS_UUID="00000000-0000-4000-8000-000000000001"
TMP_DIR="$(mktemp -d)"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

for cmd in mke2fs debugfs e2fsck xxd sed touch; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "ERROR: required tool '$cmd' not found in PATH" >&2
        exit 1
    fi
done

IMG="$TMP_DIR/ext2.img"
dd if=/dev/zero of="$IMG" bs=1024 count=1024 status=none

# Check whether mke2fs supports -E hash_seed / lazy_* options cleanly (e2fsprogs >= 1.42).
MKE2FS_EXT_OPTS="hash_seed=${FS_UUID},lazy_itable_init=0,lazy_journal_init=0"
mke2fs -q -F -b 1024 \
    -U "$FS_UUID" \
    -E "$MKE2FS_EXT_OPTS" \
    -O ^ext_attr,^resize_inode,^dir_index,^filetype,^sparse_super,^large_file \
    -I 128 \
    "$IMG" 1024

echo "Hello from EXT2!" > "$TMP_DIR/hello.txt"
echo "Test file" > "$TMP_DIR/test.txt"
echo "Nested file contents" > "$TMP_DIR/nested.txt"
touch -d "@${SOURCE_DATE_EPOCH}" "$TMP_DIR/hello.txt" "$TMP_DIR/test.txt" "$TMP_DIR/nested.txt"

DEBUGFS_CMDS="$TMP_DIR/cmds.txt"
cat > "$DEBUGFS_CMDS" <<EOF
write $TMP_DIR/hello.txt hello.txt
write $TMP_DIR/test.txt test.txt
mkdir dir
cd dir
write $TMP_DIR/nested.txt nested.txt
quit
EOF

DEBUGFS_LOG="$TMP_DIR/debugfs.log"
if ! debugfs -w -f "$DEBUGFS_CMDS" "$IMG" >"$DEBUGFS_LOG" 2>&1; then
    cat "$DEBUGFS_LOG" >&2
    echo "ERROR: debugfs failed to populate ext2 image" >&2
    exit 1
fi
if grep -qE "Ext2 file system|error|Could not|not found|File exists" "$DEBUGFS_LOG"; then
    # Ignore normal debugfs banner/command lines; fail on explicit errors.
    if grep -qE "error|Could not|File not found|File exists|Permission denied|No space" "$DEBUGFS_LOG"; then
        cat "$DEBUGFS_LOG" >&2
        echo "ERROR: debugfs reported an error while populating ext2 image" >&2
        exit 1
    fi
fi

# Verify image integrity before embedding.
if ! e2fsck -fn "$IMG" >/dev/null 2>&1; then
    e2fsck -fn "$IMG" >&2 || true
    echo "ERROR: generated ext2 image failed e2fsck -fn" >&2
    exit 1
fi

OUT_DIR="$(dirname "$OUT_FILE")"
mkdir -p "$OUT_DIR"
TMP_HDR="$(mktemp "$OUT_DIR/.ext2_blob.h.XXXXXX")"
trap 'rm -rf "$TMP_DIR" "$TMP_HDR"' EXIT

(cd "$TMP_DIR" && xxd -i ext2.img) \
    | sed -e 's/^unsigned char /const unsigned char /' \
          -e 's/^unsigned int /const unsigned int /' \
    > "$TMP_HDR"

mv "$TMP_HDR" "$OUT_FILE"
