/* Shared definitions usable from both QEMU-side and QEMU-independent code. */
#ifndef R600_COMMON_H
#define R600_COMMON_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum r600_chip {
    R600_CHIP_R600,
    R600_CHIP_RV610,
    R600_CHIP_RV630,
    R600_CHIP_RV670,
    R600_CHIP_RV620,
    R600_CHIP_RV635,
    R600_CHIP_RS780,
    R600_CHIP_RV770,
    R600_CHIP_RV730,
    R600_CHIP_RV710,
} r600_chip;

#endif
