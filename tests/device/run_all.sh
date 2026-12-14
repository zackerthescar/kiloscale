#!/usr/bin/env bash
# Run all QEMU-based device tests (qtest, no guest OS). Usage: tests/device/run_all.sh [qemu-binary]
# Exit status is non-zero if any test fails.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
export QEMU=${1:-${QEMU:-$root/.build/qemu-build/qemu-system-x86_64}}
rc=0
for t in qtest_device.py qtest_3d.py qtest_state.py; do
    echo "== $t"
    if ! python3 "$here/$t" "$QEMU"; then rc=1; echo "!! $t FAILED"; fi
done
echo "== test_uvd_msg"
if cc -Wall -I"$root/src/vk" -I"$root/src/common" -o "${TMPDIR:-/tmp}/test_uvd_msg" "$here/test_uvd_msg.c" "$root/src/qemu/r600_uvd_msg.c" && "${TMPDIR:-/tmp}/test_uvd_msg" "$here/data"; then :; else rc=1; echo "!! test_uvd_msg FAILED"; fi
exit $rc
