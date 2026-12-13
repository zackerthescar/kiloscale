/* Headless init + VRAM host-memory import test. SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "r600vk.h"

int main(void)
{
    uint64_t sz = 256ull << 20;
    void *vram = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    r600vk_host_iface h = { .vram = vram, .vram_size = sz };
    r600vk_config cfg = { .device_index = -1 };
    r600vk_info info;
    r600vk *rv;

    if (vram == MAP_FAILED) {
        return 1;
    }
    rv = r600vk_create(&h, &cfg);
    if (!rv) {
        fprintf(stderr, "FAIL: create\n");
        return 1;
    }
    r600vk_get_info(rv, &info);
    printf("device=%s imported=%d addr=%#llx\n", info.device_name, info.vram_imported,
           (unsigned long long)info.vram_device_address);
    int ok = info.vram_imported && info.vram_device_address;
    r600vk_destroy(rv);
    printf(ok ? "PASS\n" : "FAIL: vram not imported\n");
    return ok ? 0 : 1;
}
