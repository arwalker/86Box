/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Chips & Technologies P82C441 + P82A442A VGA emulation
 *          (onboard Dell System 220).
 *
 * Authors: Sarah Walker, <https://pcem-emulator.co.uk/>
 *          Miran Grca, <mgrca8@gmail.com>
 *
 *          Copyright 2008-2020 Sarah Walker.
 *          Copyright 2016-2026 Miran Grca.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include <86box/86box.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/rom.h>
#include <86box/device.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_svga_render.h>
#include <86box/plat_unused.h>
#include "cpu.h"

#define BIOS_DELL220_VGA_PATH "roms/machines/dells220/DELLVIDB.VBI"

typedef struct chips_441_t {
    svga_t  svga;
    rom_t   bios_rom;
    uint8_t ext_f7;
    uint8_t crtc_ext[16]; /* CRTC extended registers 0xF0-0xFF */
    int     mode_y_fix;
} chips_441_t;

static video_timings_t timing_chips_441 = {
    .type    = VIDEO_ISA,
    .write_b = 6,
    .write_w = 8,
    .write_l = 16,
    .read_b  = 6,
    .read_w  = 8,
    .read_l  = 16
};

static void
chips_441_recalctimings(svga_t *svga)
{
    const chips_441_t *dev      = (const chips_441_t *) svga->priv;
    const int          graphics = (svga->gdcreg[6] & 1) || (svga->attrregs[0x10] & 1);

    /*
     * The P82C441 CRTC retains the EGA / 82C435 counter architecture:
     *  - Horizontal Total is CR00 + 2 (not IBM VGA's CR00 + 5).
     *  - Horizontal Blanking End is a 5-bit comparator in CR03[4:0] (CR05 bit 7
     *    is not hblank_end bit 5). In 40-column dot-divided modes (SR01 bit 3),
     *    the VPT programs undivided LSBs in CR03, so bypass hblank_sub shifting.
     *  - Vertical counters are 9-bit (CR07 bits 5-7 are not 10th-bit overflow
     *    bits; Mode 12h clamps CR06=0xFF, CR07=0x1F to 511) with CR06 + 1 total.
     */
    svga->htotal          = svga->crtc[0] + 2;
    svga->hblank_end_val  = svga->crtc[3] & 0x1f;
    svga->hblank_end_mask = 0x0000001f;
    svga->hoverride       = !!(svga->seqregs[1] & 0x08);

    svga->vtotal      = (svga->crtc[6] | ((svga->crtc[7] & 0x01) << 8)) + 1;
    svga->dispend     = (svga->crtc[0x12] | ((svga->crtc[7] & 0x02) << 7)) + 1;
    svga->vsyncstart  = (svga->crtc[0x10] | ((svga->crtc[7] & 0x04) << 6)) + 1;
    svga->split       = (svga->crtc[0x18] | ((svga->crtc[7] & 0x10) << 4)) + 1;
    svga->vblankstart = (svga->crtc[0x15] | ((svga->crtc[7] & 0x08) << 5)) + 1;

    /*
     * On the first-generation 82C441, Mode 13h sets GDC Mode (3CE/05h) to 0x30
     * rather than IBM's 0x40 and enables 256-color scanout via extended GDC
     * register 3CE/F7h = 0xFF (0x20 in planar/text modes). Unless overridden by
     * the Mode Y compatibility option, 3CE/F7h bit 7 also locks CRTC scanout in
     * doubleword addressing regardless of CR14/CR17, reproducing the hardware's
     * 4x4 tiled rendering in unchained Mode Y titles such as Wolfenstein 3D.
     */
    svga->force_shifter_bypass = !!(dev->ext_f7 & 0x80);
    svga->force_dword_mode     = (dev->ext_f7 & 0x80) ? !dev->mode_y_fix : 0;

    if ((dev->ext_f7 & 0x80) && (svga->crtc[0x17] & 0x80) && svga->attr_palette_enable && graphics) {
        svga->map8 = svga->pallook;
        if (svga->lowres || (svga->seqregs[1] & 8))
            svga->render = svga_render_8bpp_lowres;
        else
            svga->render = svga_render_8bpp_highres;
    }

    svga_recalc_remap_func(svga);
}

static void
chips_441_out(uint16_t addr, uint8_t val, void *priv)
{
    chips_441_t *dev  = (chips_441_t *) priv;
    svga_t      *svga = &dev->svga;
    uint8_t      old;

    if ((((addr & 0xfff0) == 0x3d0) || ((addr & 0xfff0) == 0x3b0)) && !(svga->miscout & 1))
        addr ^= 0x60;

    switch (addr) {
        case 0x3ce:
            svga->gdcaddr = val;
            return;

        case 0x3cf:
            if (svga->gdcaddr == 0xf7) {
                old         = dev->ext_f7;
                dev->ext_f7 = val;
                if ((old ^ val) & 0x80) {
                    svga->chain2_read = (val & 0x80) ? 0 : (svga->gdcreg[5] & 0x10);
                    svga->fullchange  = svga->monitor->mon_changeframecount;
                    svga_recalctimings(svga);
                }
                return;
            }
            if (svga->gdcaddr > 0x08)
                return;
            break;

        case 0x3d4:
            svga->crtcreg = val;
            return;

        case 0x3d5:
            if (svga->crtcreg >= 0xf0) {
                /*
                 * 0xF7-0xF8 are read-only NMI trap status; 0xF9-0xFF are
                 * control and NMI-vector scratchpad registers (0xFA-0xFD).
                 */
                if (svga->crtcreg >= 0xf9)
                    dev->crtc_ext[svga->crtcreg & 0x0f] = val;
                return;
            }
            if (svga->crtcreg >= 0x20)
                return;
            if ((svga->crtcreg < 7) && (svga->crtc[0x11] & 0x80))
                return;
            if ((svga->crtcreg == 7) && (svga->crtc[0x11] & 0x80))
                val = (svga->crtc[7] & ~0x10) | (val & 0x10);

            old                       = svga->crtc[svga->crtcreg];
            svga->crtc[svga->crtcreg] = val;
            if (old != val) {
                if ((svga->crtcreg < 0x0e) || (svga->crtcreg > 0x10)) {
                    if ((svga->crtcreg == 0x0c) || (svga->crtcreg == 0x0d)) {
                        svga->fullchange    = 3;
                        svga->memaddr_latch = ((svga->crtc[0x0c] << 8) | svga->crtc[0x0d]) + ((svga->crtc[8] & 0x60) >> 5);
                    } else {
                        svga->fullchange = svga->monitor->mon_changeframecount;
                        svga_recalctimings(svga);
                    }
                }
            }
            return;

        default:
            break;
    }

    svga_out(addr, val, svga);

    if ((addr == 0x3cf) && ((svga->gdcaddr & 0x0f) == 5) && (dev->ext_f7 & 0x80))
        svga->chain2_read = 0;
}

static uint8_t
chips_441_in(uint16_t addr, void *priv)
{
    chips_441_t *dev  = (chips_441_t *) priv;
    svga_t      *svga = &dev->svga;
    uint8_t      ret  = 0xff;

    if ((((addr & 0xfff0) == 0x3d0) || ((addr & 0xfff0) == 0x3b0)) && !(svga->miscout & 1))
        addr ^= 0x60;

    switch (addr) {
        case 0x3ce:
            ret = svga->gdcaddr;
            break;

        case 0x3cf:
            if (svga->gdcaddr == 0xf7)
                ret = dev->ext_f7;
            else
                ret = svga_in(addr, svga);
            break;

        case 0x3d4:
            ret = svga->crtcreg;
            break;

        case 0x3d5:
            if (svga->crtcreg >= 0xf7) {
                if (svga->crtcreg <= 0xf8)
                    ret = 0x00; /* No NMI emulation trap pending */
                else
                    ret = dev->crtc_ext[svga->crtcreg & 0x0f];
            } else if (svga->crtcreg < 0x20) {
                /*
                 * INT 10h AH=1Ch clears CRTC F9h bit 7 temporarily to read back
                 * Feature Control / Seq state via CR0Eh and Misc Output via CR0Fh.
                 */
                if ((svga->crtcreg == 0x0e) && !(dev->crtc_ext[0x09] & 0x80))
                    ret = svga->seqregs[0x04];
                else if ((svga->crtcreg == 0x0f) && !(dev->crtc_ext[0x09] & 0x80))
                    ret = svga->miscout;
                else
                    ret = svga->crtc[svga->crtcreg];
            } else if (svga->crtcreg == 0x22)
                ret = svga->latch.b[svga->gdcreg[0x04] & 0x03];
            else if (svga->crtcreg == 0x24)
                ret = (svga->attrff & 0x01) | ((svga->attraddr & 0x1f) << 3);
            break;

        default:
            ret = svga_in(addr, svga);
            break;
    }

    return ret;
}

static void *
chips_441_dell220_init(const device_t *info)
{
    chips_441_t           *dev      = calloc(1, sizeof(chips_441_t));
    const chips_441_rom_t *rom_info = (const chips_441_rom_t *) device_get_common_priv();
    const uint32_t         rom_flags = MEM_MAPPING_EXTERNAL | MEM_MAPPING_ROM | MEM_MAPPING_ROMCS;

    dev->mode_y_fix     = device_get_config_int("mode_y_fix");
    dev->ext_f7         = 0x20;
    dev->crtc_ext[0x09] = 0x80;
    dev->crtc_ext[0x0f] = 0xc0;

    /*
     * On the Dell System 220, the 32 KB onboard VGA BIOS resides at E0000-E7FFF
     * inside the lower half of the 27C512 system EPROM pair (20730/20731) and is
     * gated by the NEAT 82C212 RB1_ROME0 chip-select bit (MEM_READ_ROMCS).
     */
    if ((rom_info != NULL) && rom_info->interleaved)
        rom_init_interleaved(&dev->bios_rom, rom_info->fn0, rom_info->fn1,
                             0x0e0000, 0x8000, 0x7fff, 0x0000, rom_flags);
    else
        rom_init(&dev->bios_rom,
                 ((rom_info != NULL) && (rom_info->fn0 != NULL)) ? rom_info->fn0 : BIOS_DELL220_VGA_PATH,
                 0x0e0000, 0x8000, 0x7fff, 0x0000, rom_flags);

    video_inform_card(&dev->svga.timing, &timing_chips_441, VIDEO_FLAG_TYPE_SPECIAL, video_monitor_pending);

    svga_init(info, &dev->svga, dev, 1 << 18, /* 256 KB VRAM */
              chips_441_recalctimings,
              chips_441_in, chips_441_out,
              NULL,
              NULL);

    dev->svga.bpp         = 8;
    dev->svga.miscout     = 0;
    dev->svga.vga_enabled = 1;

    io_sethandler(0x03c0, 0x0020, chips_441_in, NULL, NULL, chips_441_out, NULL, NULL, dev);
    io_sethandler(0x03a0, 0x0020, chips_441_in, NULL, NULL, chips_441_out, NULL, NULL, dev);

    return dev;
}

static void
chips_441_close(void *priv)
{
    chips_441_t *dev = (chips_441_t *) priv;

    if (dev->bios_rom.rom != NULL) {
        mem_mapping_disable(&dev->bios_rom.mapping);
        free(dev->bios_rom.rom);
        dev->bios_rom.rom = NULL;
    }

    svga_close(&dev->svga);

    free(dev);
}

static void
chips_441_speed_changed(void *priv)
{
    chips_441_t *dev = (chips_441_t *) priv;

    svga_recalctimings(&dev->svga);
}

static void
chips_441_force_redraw(void *priv)
{
    chips_441_t *dev = (chips_441_t *) priv;

    dev->svga.fullchange = dev->svga.monitor->mon_changeframecount;
}

// clang-format off
static const device_config_t chips_82c441_dell220_config[] = {
    {
        .name           = "mode_y_fix",
        .description    = "Mode Y compatibility fix (disable doubleword scanout lock)",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t chips_82c441_dell220_device = {
    .name          = "Chips & Technologies 82C441 (Dell System 220)",
    .internal_name = "chips_82c441_dell220",
    .flags         = DEVICE_ISA16 | DEVICE_ONBOARD,
    .local         = 0,
    .init          = chips_441_dell220_init,
    .close         = chips_441_close,
    .reset         = NULL,
    .available     = NULL,
    .speed_changed = chips_441_speed_changed,
    .force_redraw  = chips_441_force_redraw,
    .config        = chips_82c441_dell220_config
};
