#!/bin/sh
# Regenerates r600vk_tile.h from tile.comp (needs glslangValidator + python3).
set -e
cd "$(dirname "$0")"
glslangValidator -V --target-env vulkan1.3 -o /tmp/tile.spv tile.comp
python3 - <<'EOF'
import struct
w=struct.unpack('<%dI'%(len(open('/tmp/tile.spv','rb').read())//4),open('/tmp/tile.spv','rb').read())
out='/* Generated from shaders/tile.comp (glslangValidator -V --target-env vulkan1.3) - do not edit. */\nstatic const uint32_t r600vk_tile_spv[] = {\n'
for i in range(0,len(w),8): out+='    '+', '.join('0x%08x'%x for x in w[i:i+8])+',\n'
open('../r600vk_tile.h','w').write(out+'};\n')
EOF
