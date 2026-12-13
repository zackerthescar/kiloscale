/*
 * KiloScale: UEFI Graphics Output Protocol driver for the emulated R600
 * (RV630 HD 2600 XT and relatives).  Packaged as an EFI image in the PCI
 * option ROM behind the legacy AtomBIOS image (see mkrom.py).
 *
 * Built against gnu-efi, no libefi: only EFI core services are used.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <efi.h>
#include <efipciio.h>

#define EFIAPI_ EFIAPI

/* registers (see src/common/r600d.h) */
#define MC_VM_FB_LOCATION       0x2180
#define D1VGA_CONTROL           0x0330
#define D1CRTC_H_TOTAL          0x6000
#define D1CRTC_H_BLANK_START_END 0x6004
#define D1CRTC_H_SYNC_A         0x6008
#define D1CRTC_H_SYNC_A_CNTL    0x600c
#define D1CRTC_V_TOTAL          0x6020
#define D1CRTC_V_BLANK_START_END 0x6024
#define D1CRTC_V_SYNC_A         0x6028
#define D1CRTC_V_SYNC_A_CNTL    0x602c
#define D1CRTC_CONTROL          0x6080
#define D1CRTC_BLANK_CONTROL    0x6084
#define DC_CRTC_MASTER_EN       0x60f8
#define D1GRPH_ENABLE           0x6100
#define D1GRPH_CONTROL          0x6104
#define D1GRPH_PRIMARY_ADDR     0x6110
#define D1GRPH_SECONDARY_ADDR   0x6118
#define D1GRPH_PITCH            0x6120
#define D1GRPH_OFFSET_X         0x6124
#define D1GRPH_OFFSET_Y         0x6128
#define D1GRPH_X_START          0x612c
#define D1GRPH_Y_START          0x6130
#define D1GRPH_X_END            0x6134
#define D1GRPH_Y_END            0x6138
#define D1GRPH_UPDATE           0x6144
#define D1MODE_DATA_FORMAT      0x6528
#define D1MODE_DESKTOP_HEIGHT   0x652c
#define D1MODE_VIEWPORT_START   0x6580
#define D1MODE_VIEWPORT_SIZE    0x6584
#define D1SCL_SCALER_ENABLE     0x6590

#define MMIO_BAR 2
#define FB_BAR   0

typedef struct { UINT32 w, h; } ModeDef;
typedef struct {
    UINT32 w, h;
    UINT32 htot, hs, hsw, vtot, vs, vsw;    /* totals, sync start (from 0), sync width */
} Timing;
/* mode 0 is the boot default */
static const ModeDef modes[] = {
    { 1024, 768 }, { 800, 600 }, { 1280, 800 }, { 1280, 1024 },
    { 1920, 1080 }, { 1280, 720 }, { 1440, 900 }, { 1680, 1050 },
    { 640, 480 },
};
#define NMODES (sizeof(modes) / sizeof(modes[0]))

typedef struct {
    UINT32 magic;
    EFI_GRAPHICS_OUTPUT_PROTOCOL gop;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE gopmode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info;
    EFI_PCI_IO_PROTOCOL *pci;
    EFI_HANDLE handle;
    UINT8 *fb;
    UINT64 fb_phys, fb_size, mc_base;
    UINT32 nmodes;
    Timing mode[NMODES + 1];
} R600Gop;
#define R600GOP_MAGIC 0x504f4752

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;
static EFI_GUID guid_pci = EFI_PCI_IO_PROTOCOL_GUID;
static EFI_GUID guid_gop = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static EFI_GUID guid_db = EFI_DRIVER_BINDING_PROTOCOL_GUID;

/* OVMF debug console (-debugcon file:... -global isa-debugcon.iobase=0x402) */
static void dbg(const char *s)
{
    while (*s) {
        __asm__ volatile("outb %0, %1" : : "a"(*s), "Nd"((UINT16)0x402));
        s++;
    }
}

static void dbg_hex(const char *tag, UINT64 v)
{
    char b[19] = "0x";
    int i;

    for (i = 0; i < 16; i++) {
        UINT32 n = (v >> (60 - 4 * i)) & 0xf;
        b[2 + i] = n < 10 ? '0' + n : 'a' + n - 10;
    }
    b[18] = 0;
    dbg("r600gop: ");
    dbg(tag);
    dbg(" ");
    dbg(b);
    dbg("\n");
}

static UINT32 rd(R600Gop *g, UINT32 off)
{
    UINT32 v = 0;

    g->pci->Mem.Read(g->pci, EfiPciIoWidthUint32, MMIO_BAR, off, 1, &v);
    return v;
}

static void wr(R600Gop *g, UINT32 off, UINT32 v)
{
    g->pci->Mem.Write(g->pci, EfiPciIoWidthUint32, MMIO_BAR, off, 1, &v);
}

static UINT32 pitch_for(UINT32 w)
{
    return (w + 63) & ~63u;
}

/* ---- mode set ---------------------------------------------------------- */

static void program_mode(R600Gop *g, const Timing *t)
{
    UINT32 w = t->w, h = t->h;
    UINT32 pitch = pitch_for(w);
    UINT32 htot = t->htot, vtot = t->vtot;
    UINT32 hs = t->hs, vs = t->vs;
    UINT32 fbloc = rd(g, MC_VM_FB_LOCATION);
    UINT64 addr;

    g->mc_base = (UINT64)(fbloc & 0xffff) << 24;
    addr = g->mc_base;

    /* blank, stop scanout, kill VGA */
    wr(g, D1CRTC_BLANK_CONTROL, 1u << 8);
    wr(g, D1GRPH_ENABLE, 0);
    wr(g, D1VGA_CONTROL, 0);
    wr(g, DC_CRTC_MASTER_EN, 1);

    wr(g, D1CRTC_H_TOTAL, htot - 1);
    wr(g, D1CRTC_H_BLANK_START_END, (w) | ((htot - 1) << 16));
    wr(g, D1CRTC_H_SYNC_A, (hs) | ((hs + t->hsw) << 16));
    wr(g, D1CRTC_H_SYNC_A_CNTL, 0);
    wr(g, D1CRTC_V_TOTAL, vtot - 1);
    wr(g, D1CRTC_V_BLANK_START_END, (h) | ((vtot - 1) << 16));
    wr(g, D1CRTC_V_SYNC_A, (vs) | ((vs + t->vsw) << 16));
    wr(g, D1CRTC_V_SYNC_A_CNTL, 0);

    wr(g, D1GRPH_CONTROL, 2);              /* 32bpp ARGB8888, linear */
    wr(g, D1GRPH_PRIMARY_ADDR, (UINT32)addr);
    wr(g, D1GRPH_SECONDARY_ADDR, (UINT32)addr);
    wr(g, D1GRPH_PITCH, pitch);
    wr(g, D1GRPH_OFFSET_X, 0);
    wr(g, D1GRPH_OFFSET_Y, 0);
    wr(g, D1GRPH_X_START, 0);
    wr(g, D1GRPH_Y_START, 0);
    wr(g, D1GRPH_X_END, w);
    wr(g, D1GRPH_Y_END, h);
    wr(g, D1MODE_DATA_FORMAT, 0);
    wr(g, D1MODE_DESKTOP_HEIGHT, h);
    wr(g, D1MODE_VIEWPORT_START, 0);
    wr(g, D1MODE_VIEWPORT_SIZE, (w << 16) | h);
    wr(g, D1SCL_SCALER_ENABLE, 0);
    wr(g, D1GRPH_UPDATE, 0);
    wr(g, D1GRPH_ENABLE, 1);
    wr(g, D1CRTC_CONTROL, rd(g, D1CRTC_CONTROL) | 1);
    wr(g, D1CRTC_BLANK_CONTROL, 0);
}

static EFI_STATUS EFIAPI gop_query_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *this,
                                        UINT32 n, UINTN *size,
                                        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info)
{
    R600Gop *g = (R600Gop *)((UINT8 *)this - __builtin_offsetof(R600Gop, gop));
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *i;
    EFI_STATUS st;

    if (!info || !size || n >= g->nmodes) {
        return EFI_INVALID_PARAMETER;
    }
    st = BS->AllocatePool(EfiBootServicesData, sizeof(*i), (VOID **)&i);
    if (EFI_ERROR(st)) {
        return st;
    }
    i->Version = 0;
    i->HorizontalResolution = g->mode[n].w;
    i->VerticalResolution = g->mode[n].h;
    i->PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
    i->PixelInformation.RedMask = 0;
    i->PixelInformation.GreenMask = 0;
    i->PixelInformation.BlueMask = 0;
    i->PixelInformation.ReservedMask = 0;
    i->PixelsPerScanLine = pitch_for(i->HorizontalResolution);
    *size = sizeof(*i);
    *info = i;
    return EFI_SUCCESS;
}

static void fill(UINT8 *fb, UINT32 pitch, UINT32 x, UINT32 y, UINT32 w, UINT32 h,
                 UINT32 px)
{
    for (UINT32 j = 0; j < h; j++) {
        volatile UINT32 *p = (volatile UINT32 *)fb + (UINTN)(y + j) * pitch + x;

        for (UINT32 i = 0; i < w; i++) {
            p[i] = px;
        }
    }
}

static EFI_STATUS EFIAPI gop_set_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *this, UINT32 n)
{
    R600Gop *g = (R600Gop *)((UINT8 *)this - __builtin_offsetof(R600Gop, gop));
    UINT32 w, h;

    if (n >= g->nmodes) {
        return EFI_UNSUPPORTED;
    }
    w = g->mode[n].w;
    h = g->mode[n].h;
    program_mode(g, &g->mode[n]);
    g->gopmode.Mode = n;
    g->info.HorizontalResolution = w;
    g->info.VerticalResolution = h;
    g->info.PixelsPerScanLine = pitch_for(w);
    g->gopmode.FrameBufferSize = (UINTN)pitch_for(w) * h * 4;
    fill(g->fb, pitch_for(w), 0, 0, pitch_for(w), h, 0);   /* clear (incl. padding) */
    dbg_hex("SetMode", n);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI gop_blt(EFI_GRAPHICS_OUTPUT_PROTOCOL *this,
                                 EFI_GRAPHICS_OUTPUT_BLT_PIXEL *buf,
                                 EFI_GRAPHICS_OUTPUT_BLT_OPERATION op,
                                 UINTN sx, UINTN sy, UINTN dx, UINTN dy,
                                 UINTN w, UINTN h, UINTN delta)
{
    R600Gop *g = (R600Gop *)((UINT8 *)this - __builtin_offsetof(R600Gop, gop));
    UINT32 sw = g->info.HorizontalResolution, sh = g->info.VerticalResolution;
    UINT32 pitch = g->info.PixelsPerScanLine;
    volatile UINT32 *fb = (volatile UINT32 *)g->fb;

    if (op >= EfiGraphicsOutputBltOperationMax) {
        return EFI_INVALID_PARAMETER;
    }
    if (!w || !h) {
        return EFI_SUCCESS;
    }
    switch (op) {
    case EfiBltVideoFill:
        if (!buf || dx + w > sw || dy + h > sh) {
            return EFI_INVALID_PARAMETER;
        }
        fill(g->fb, pitch, dx, dy, w, h, *(UINT32 *)buf);
        return EFI_SUCCESS;
    case EfiBltVideoToBltBuffer:
        if (!buf || sx + w > sw || sy + h > sh) {
            return EFI_INVALID_PARAMETER;
        }
        if (!delta) {
            delta = w * 4;
        }
        for (UINTN j = 0; j < h; j++) {
            UINT32 *d = (UINT32 *)((UINT8 *)buf + (dy + j) * delta) + dx;

            for (UINTN i = 0; i < w; i++) {
                d[i] = fb[(sy + j) * pitch + sx + i];
            }
        }
        return EFI_SUCCESS;
    case EfiBltBufferToVideo:
        if (!buf || dx + w > sw || dy + h > sh) {
            return EFI_INVALID_PARAMETER;
        }
        if (!delta) {
            delta = w * 4;
        }
        for (UINTN j = 0; j < h; j++) {
            const UINT32 *s = (const UINT32 *)((UINT8 *)buf + (sy + j) * delta) + sx;

            for (UINTN i = 0; i < w; i++) {
                fb[(dy + j) * pitch + dx + i] = s[i];
            }
        }
        return EFI_SUCCESS;
    case EfiBltVideoToVideo:
        if (sx + w > sw || sy + h > sh || dx + w > sw || dy + h > sh) {
            return EFI_INVALID_PARAMETER;
        }
        if (dy > sy || (dy == sy && dx > sx)) {     /* copy backwards */
            for (UINTN j = h; j-- > 0;) {
                for (UINTN i = w; i-- > 0;) {
                    fb[(dy + j) * pitch + dx + i] = fb[(sy + j) * pitch + sx + i];
                }
            }
        } else {
            for (UINTN j = 0; j < h; j++) {
                for (UINTN i = 0; i < w; i++) {
                    fb[(dy + j) * pitch + dx + i] = fb[(sy + j) * pitch + sx + i];
                }
            }
        }
        return EFI_SUCCESS;
    default:
        return EFI_INVALID_PARAMETER;
    }
}

/* ---- EDID over GPIO-bitbanged DDC ------------------------------------------ */

static const UINT32 ddc_base[4] = { 0x7e40, 0x7e50, 0x7e60, 0x7e00 };

static void ddc_set(R600Gop *g, UINT32 base, int scl, int sda)
{
    /* EN bit pulls the line low; releasing it lets it float high */
    wr(g, base + 8, (scl ? 0 : 1u) | (sda ? 0 : 1u << 8));
    BS->Stall(2);
}

static int ddc_sda(R600Gop *g, UINT32 base)
{
    return (rd(g, base + 0xc) >> 8) & 1;
}

static void ddc_start(R600Gop *g, UINT32 b)
{
    ddc_set(g, b, 1, 1);
    ddc_set(g, b, 1, 0);
    ddc_set(g, b, 0, 0);
}

static void ddc_stop(R600Gop *g, UINT32 b)
{
    ddc_set(g, b, 0, 0);
    ddc_set(g, b, 1, 0);
    ddc_set(g, b, 1, 1);
}

static int ddc_put(R600Gop *g, UINT32 b, UINT8 v)       /* returns ACK */
{
    int ack;

    for (int i = 7; i >= 0; i--) {
        ddc_set(g, b, 0, (v >> i) & 1);
        ddc_set(g, b, 1, (v >> i) & 1);
        ddc_set(g, b, 0, (v >> i) & 1);
    }
    ddc_set(g, b, 0, 1);
    ddc_set(g, b, 1, 1);
    ack = !ddc_sda(g, b);
    ddc_set(g, b, 0, 1);
    return ack;
}

static UINT8 ddc_get(R600Gop *g, UINT32 b, int ack)
{
    UINT8 v = 0;

    for (int i = 0; i < 8; i++) {
        ddc_set(g, b, 0, 1);
        ddc_set(g, b, 1, 1);
        v = (v << 1) | ddc_sda(g, b);
        ddc_set(g, b, 0, 1);
    }
    ddc_set(g, b, 0, !ack);
    ddc_set(g, b, 1, !ack);
    ddc_set(g, b, 0, 1);
    return v;
}

static BOOLEAN read_edid_line(R600Gop *g, UINT32 b, UINT8 *edid)
{
    BOOLEAN ok = FALSE;
    UINT8 sum = 0;

    wr(g, b + 0, 0x101);        /* MASK: CPU owns the pins */
    wr(g, b + 4, 0);
    ddc_start(g, b);
    if (ddc_put(g, b, 0xa0) && ddc_put(g, b, 0)) {
        ddc_start(g, b);
        if (ddc_put(g, b, 0xa1)) {
            for (int i = 0; i < 128; i++) {
                edid[i] = ddc_get(g, b, i != 127);
                sum += edid[i];
            }
            ok = sum == 0 && edid[0] == 0 && edid[1] == 0xff && edid[7] == 0;
        }
    }
    ddc_stop(g, b);
    ddc_set(g, b, 1, 1);
    wr(g, b + 0, 0);
    return ok;
}

static BOOLEAN read_edid_pref(R600Gop *g, Timing *t)
{
    UINT8 e[128];

    for (int line = 0; line < 4; line++) {
        if (read_edid_line(g, ddc_base[line], e)) {
            UINT32 pclk = e[54] | (e[55] << 8);
            UINT32 hb, vb, hso, hsw, vso, vsw;

            if (!pclk) {
                continue;
            }
            t->w = e[56] | ((e[58] & 0xf0) << 4);
            t->h = e[59] | ((e[61] & 0xf0) << 4);
            hb = e[57] | ((e[58] & 0x0f) << 8);
            vb = e[60] | ((e[61] & 0x0f) << 8);
            hso = e[62] | ((e[65] & 0xc0) << 2);
            hsw = e[63] | ((e[65] & 0x30) << 4);
            vso = (e[64] >> 4) | ((e[65] & 0x0c) << 2);
            vsw = (e[64] & 0xf) | ((e[65] & 0x03) << 4);
            t->htot = t->w + hb;
            t->hs = t->w + hso;
            t->hsw = hsw;
            t->vtot = t->h + vb;
            t->vs = t->h + vso;
            t->vsw = vsw;
            dbg_hex("EDID line", line);
            dbg_hex("EDID pref w", t->w);
            dbg_hex("EDID pref h", t->h);
            return t->w >= 640 && t->h >= 480 && t->w <= 4096 && t->h <= 4096;
        }
    }
    dbg("r600gop: no EDID\n");
    return FALSE;
}

/* ---- driver binding ------------------------------------------------------ */

static BOOLEAN device_ok(EFI_PCI_IO_PROTOCOL *pci)
{
    UINT16 id[2];
    UINT8 cls[3];

    if (EFI_ERROR(pci->Pci.Read(pci, EfiPciIoWidthUint16, 0, 2, id))) {
        return FALSE;
    }
    if (id[0] != 0x1002) {
        return FALSE;
    }
    /* R600 family: HD 2000/3000/4000: 0x94xx, 0x95xx, 0x96xx, 0x97xx, 0x98xx */
    if ((id[1] & 0xff00) < 0x9400 || (id[1] & 0xff00) > 0x9800) {
        return FALSE;
    }
    if (EFI_ERROR(pci->Pci.Read(pci, EfiPciIoWidthUint8, 9, 3, cls))) {
        return FALSE;
    }
    return cls[2] == 0x03;      /* display controller */
}

static EFI_STATUS EFIAPI db_supported(EFI_DRIVER_BINDING_PROTOCOL *this,
                                      EFI_HANDLE ctl, EFI_DEVICE_PATH_PROTOCOL *rem)
{
    EFI_PCI_IO_PROTOCOL *pci;
    EFI_STATUS st;
    BOOLEAN ok;

    st = BS->OpenProtocol(ctl, &guid_pci, (VOID **)&pci, this->DriverBindingHandle,
                          ctl, EFI_OPEN_PROTOCOL_BY_DRIVER);
    if (EFI_ERROR(st)) {
        return st;
    }
    ok = device_ok(pci);
    BS->CloseProtocol(ctl, &guid_pci, this->DriverBindingHandle, ctl);
    return ok ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

static EFI_STATUS bar_range(EFI_PCI_IO_PROTOCOL *pci, UINT8 bar, UINT64 *base,
                            UINT64 *len)
{
    VOID *res = NULL;
    UINT8 *p;
    EFI_STATUS st;

    st = pci->GetBarAttributes(pci, bar, NULL, &res);
    if (EFI_ERROR(st) || !res) {
        return EFI_NOT_FOUND;
    }
    p = res;
    st = EFI_NOT_FOUND;
    if (p[0] == 0x8a) {            /* QWORD address space descriptor */
        *base = *(UINT64 *)(p + 14);
        *len = *(UINT64 *)(p + 38);
        st = EFI_SUCCESS;
    }
    BS->FreePool(res);
    return st;
}

static EFI_STATUS EFIAPI db_start(EFI_DRIVER_BINDING_PROTOCOL *this,
                                  EFI_HANDLE ctl, EFI_DEVICE_PATH_PROTOCOL *rem)
{
    EFI_PCI_IO_PROTOCOL *pci;
    R600Gop *g;
    UINT64 attrs = 0, vram_len = 0;
    EFI_STATUS st;

    st = BS->OpenProtocol(ctl, &guid_pci, (VOID **)&pci, this->DriverBindingHandle,
                          ctl, EFI_OPEN_PROTOCOL_BY_DRIVER);
    if (EFI_ERROR(st)) {
        return st;
    }
    st = BS->AllocatePool(EfiBootServicesData, sizeof(*g), (VOID **)&g);
    if (EFI_ERROR(st)) {
        goto close;
    }
    BS->SetMem(g, sizeof(*g), 0);
    g->magic = R600GOP_MAGIC;
    g->pci = pci;
    g->handle = ctl;

    pci->Attributes(pci, EfiPciIoAttributeOperationSupported, 0, &attrs);
    st = pci->Attributes(pci, EfiPciIoAttributeOperationEnable,
                         EFI_PCI_IO_ATTRIBUTE_MEMORY | EFI_PCI_IO_ATTRIBUTE_IO, NULL);
    if (EFI_ERROR(st)) {
        goto free;
    }
    st = bar_range(pci, FB_BAR, &g->fb_phys, &vram_len);
    if (EFI_ERROR(st) || !g->fb_phys) {
        dbg("r600gop: no VRAM BAR\n");
        goto free;
    }
    g->fb_size = vram_len;
    g->fb = (UINT8 *)(UINTN)g->fb_phys;
    dbg_hex("VRAM bar", g->fb_phys);
    dbg_hex("VRAM len", vram_len);

    {
        Timing pref;
        BOOLEAN have = read_edid_pref(g, &pref);

        if (have && (UINT64)pitch_for(pref.w) * pref.h * 4 <= vram_len) {
            g->mode[g->nmodes++] = pref;
        }
        for (UINT32 i = 0; i < NMODES; i++) {
            UINT64 need = (UINT64)pitch_for(modes[i].w) * modes[i].h * 4;
            BOOLEAN dup = FALSE;

            for (UINT32 k = 0; k < g->nmodes; k++) {
                dup |= g->mode[k].w == modes[i].w && g->mode[k].h == modes[i].h;
            }
            if (need <= vram_len && !dup) {
                Timing *t = &g->mode[g->nmodes++];

                t->w = modes[i].w;
                t->h = modes[i].h;
                t->htot = t->w + 160;
                t->hs = t->w + 48;
                t->hsw = 32;
                t->vtot = t->h + 45;
                t->vs = t->h + 3;
                t->vsw = 5;
            }
        }
    }
    g->gop.QueryMode = gop_query_mode;
    g->gop.SetMode = gop_set_mode;
    g->gop.Blt = gop_blt;
    g->gop.Mode = &g->gopmode;
    g->gopmode.MaxMode = g->nmodes;
    g->gopmode.SizeOfInfo = sizeof(g->info);
    g->gopmode.Info = &g->info;
    g->gopmode.FrameBufferBase = g->fb_phys;
    g->info.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;

    gop_set_mode(&g->gop, 0);

    st = BS->InstallProtocolInterface(&ctl, &guid_gop, EFI_NATIVE_INTERFACE, &g->gop);
    if (EFI_ERROR(st)) {
        goto free;
    }
    dbg("r600gop: GOP installed\n");
    return EFI_SUCCESS;
free:
    BS->FreePool(g);
close:
    BS->CloseProtocol(ctl, &guid_pci, this->DriverBindingHandle, ctl);
    return st;
}

static EFI_STATUS EFIAPI db_stop(EFI_DRIVER_BINDING_PROTOCOL *this, EFI_HANDLE ctl,
                                 UINTN nchild, EFI_HANDLE *children)
{
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    R600Gop *g;
    EFI_STATUS st;

    st = BS->OpenProtocol(ctl, &guid_gop, (VOID **)&gop, this->DriverBindingHandle,
                          ctl, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st)) {
        return EFI_SUCCESS;
    }
    g = (R600Gop *)((UINT8 *)gop - __builtin_offsetof(R600Gop, gop));
    st = BS->UninstallProtocolInterface(ctl, &guid_gop, &g->gop);
    if (EFI_ERROR(st)) {
        return st;
    }
    BS->CloseProtocol(ctl, &guid_pci, this->DriverBindingHandle, ctl);
    BS->FreePool(g);
    return EFI_SUCCESS;
}

static EFI_DRIVER_BINDING_PROTOCOL binding = {
    db_supported, db_start, db_stop, 0x10, NULL, NULL,
};

/* gnu-efi crt0 calls this with the SysV ABI */
EFI_STATUS _entry(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    ST = st;
    BS = st->BootServices;
#ifdef NOOP
    return EFI_SUCCESS;
#endif
    binding.ImageHandle = image;
    binding.DriverBindingHandle = image;
    dbg("r600gop: loaded\n");
    return BS->InstallProtocolInterface(&binding.DriverBindingHandle, &guid_db,
                                        EFI_NATIVE_INTERFACE, &binding);
}
