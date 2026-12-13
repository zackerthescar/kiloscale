/* Internal declarations shared by the decoder, disassembler and translator. */
#ifndef R600ISA_INTERNAL_H
#define R600ISA_INTERNAL_H
#include "r600isa.h"

struct r600isa_fetch_info;
const struct r600isa_fetch_info *r600isa_fetch_lookup(bool vtx, unsigned opcode);

#endif
