#!/usr/bin/env bash
# Drop the R600 device sources into a QEMU source tree.
# usage: integrate-qemu.sh <qemu-src-dir> <kiloscale-src-dir> [copy|symlink]
set -euo pipefail
Q=$1; S=$2; MODE=${3:-copy}
DEST="$Q/hw/display/r600"
rm -rf "$DEST"
if [ "$MODE" = symlink ]; then
  ln -s "$(realpath "$S")" "$DEST"
else
  cp -r "$S" "$DEST"
  chmod -R u+w "$DEST"
fi
grep -q "subdir('r600')" "$Q/hw/display/meson.build" || \
  printf "\nsubdir('r600')\n" >> "$Q/hw/display/meson.build"
grep -q "^config R600$" "$Q/hw/display/Kconfig" || cat >> "$Q/hw/display/Kconfig" <<'EOF'

config R600
    bool
    default y if PCI_DEVICES
    depends on PCI
EOF
