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
exit $rc
