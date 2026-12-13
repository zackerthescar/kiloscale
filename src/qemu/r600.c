/*
 * KiloScale R600-family GPU (QEMU PCI device). Minimal stub; device owner expands.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qom/object.h"

#define TYPE_R600 "r600"
OBJECT_DECLARE_SIMPLE_TYPE(R600State, R600)

struct R600State {
    PCIDevice parent_obj;
    MemoryRegion vram;
    MemoryRegion mmio;
    uint32_t vram_size_mb;
};

static uint64_t r600_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void r600_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps r600_mmio_ops = {
    .read = r600_mmio_read,
    .write = r600_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void r600_realize(PCIDevice *pdev, Error **errp)
{
    R600State *s = R600(pdev);
    memory_region_init_ram(&s->vram, OBJECT(s), "r600.vram",
                           (uint64_t)s->vram_size_mb << 20, errp);
    memory_region_init_io(&s->mmio, OBJECT(s), &r600_mmio_ops, s, "r600.mmio", 0x10000);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_PREFETCH |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->vram);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64, &s->mmio);
}

static const Property r600_props[] = {
    DEFINE_PROP_UINT32("vram_mb", R600State, vram_size_mb, 256),
};

static void r600_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = r600_realize;
    k->vendor_id = 0x1002;
    k->device_id = 0x9588; /* RV630 Radeon HD 2600 XT */
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    dc->desc = "ATI Radeon HD 2600 (R600 family, KiloScale)";
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, r600_props);
}

static const TypeInfo r600_info = {
    .name = TYPE_R600,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(R600State),
    .class_init = r600_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void r600_register_types(void)
{
    type_register_static(&r600_info);
}
type_init(r600_register_types)
