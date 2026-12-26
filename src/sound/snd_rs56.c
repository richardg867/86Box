/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Conexant RS56 and SoftV92 (HSF) PCI softmodem emulation.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/dma.h>
#include <86box/mem.h>
#include <86box/timer.h>
#include <86box/pci.h>
#include <86box/sound.h>
#include <86box/plat_unused.h>
#include <86box/modem/modem_common.h>
#include <86box/modem/modem_daa.h>
#include <86box/modem/modem_ppp.h>
#include <86box/modem/modem_softmodem.h>
#include <86box/modem/modem_sound.h>

/* PCI vendor and device IDs */
#define MODEL_RS56_ROCKWELL 0x127a2013
#define MODEL_RS56          0x14f12013
#define MODEL_SOFTV92       0x14f12f00

/* Registers */
#define REG_DMA_CTRL    0x00
#define REG_INT_STATUS  0x04
#define REG_INT_MASK    0x08
#define REG_TIMER       0x0c
#define REG_EEPROM      0x14
#define REG_GPIO_IN     0x20
#define REG_GPIO_OUT    0x24
#define REG_GPIO_OE     0x28
#define REG_GPIO_INT    0x2c /* SoftV92 only */
#define REG_CODEC0      0x34
#define REG_CODEC1      0x38
#define REG_FIFO_STATUS 0x40 /* also GPIO interrupt status on the SoftV92 */
#define REG_DMA_BASE    0x100 /* 8 per channel: start address, size (bytes), interrupt period (dwords) */
#define REG_DMA_POS     0x180 /* 4 per channel */
#define REG_UART_STATUS 0x210

#define GPIO_HOOK 0x01 /* off-hook to the DAA, active low */
#define GPIO_RING 0x08

#define INT_TIMER 0x00004000
#define INT_RING  0x00080000
#define INT_GPIO  0x08000000 /* SoftV92 only */

/* There are two codec ports, each with a DMA channel for transmit and one for receive,
   which are also bits in the control and interrupt registers. The line is on port 0 of
   the RS56 (where port 1 is for voice), and on port 1 of the SoftV92. */
#define CH_TX(port) ((port) << 1)
#define CH_RX(port) (((port) << 1) | 1)

/* Codec registers are 13 bits wide */
#define CODEC_WRITE   0x2000
#define CODEC_SPEAKER 0x0080 /* register 2 */

#define TIMER_CLOCK (28224000.0 / 512.0)

typedef struct rs56_t {
    uint32_t model;
    uint8_t  pci_regs[256];
    uint8_t  pci_slot;
    uint8_t  irq_state;

    uint8_t  regs[0x400];
    uint16_t codec_regs[2][4];
    uint16_t dma_count[4];
    uint16_t sample[2][2]; /* a dword for each direction */
    uint8_t  sample_phase;
    uint8_t  line_port;

    mem_mapping_t mmio_mapping;
    pc_timer_t    timer;
    modem_daa_t  *daa;
} rs56_t;

#ifdef ENABLE_RS56_LOG
int rs56_do_log = ENABLE_RS56_LOG;

static void
rs56_log(const char *fmt, ...)
{
    va_list ap;

    if (rs56_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define rs56_log(fmt, ...)
#endif

#define REG32(reg) AS_U32(dev->regs[reg])
#define REG16(reg) AS_U16(dev->regs[reg])

static void
rs56_update_irq(rs56_t *dev)
{
    if (REG32(REG_INT_STATUS) & REG32(REG_INT_MASK))
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
    else if (dev->irq_state)
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
}

static void
rs56_dma(rs56_t *dev, int ch, uint16_t *data)
{
    int      regs = REG_DMA_BASE + (ch << 3);
    uint32_t base = REG32(regs) & 0xfffffffc;
    uint32_t pos  = REG32(REG_DMA_POS + (ch << 2));

    if (!(dev->regs[REG_DMA_CTRL] & (1 << ch))) {
        if (!(ch & 1))
            data[0] = data[1] = 0;
        return;
    }

    if (dev->pci_regs[0x04] & 0x04) {
        if (ch & 1)
            dma_bm_write(pos, (uint8_t *) data, 4, 4);
        else
            dma_bm_read(pos, (uint8_t *) data, 4, 4);
    }

    pos += 4;
    if (pos >= (base + (REG16(regs + 4) & 0xfffc)))
        pos = base;
    REG32(REG_DMA_POS + (ch << 2)) = pos;

    if (++dev->dma_count[ch] >= REG16(regs + 6)) {
        dev->dma_count[ch] = 0;
        dev->regs[REG_INT_STATUS] |= 1 << ch;
        rs56_update_irq(dev);
    }
}

static void
rs56_sample(void *priv)
{
    rs56_t  *dev         = (rs56_t *) priv;
    uint16_t silence[2] = { 0 };
    int16_t  rx;

    if (!dev->sample_phase)
        rs56_dma(dev, CH_TX(dev->line_port), dev->sample[0]);

    modem_daa_sample(dev->daa, (int16_t) dev->sample[0][dev->sample_phase], &rx);
    dev->sample[1][dev->sample_phase] = rx;

    if (dev->sample_phase) {
        rs56_dma(dev, CH_RX(dev->line_port), dev->sample[1]);
        rs56_dma(dev, CH_RX(dev->line_port ^ 1), silence);
        rs56_dma(dev, CH_TX(dev->line_port ^ 1), silence);
    }
    dev->sample_phase ^= 1;
}

static void
rs56_ring(void *priv, int state)
{
    rs56_t *dev = (rs56_t *) priv;

    if (!state)
        return;

    if (dev->model == MODEL_SOFTV92) {
        if (!(dev->regs[REG_GPIO_INT] & GPIO_RING))
            return;
        REG32(REG_FIFO_STATUS) |= GPIO_RING << 16;
        REG32(REG_INT_STATUS) |= INT_GPIO;
    } else
        REG32(REG_INT_STATUS) |= INT_RING;
    rs56_update_irq(dev);
}

static void
rs56_timer_start(rs56_t *dev)
{
    timer_on_auto(&dev->timer, (REG16(REG_TIMER) * 1000000.0) / TIMER_CLOCK);
}

static void
rs56_timer(void *priv)
{
    rs56_t *dev = (rs56_t *) priv;

    REG32(REG_INT_STATUS) |= INT_TIMER;
    rs56_update_irq(dev);
    rs56_timer_start(dev);
}

static void
rs56_codec_write(rs56_t *dev, int codec, uint16_t val)
{
    if (!(val & CODEC_WRITE))
        return;

    rs56_log("RS56: codec_write(%d, %d, %04X)\n", codec, val >> 14, val & 0x1fff);
    dev->codec_regs[codec][val >> 14] = val & 0x1fff;

    /* The speaker is on the line codec: register 0 has the volume (off, medium,
       high, low) and register 2 the path. */
    if (codec == dev->line_port) {
        static const uint8_t volumes[4] = { 0, 2, 3, 1 };

        modem_daa_set_speaker(dev->daa, (dev->codec_regs[codec][2] & CODEC_SPEAKER) ? volumes[dev->codec_regs[codec][0] & 0x03] : 0);
    }
}

static void
rs56_update_gpio(rs56_t *dev)
{
    modem_daa_set_hook(dev->daa, dev->regs[REG_GPIO_OE] & ~dev->regs[REG_GPIO_OUT] & GPIO_HOOK);
}

static uint8_t
rs56_read(uint32_t addr, void *priv)
{
    const rs56_t *dev = (rs56_t *) priv;
    uint8_t       ret = 0x00;

    addr &= 0xffff;
    if (addr >= sizeof(dev->regs))
        return ret;

    ret = dev->regs[addr];
    switch (addr) {
        case REG_EEPROM: /* there is no EEPROM pulling the data input down */
            ret |= 0x08;
            break;

        case REG_GPIO_IN ... (REG_GPIO_IN + 1): /* outputs read back, inputs are pulled up */
            ret = dev->regs[addr + (REG_GPIO_OUT - REG_GPIO_IN)] | ~dev->regs[addr + (REG_GPIO_OE - REG_GPIO_IN)];
            break;

        case REG_UART_STATUS: /* for handsets and external data pumps; empty */
            ret = 0x60;
            break;

        default:
            break;
    }

    return ret;
}

static void
rs56_write(uint32_t addr, uint8_t val, void *priv)
{
    rs56_t *dev = (rs56_t *) priv;
    uint8_t set;

    addr &= 0xffff;
    if (addr >= sizeof(dev->regs))
        return;

    if ((addr >= 0x08) && (addr != 0x40))
        rs56_log("RS56: write(%03X, %02X)\n", addr, val);

    switch (addr) {
        case REG_DMA_CTRL:
            set = val & ~dev->regs[addr];
            for (int ch = 0; ch < 4; ch++) {
                if (set & (1 << ch)) {
                    REG32(REG_DMA_POS + (ch << 2)) = REG32(REG_DMA_BASE + (ch << 3)) & 0xfffffffc;
                    dev->dma_count[ch]             = 0;
                }
            }
            if (!(dev->regs[addr] & 0x0f) && (val & 0x0f))
                dev->sample_phase = 0;
            dev->regs[addr] = val;
            modem_daa_set_running(dev->daa, val & 0x0f);
            break;

        case REG_INT_STATUS ... (REG_INT_STATUS + 3):
        case REG_FIFO_STATUS ... (REG_FIFO_STATUS + 3):
            dev->regs[addr] &= ~val;
            rs56_update_irq(dev);
            break;

        case REG_INT_MASK ... (REG_INT_MASK + 3):
            dev->regs[addr] = val;
            rs56_update_irq(dev);
            break;

        case REG_TIMER ... (REG_TIMER + 1):
            dev->regs[addr] = val;
            rs56_timer_start(dev);
            break;

        case REG_GPIO_OUT:
        case REG_GPIO_OE:
            dev->regs[addr] = val;
            rs56_update_gpio(dev);
            break;

        case REG_GPIO_IN ... (REG_GPIO_IN + 3): /* read-only */
        case REG_DMA_POS ... (REG_DMA_POS + 0x0f):
        case REG_UART_STATUS:
            break;

        case (REG_CODEC0 + 1):
        case (REG_CODEC1 + 1):
            dev->regs[addr] = val;
            rs56_codec_write(dev, addr >= REG_CODEC1, REG16(addr & ~1));
            break;

        default:
            dev->regs[addr] = val;
            break;
    }
}

static void
rs56_remap(rs56_t *dev)
{
    uint32_t base = (dev->pci_regs[0x13] << 24) | (dev->pci_regs[0x12] << 16);

    mem_mapping_disable(&dev->mmio_mapping);

    /* The function has to be enabled and in D0. */
    if (!(dev->pci_regs[0x04] & 0x02) || (dev->pci_regs[0x44] & 0x03))
        base = 0;
    rs56_log("RS56: remap(%08X)\n", base);

    if (base)
        mem_mapping_set_addr(&dev->mmio_mapping, base, 65536);
}

/* Reset everything but the PCI configuration. */
static void
rs56_reset_chip(rs56_t *dev)
{
    timer_disable(&dev->timer);
    memset(dev->regs, 0, sizeof(dev->regs));
    memset(dev->codec_regs, 0, sizeof(dev->codec_regs));
    memset(dev->dma_count, 0, sizeof(dev->dma_count));
    dev->sample_phase = 0;
    rs56_update_irq(dev);

    modem_daa_set_running(dev->daa, 0);
    modem_daa_set_hook(dev->daa, 0);
    modem_daa_set_speaker(dev->daa, 0);
}

static uint8_t
rs56_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const rs56_t *dev = (rs56_t *) priv;

    return func ? 0xff : dev->pci_regs[addr & 0xff];
}

static void
rs56_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    rs56_t *dev = (rs56_t *) priv;
    uint8_t old;

    if (func)
        return;

    rs56_log("RS56: pci_write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x04:
            dev->pci_regs[addr] = val & 0x06;
            rs56_remap(dev);
            break;

        case 0x05:
            dev->pci_regs[addr] = val & 0x01;
            break;

        case 0x12 ... 0x13:
            dev->pci_regs[addr] = val;
            rs56_remap(dev);
            break;

        case 0x3c:
            dev->pci_regs[addr] = val;
            break;

        case 0x44: /* power management control/status */
            old                 = dev->pci_regs[addr];
            dev->pci_regs[addr] = val & 0x03;
            if ((old & 0x03) == 0x03 && !(val & 0x03))
                rs56_reset_chip(dev);
            rs56_remap(dev);
            break;

        case 0x45:
            dev->pci_regs[addr] = val & 0x01; /* nothing sets the PME status */
            break;

        default:
            break;
    }
}

static void
rs56_reset(void *priv)
{
    rs56_t *dev = (rs56_t *) priv;

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00] = dev->pci_regs[0x2c] = dev->model >> 16;
    dev->pci_regs[0x01] = dev->pci_regs[0x2d] = dev->model >> 24;
    dev->pci_regs[0x02] = dev->pci_regs[0x2e] = dev->model;
    dev->pci_regs[0x03] = dev->pci_regs[0x2f] = dev->model >> 8;
    dev->pci_regs[0x06]                       = 0x10;
    dev->pci_regs[0x07]                       = 0x02;
    dev->pci_regs[0x08]                       = 0x01;
    dev->pci_regs[0x0a]                       = 0x80;
    dev->pci_regs[0x0b]                       = 0x07;
    dev->pci_regs[0x34]                       = 0x40;
    dev->pci_regs[0x3d]                       = PCI_INTA;

    /* Power management capability: D2, PME# from all supported states. */
    dev->pci_regs[0x40] = 0x01;
    dev->pci_regs[0x42] = 0x02;
    dev->pci_regs[0x43] = 0xec;

    /* Later chips have a part number register right after it. */
    if (dev->model == MODEL_SOFTV92) {
        dev->pci_regs[0x48] = 0x52;
        dev->pci_regs[0x49] = 0x12;
        dev->pci_regs[0x4a] = 0x01;
    }

    rs56_remap(dev);
    rs56_reset_chip(dev);
    modem_daa_reset_line(dev->daa);
}

static void
rs56_speed_changed(void *priv)
{
    rs56_t *dev = (rs56_t *) priv;

    modem_daa_speed_changed(dev->daa);
}

static const modem_daa_callbacks_t rs56_daa_callbacks = {
    .sample = rs56_sample,
    .ring   = rs56_ring
};

static void *
rs56_init(const device_t *info)
{
    rs56_t *dev = calloc(1, sizeof(rs56_t));

    dev->model = info->local ? info->local : device_get_config_int("model");
    rs56_log("RS56: init(%08X)\n", dev->model);
    dev->line_port = (dev->model == MODEL_SOFTV92);

    /* The codec always runs at 16 KHz. */
    dev->daa = modem_daa_init(MODEM_DAA_DISCRETE, 16000.0, &rs56_daa_callbacks, dev);
    timer_add(&dev->timer, rs56_timer, dev, 0);

    mem_mapping_add(&dev->mmio_mapping, 0, 0, rs56_read, NULL, NULL, rs56_write, NULL, NULL, NULL, MEM_MAPPING_EXTERNAL, dev);

    pci_add_card(PCI_ADD_NORMAL, rs56_pci_read, rs56_pci_write, dev, &dev->pci_slot);

    rs56_reset(dev);

    return dev;
}

static void
rs56_close(void *priv)
{
    rs56_t *dev = (rs56_t *) priv;

    rs56_log("RS56: close()\n");

    timer_disable(&dev->timer);
    modem_daa_close(dev->daa);
    free(dev);
}

static const device_config_t rs56_config[] = {
  // clang-format off
    {
        .name           = "model",
        .description    = "Model",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = MODEL_RS56,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Rockwell", .value = MODEL_RS56_ROCKWELL },
            { .description = "Conexant", .value = MODEL_RS56          },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
/* Quick Connect saves about 2 seconds on SoftV92 modems; others negotiate V.90 as usual. */
#define SOFTMODEM_DEFAULT_STANDARD MODEM_SOUND_STD_V92
#include <86box/modem/modem_softmodem_config.h>
    { .name = "", .description = "", .type = CONFIG_END }
  // clang-format on
};

const device_t rs56pci_device = {
    .name          = "Rockwell RS56-PCI",
    .internal_name = "rs56pci",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = rs56_init,
    .close         = rs56_close,
    .reset         = rs56_reset,
    .available     = NULL,
    .speed_changed = rs56_speed_changed,
    .force_redraw  = NULL,
    .config        = rs56_config
};

const device_t cx11252_device = {
    .name          = "Conexant HSFi",
    .internal_name = "cx11252",
    .flags         = DEVICE_PCI,
    .local         = MODEL_SOFTV92,
    .init          = rs56_init,
    .close         = rs56_close,
    .reset         = rs56_reset,
    .available     = NULL,
    .speed_changed = rs56_speed_changed,
    .force_redraw  = NULL,
    .config        = &rs56_config[1] /* no model */
};
