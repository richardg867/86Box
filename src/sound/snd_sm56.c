/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Motorola SM56 PCI softmodem emulation (first generation).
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

/* This is an Analog Devices part (also seen as 11D4:1805) with the same register
   layout as the AD1889 audio controller. */
#define REG_CTRL      0x00
#define REG_RATE      0x02 /* line sample rate in Hz, before the multiplier in the control register */
#define REG_LINE      0x06
#define REG_DMA_ADDR  0x40 /* 16 per channel: base address, current address, base byte count, current byte count */
#define REG_INT_COUNT 0x80 /* 8 per channel: current byte count, base byte count */
#define REG_DMA_CTRL  0xa0 /* 8 per channel */
#define REG_STATUS    0xc0
#define REG_STATUS2   0xc4
#define REG_GPIO_DIR  0xc8 /* 0 = output */
#define REG_GPIO_OUT  0xca
#define REG_GPIO_IN   0xcc

#define CTRL_RX        0x0001
#define CTRL_SPEAKER   0x0004
#define CTRL_TX        0x0010
#define CTRL_RATE_8_7  0x0800
#define CTRL_RATE_10_7 0x1000

#define LINE_SPEAKER_ATT  0x001f /* 1.5 dB steps */
#define LINE_SPEAKER_MUTE 0x0020
#define LINE_POWER_DOWN   0x0800

#define DMA_INT  0x0004 /* interrupt on byte count */

#define STATUS_RX   0x00000001
#define STATUS_TX   0x00000010
#define STATUS_RING 0x00000080
#define STATUS_W1C  0x0000c03f

#define GPIO_HOOK 0x0001 /* off-hook, active low */

/* DMA channels; the other two are for voice. */
#define CH_LINE_RX 0
#define CH_LINE_TX 2

typedef struct sm56_t {
    uint8_t pci_regs[256];
    uint8_t pci_slot;
    uint8_t irq_state;

    uint8_t regs[256];

    mem_mapping_t mmio_mapping;
    modem_daa_t  *daa;
} sm56_t;

#ifdef ENABLE_SM56_LOG
int sm56_do_log = ENABLE_SM56_LOG;

static void
sm56_log(const char *fmt, ...)
{
    va_list ap;

    if (sm56_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define sm56_log(fmt, ...)
#endif

#define REG32(reg) AS_U32(dev->regs[reg])
#define REG16(reg) AS_U16(dev->regs[reg])

static void
sm56_update_irq(sm56_t *dev)
{
    if (REG32(REG_STATUS) & STATUS_W1C)
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
    else if (dev->irq_state)
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
}

static void
sm56_dma(sm56_t *dev, int ch, uint32_t status, uint16_t *data)
{
    int dma   = REG_DMA_ADDR + (ch << 4);
    int count = REG_INT_COUNT + (ch << 3);

    if (dev->pci_regs[0x04] & 0x04) {
        if (ch == CH_LINE_RX)
            dma_bm_write(REG32(dma + 4), (uint8_t *) data, 2, 2);
        else
            dma_bm_read(REG32(dma + 4), (uint8_t *) data, 2, 2);
    }

    REG32(dma + 4) += 2;
    if (REG32(dma + 12) > 2)
        REG32(dma + 12) -= 2;
    else {
        REG32(dma + 4)  = REG32(dma);
        REG32(dma + 12) = REG32(dma + 8);
    }

    if (REG32(count) > 2)
        REG32(count) -= 2;
    else {
        REG32(count) = REG32(count + 4);
        if (dev->regs[REG_DMA_CTRL + (ch << 3)] & DMA_INT) {
            REG32(REG_STATUS) |= status;
            sm56_update_irq(dev);
        }
    }
}

static void
sm56_sample(void *priv)
{
    sm56_t  *dev = (sm56_t *) priv;
    uint16_t tx  = 0;
    int16_t  rx;

    if (dev->regs[REG_CTRL] & CTRL_TX)
        sm56_dma(dev, CH_LINE_TX, STATUS_TX, &tx);

    modem_daa_sample(dev->daa, (int16_t) tx, &rx);

    if (dev->regs[REG_CTRL] & CTRL_RX)
        sm56_dma(dev, CH_LINE_RX, STATUS_RX, (uint16_t *) &rx);
}

static void
sm56_update_rate(sm56_t *dev)
{
    double rate = REG16(REG_RATE);

    if (REG16(REG_CTRL) & CTRL_RATE_8_7)
        rate = (rate * 8.0) / 7.0;
    else if (REG16(REG_CTRL) & CTRL_RATE_10_7)
        rate = (rate * 10.0) / 7.0;
    modem_daa_set_rate(dev->daa, rate);
}

static void
sm56_update_ctrl(sm56_t *dev)
{
    int volume = 0;

    if ((REG16(REG_CTRL) & CTRL_SPEAKER) && !(REG16(REG_LINE) & (LINE_SPEAKER_MUTE | LINE_POWER_DOWN))) {
        /* Drivers use attenuations of 0, 12 and 24 dB. */
        volume = MODEM_DAA_SPEAKER_MAX - ((REG16(REG_LINE) & LINE_SPEAKER_ATT) >> 3);
        if (volume < 1)
            volume = 1;
    }
    modem_daa_set_speaker(dev->daa, volume);

    modem_daa_set_running(dev->daa, REG16(REG_CTRL) & (CTRL_RX | CTRL_TX));
}

static void
sm56_update_gpio(sm56_t *dev)
{
    modem_daa_set_hook(dev->daa, ~REG16(REG_GPIO_DIR) & ~REG16(REG_GPIO_OUT) & GPIO_HOOK);
}

static uint8_t
sm56_read(uint32_t addr, void *priv)
{
    const sm56_t *dev = (sm56_t *) priv;
    uint8_t       ret;

    addr &= 0xff;
    ret = dev->regs[addr];

    switch (addr) {
        case REG_STATUS:
            if (modem_daa_ring_detect(dev->daa))
                ret |= STATUS_RING;
            break;

        case REG_GPIO_IN ... (REG_GPIO_IN + 1): /* outputs read back, inputs are pulled up */
            ret = dev->regs[addr - (REG_GPIO_IN - REG_GPIO_OUT)] | dev->regs[addr - (REG_GPIO_IN - REG_GPIO_DIR)];
            break;

        default:
            break;
    }

    return ret;
}

static void
sm56_write(uint32_t addr, uint8_t val, void *priv)
{
    sm56_t *dev = (sm56_t *) priv;

    addr &= 0xff;
    if ((addr & 0xfc) != REG_STATUS)
        sm56_log("SM56: write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case REG_CTRL:
        case REG_LINE ... (REG_LINE + 1):
            dev->regs[addr] = val;
            sm56_update_ctrl(dev);
            break;

        case (REG_CTRL + 1):
        case (REG_RATE + 1):
            dev->regs[addr] = val;
            sm56_update_rate(dev);
            break;

        case REG_STATUS ... (REG_STATUS + 1): /* write 1 to clear */
            dev->regs[addr] &= ~(val & (STATUS_W1C >> ((addr & 1) << 3)));
            sm56_update_irq(dev);
            break;

        case REG_STATUS2 ... (REG_STATUS2 + 3):
            dev->regs[addr] &= ~val;
            break;

        case REG_GPIO_DIR:
        case REG_GPIO_OUT:
            dev->regs[addr] = val;
            sm56_update_gpio(dev);
            break;

        case REG_GPIO_IN ... (REG_GPIO_IN + 1): /* read-only */
            break;

        default:
            dev->regs[addr] = val;
            break;
    }
}

static void
sm56_remap(sm56_t *dev)
{
    uint32_t base = (dev->pci_regs[0x13] << 24) | (dev->pci_regs[0x12] << 16) | (dev->pci_regs[0x11] << 8);

    mem_mapping_disable(&dev->mmio_mapping);

    /* The function has to be enabled and in D0. */
    if (!(dev->pci_regs[0x04] & 0x02) || (dev->pci_regs[0xe0] & 0x03))
        base = 0;
    sm56_log("SM56: remap(%08X)\n", base);

    if (base)
        mem_mapping_set_addr(&dev->mmio_mapping, base, 256);
}

/* Reset everything but the PCI configuration. */
static void
sm56_reset_chip(sm56_t *dev)
{
    memset(dev->regs, 0, sizeof(dev->regs));
    REG16(REG_RATE)     = 8000;
    REG16(REG_LINE)     = LINE_POWER_DOWN | LINE_SPEAKER_MUTE;
    REG16(REG_GPIO_DIR) = 0xffff;
    sm56_update_irq(dev);

    sm56_update_rate(dev);
    sm56_update_ctrl(dev);
    sm56_update_gpio(dev);
}

static uint8_t
sm56_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const sm56_t *dev = (sm56_t *) priv;

    return func ? 0xff : dev->pci_regs[addr & 0xff];
}

static void
sm56_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    sm56_t *dev = (sm56_t *) priv;
    uint8_t old;

    if (func)
        return;

    sm56_log("SM56: pci_write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x04:
            dev->pci_regs[addr] = val & 0x06;
            sm56_remap(dev);
            break;

        case 0x05:
            dev->pci_regs[addr] = val & 0x01;
            break;

        case 0x11 ... 0x13:
            dev->pci_regs[addr] = val;
            sm56_remap(dev);
            break;

        case 0x3c:
            dev->pci_regs[addr] = val;
            break;

        case 0xe0: /* power management control/status */
            old                 = dev->pci_regs[addr];
            dev->pci_regs[addr] = val & 0x03;
            if ((old & 0x03) == 0x03 && !(val & 0x03))
                sm56_reset_chip(dev);
            sm56_remap(dev);
            break;

        case 0xe1:
            dev->pci_regs[addr] = val & 0x01; /* nothing sets the PME status */
            break;

        default:
            break;
    }
}

static void
sm56_reset(void *priv)
{
    sm56_t *dev = (sm56_t *) priv;

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00] = dev->pci_regs[0x2c] = 0x57;
    dev->pci_regs[0x01] = dev->pci_regs[0x2d] = 0x10;
    dev->pci_regs[0x02]                       = 0x00;
    dev->pci_regs[0x03]                       = 0x56;
    dev->pci_regs[0x06]                       = 0x10;
    dev->pci_regs[0x07]                       = 0x02;
    dev->pci_regs[0x0a]                       = 0x80;
    dev->pci_regs[0x0b]                       = 0x07;
    dev->pci_regs[0x2e]                       = 0x00;
    dev->pci_regs[0x2f]                       = 0x03;
    dev->pci_regs[0x34]                       = 0xdc;
    dev->pci_regs[0x3d]                       = PCI_INTA;

    /* Power management capability: D2, PME# from all supported states. */
    dev->pci_regs[0xdc] = 0x01;
    dev->pci_regs[0xde] = 0x02;
    dev->pci_regs[0xdf] = 0xec;

    sm56_remap(dev);
    sm56_reset_chip(dev);
    modem_daa_reset_line(dev->daa);
}

static void
sm56_speed_changed(void *priv)
{
    sm56_t *dev = (sm56_t *) priv;

    modem_daa_speed_changed(dev->daa);
}

static const modem_daa_callbacks_t sm56_daa_callbacks = {
    .sample = sm56_sample,
    .ring   = NULL
};

static void *
sm56_init(UNUSED(const device_t *info))
{
    sm56_t *dev = calloc(1, sizeof(sm56_t));

    sm56_log("SM56: init()\n");

    dev->daa = modem_daa_init(MODEM_DAA_DISCRETE, 8000.0, &sm56_daa_callbacks, dev);

    mem_mapping_add(&dev->mmio_mapping, 0, 0, sm56_read, NULL, NULL, sm56_write, NULL, NULL, NULL, MEM_MAPPING_EXTERNAL, dev);

    pci_add_card(PCI_ADD_NORMAL, sm56_pci_read, sm56_pci_write, dev, &dev->pci_slot);

    sm56_reset(dev);

    return dev;
}

static void
sm56_close(void *priv)
{
    sm56_t *dev = (sm56_t *) priv;

    sm56_log("SM56: close()\n");

    modem_daa_close(dev->daa);
    free(dev);
}

static const device_config_t sm56_config[] = {
  // clang-format off
#include <86box/modem/modem_softmodem_config.h>
    { .name = "", .description = "", .type = CONFIG_END }
  // clang-format on
};

const device_t sm56_device = {
    .name          = "Motorola SM56",
    .internal_name = "sm56",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = sm56_init,
    .close         = sm56_close,
    .reset         = sm56_reset,
    .available     = NULL,
    .speed_changed = sm56_speed_changed,
    .force_redraw  = NULL,
    .config        = sm56_config
};
