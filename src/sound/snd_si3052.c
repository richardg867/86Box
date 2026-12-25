/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Motorola SM56 PCI softmodem emulation (Silicon Labs Si3052).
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
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/sound.h>
#include <86box/plat_unused.h>
#include <86box/modem/modem_common.h>
#include <86box/modem/modem_daa.h>
#include <86box/modem/modem_ppp.h>
#include <86box/modem/modem_softmodem.h>
#include <86box/modem/modem_sound.h>

/* Reset and control register */
#define CTRL_RESET_DMA 0x01
#define CTRL_RESET_DAA 0x02

/* Interrupt mask and status registers */
#define INT_TX_END 0x01 /* transmit DMA wrapped around */
#define INT_TX_POS 0x02 /* transmit DMA got to the interrupt position */
#define INT_RX_POS 0x04
#define INT_RX_END 0x08

/* DMA registers */
#define DMA_START 0
#define DMA_END   1 /* last dword */
#define DMA_INT   2
#define DMA_POS   3

#define DAA_BASE 0x30

typedef struct si3052_t {
    uint16_t vendor;
    uint16_t io_base;
    uint8_t  pci_regs[256];
    uint8_t  pci_slot;
    uint8_t  irq_state;

    uint8_t  ctrl;
    uint8_t  dma_enable;
    uint8_t  int_mask;
    uint8_t  int_status;
    uint8_t  misc[5];
    uint32_t rx_dma[4];
    uint32_t tx_dma[4];

    mem_mapping_t mmio_mapping;
    modem_daa_t  *daa;
} si3052_t;

#ifdef ENABLE_SI3052_LOG
int si3052_do_log = ENABLE_SI3052_LOG;

static void
si3052_log(const char *fmt, ...)
{
    va_list ap;

    if (si3052_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define si3052_log(fmt, ...)
#endif

static void
si3052_update_irq(si3052_t *dev)
{
    if (dev->int_status & dev->int_mask)
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
    else if (dev->irq_state)
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
}

static void
si3052_dma_advance(uint32_t *dma, uint8_t *status, uint8_t pos_flag, uint8_t end_flag)
{
    if (dma[DMA_POS] == dma[DMA_END]) {
        dma[DMA_POS] = dma[DMA_START];
        *status |= end_flag;
    } else
        dma[DMA_POS] += 4;

    if (dma[DMA_POS] == dma[DMA_INT])
        *status |= pos_flag;
}

static void
si3052_sample(void *priv)
{
    si3052_t  *dev = (si3052_t *) priv;
    uint8_t  buf[4] = { 0 };
    int16_t  rx;

    /* Every sample takes the low word of a dword in each direction. */
    if (dev->pci_regs[0x04] & 0x04)
        dma_bm_read(dev->tx_dma[DMA_POS], buf, 4, 4);

    modem_daa_sample(dev->daa, (int16_t) (buf[0] | (buf[1] << 8)), &rx);

    buf[0] = rx;
    buf[1] = rx >> 8;
    buf[2] = buf[3] = 0;
    if (dev->pci_regs[0x04] & 0x04)
        dma_bm_write(dev->rx_dma[DMA_POS], buf, 4, 4);

    si3052_dma_advance(dev->tx_dma, &dev->int_status, INT_TX_POS, INT_TX_END);
    si3052_dma_advance(dev->rx_dma, &dev->int_status, INT_RX_POS, INT_RX_END);
    si3052_update_irq(dev);
}

static uint8_t
si3052_reg_read(si3052_t *dev, uint8_t addr)
{
    uint8_t ret = 0x00;

    switch (addr) {
        case 0x00:
            ret = dev->ctrl;
            break;

        case 0x01:
            ret = dev->dma_enable;
            break;

        case 0x02:
            ret = dev->int_mask;
            break;

        case 0x03:
            ret = dev->misc[0];
            break;

        case 0x04: /* bit 7 of register 06 is set while the chip is still coming out of reset */
            ret = dev->int_status;
            break;

        case 0x08 ... 0x17:
            ret = dev->rx_dma[((addr >> 2) - 2) & 3] >> ((addr & 3) << 3);
            break;

        case 0x18 ... 0x27:
            ret = dev->tx_dma[((addr >> 2) - 2) & 3] >> ((addr & 3) << 3);
            break;

        case 0x28 ... 0x2b:
            ret = dev->misc[1 + (addr & 3)];
            break;

        case DAA_BASE ... (DAA_BASE + 0x3f):
            ret = modem_daa_read(dev->daa, addr - DAA_BASE);
            si3052_log("Si3052: daa_read(%02X) = %02X\n", addr - DAA_BASE, ret);
            break;

        default:
            break;
    }

    return ret;
}

static void
si3052_write_dma_reg(uint32_t *dma, uint8_t addr, uint8_t val)
{
    int shift = (addr & 3) << 3;
    int reg   = ((addr >> 2) - 2) & 3;

    if (reg == DMA_POS)
        return;
    if (shift == 0)
        val &= 0xfc;

    dma[reg] = (dma[reg] & ~(0xffU << shift)) | ((uint32_t) val << shift);
}

static void
si3052_reg_write(si3052_t *dev, uint8_t addr, uint8_t val)
{
    if ((addr < 0x10) || (addr > 0x13))
        si3052_log("Si3052: write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x00:
            dev->ctrl = val;
            if (val & CTRL_RESET_DMA) {
                dev->dma_enable = dev->int_mask = dev->int_status = 0;
                si3052_update_irq(dev);
            }
            if (val & CTRL_RESET_DAA)
                modem_daa_reset(dev->daa);
            modem_daa_set_running(dev->daa, dev->dma_enable & !dev->ctrl);
            break;

        case 0x01:
            if ((val & 0x01) && !(dev->dma_enable & 0x01)) {
                dev->rx_dma[DMA_POS] = dev->rx_dma[DMA_START];
                dev->tx_dma[DMA_POS] = dev->tx_dma[DMA_START];
            }
            dev->dma_enable = val & 0x01;
            modem_daa_set_running(dev->daa, dev->dma_enable & !dev->ctrl);
            break;

        case 0x02:
            dev->int_mask = val;
            si3052_update_irq(dev);
            break;

        case 0x03:
            dev->misc[0] = val;
            break;

        case 0x04:
            dev->int_status &= ~val;
            si3052_update_irq(dev);
            break;

        case 0x08 ... 0x17:
            si3052_write_dma_reg(dev->rx_dma, addr, val);
            break;

        case 0x18 ... 0x27:
            si3052_write_dma_reg(dev->tx_dma, addr, val);
            break;

        case 0x28 ... 0x2b:
            dev->misc[1 + (addr & 3)] = val;
            break;

        case DAA_BASE ... (DAA_BASE + 0x3f):
            modem_daa_write(dev->daa, addr - DAA_BASE, val);
            if (addr == (DAA_BASE + 0x01)) /* PWME */
                modem_daa_set_speaker(dev->daa, (val & 0x08) ? MODEM_DAA_SPEAKER_MAX : 0);
            break;

        default:
            break;
    }
}

static uint8_t
si3052_io_read(uint16_t addr, void *priv)
{
    return si3052_reg_read((si3052_t *) priv, addr);
}

static void
si3052_io_write(uint16_t addr, uint8_t val, void *priv)
{
    si3052_reg_write((si3052_t *) priv, addr, val);
}

static uint8_t
si3052_mmio_read(uint32_t addr, void *priv)
{
    return (addr & 0xf00) ? 0x00 : si3052_reg_read((si3052_t *) priv, addr);
}

static void
si3052_mmio_write(uint32_t addr, uint8_t val, void *priv)
{
    if (!(addr & 0xf00))
        si3052_reg_write((si3052_t *) priv, addr, val);
}

static void
si3052_remap(si3052_t *dev)
{
    uint32_t mmio_base = (dev->pci_regs[0x13] << 24) | (dev->pci_regs[0x12] << 16) | ((dev->pci_regs[0x11] & 0xf0) << 8);
    int      powered   = !(dev->pci_regs[0x84] & 0x03);

    if (dev->io_base)
        io_removehandler(dev->io_base, 256, si3052_io_read, NULL, NULL, si3052_io_write, NULL, NULL, dev);
    mem_mapping_disable(&dev->mmio_mapping);

    dev->io_base = (powered && (dev->pci_regs[0x04] & 0x01)) ? (dev->pci_regs[0x15] << 8) : 0;
    if (!powered || !(dev->pci_regs[0x04] & 0x02))
        mmio_base = 0;
    si3052_log("Si3052: remap(%08X, %04X)\n", mmio_base, dev->io_base);

    if (dev->io_base)
        io_sethandler(dev->io_base, 256, si3052_io_read, NULL, NULL, si3052_io_write, NULL, NULL, dev);
    if (mmio_base)
        mem_mapping_set_addr(&dev->mmio_mapping, mmio_base, 4096);
}

/* Reset everything but the PCI configuration. */
static void
si3052_reset_chip(si3052_t *dev)
{
    dev->ctrl = dev->dma_enable = dev->int_mask = dev->int_status = 0;
    memset(dev->misc, 0, sizeof(dev->misc));
    memset(dev->rx_dma, 0, sizeof(dev->rx_dma));
    memset(dev->tx_dma, 0, sizeof(dev->tx_dma));
    si3052_update_irq(dev);

    modem_daa_set_running(dev->daa, 0);
    modem_daa_set_speaker(dev->daa, 0);
    modem_daa_reset(dev->daa);
}

static uint8_t
si3052_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const si3052_t *dev = (si3052_t *) priv;

    return func ? 0xff : dev->pci_regs[addr & 0xff];
}

static void
si3052_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    si3052_t *dev = (si3052_t *) priv;
    uint8_t old;

    if (func)
        return;

    si3052_log("Si3052: pci_write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x04:
            dev->pci_regs[addr] = val & 0x07;
            si3052_remap(dev);
            break;

        case 0x05:
            dev->pci_regs[addr] = val & 0x01;
            break;

        case 0x11: /* memory BAR */
            dev->pci_regs[addr] = val & 0xf0;
            si3052_remap(dev);
            break;

        case 0x12 ... 0x13:
        case 0x15: /* I/O BAR */
            dev->pci_regs[addr] = val;
            si3052_remap(dev);
            break;

        case 0x3c:
            dev->pci_regs[addr] = val;
            break;

        case 0x84: /* power management control/status */
            old                 = dev->pci_regs[addr];
            dev->pci_regs[addr] = val & 0x03;
            if ((old & 0x03) == 0x03 && !(val & 0x03))
                si3052_reset_chip(dev);
            si3052_remap(dev);
            break;

        case 0x85:
            dev->pci_regs[addr] = val & 0x01; /* nothing sets the PME status */
            break;

        default:
            break;
    }
}

static void
si3052_reset(void *priv)
{
    si3052_t *dev = (si3052_t *) priv;

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00] = dev->pci_regs[0x2c] = dev->vendor;
    dev->pci_regs[0x01] = dev->pci_regs[0x2d] = dev->vendor >> 8;
    dev->pci_regs[0x02]                       = 0x52;
    dev->pci_regs[0x03]                       = 0x30;
    dev->pci_regs[0x06]                       = 0x10;
    dev->pci_regs[0x07]                       = 0x02;
    dev->pci_regs[0x08]                       = 0x03;
    dev->pci_regs[0x0a]                       = 0x80;
    dev->pci_regs[0x0b]                       = 0x07;
    dev->pci_regs[0x14]                       = 0x01;
    dev->pci_regs[0x2e]                       = 0x20;
    dev->pci_regs[0x2f]                       = 0x30;
    dev->pci_regs[0x34]                       = 0x80;
    dev->pci_regs[0x3d]                       = PCI_INTA;

    /* Power management capability: D2, PME# from all supported states. */
    dev->pci_regs[0x80] = 0x01;
    dev->pci_regs[0x82] = 0x02;
    dev->pci_regs[0x83] = 0xec;

    si3052_remap(dev);
    si3052_reset_chip(dev);
    modem_daa_reset_line(dev->daa);
}

static void
si3052_speed_changed(void *priv)
{
    si3052_t *dev = (si3052_t *) priv;

    modem_daa_speed_changed(dev->daa);
}

static const modem_daa_callbacks_t si3052_daa_callbacks = {
    .sample = si3052_sample,
    .ring   = NULL
};

static void *
si3052_init(UNUSED(const device_t *info))
{
    si3052_t *dev = calloc(1, sizeof(si3052_t));

    dev->vendor = device_get_config_int("vendor_id");
    si3052_log("Si3052: init(%04X)\n", dev->vendor);

    dev->daa = modem_daa_init(MODEM_DAA_SI3052, 7200.0, &si3052_daa_callbacks, dev);

    mem_mapping_add(&dev->mmio_mapping, 0, 0, si3052_mmio_read, NULL, NULL, si3052_mmio_write, NULL, NULL, NULL, MEM_MAPPING_EXTERNAL, dev);

    pci_add_card(PCI_ADD_NORMAL, si3052_pci_read, si3052_pci_write, dev, &dev->pci_slot);

    si3052_reset(dev);

    return dev;
}

static void
si3052_close(void *priv)
{
    si3052_t *dev = (si3052_t *) priv;

    si3052_log("Si3052: close()\n");

    modem_daa_close(dev->daa);
    free(dev);
}

static const device_config_t si3052_config[] = {
  // clang-format off
    {
        .name           = "vendor_id",
        .description    = "PCI Vendor ID",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 0x1543,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "1057 (Motorola)",             .value = 0x1057 },
            { .description = "1543 (Silicon Laboratories)", .value = 0x1543 },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
#include <86box/modem/modem_softmodem_config.h>
    { .name = "", .description = "", .type = CONFIG_END }
  // clang-format on
};

const device_t si3052_device = {
    .name          = "Motorola SM56 (Si3052)",
    .internal_name = "si3052",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = si3052_init,
    .close         = si3052_close,
    .reset         = si3052_reset,
    .available     = NULL,
    .speed_changed = si3052_speed_changed,
    .force_redraw  = NULL,
    .config        = si3052_config
};
