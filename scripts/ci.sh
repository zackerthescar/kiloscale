#!/usr/bin/env bash
# Full local gate: QEMU build, standalone unit tests (isa/vk), atombios checks, device qtests.
# Run inside `nix develop`.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
fail=0
step() { echo "=== $*"; "$@" || { echo "FAILED: $*"; fail=1; }; }
step bash scripts/qemu-dev.sh
[ -f .build/ci-tests/build.ninja ] || meson setup .build/ci-tests >/dev/null
step ninja -C .build/ci-tests
step meson test -C .build/ci-tests --no-rebuild --print-errorlogs
step python3 tools/atombios/tests/test_tables.py
step python3 tools/atombios/mkatom.py -o .build/r600.rom
step python3 tools/atombios/atomdis.py .build/r600.rom
step bash tests/device/run_all.sh
[ $fail = 0 ] && echo "CI: ALL PASS" || echo "CI: FAILURES"
exit $fail
