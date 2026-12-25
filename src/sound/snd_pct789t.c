/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          PCTel PCT789T PCI softmodem emulation.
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
#include <86box/io.h>
#include <86box/pci.h>
#include <86box/sound.h>
#include <86box/timer.h>
#include <86box/snd_pct789t.h>
#include <86box/plat_unused.h>
#include <86box/modem/modem_common.h>
#include <86box/modem/modem_daa.h>
#include <86box/modem/modem_ppp.h>
#include <86box/modem/modem_sound.h>

enum {
    /* [16] = onboard flag
       [15:0] = PCI device ID, provided by the machine if onboard */
    PCTEL_PCT789T_ONBOARD = 0x10000,
    PCTEL_CMI8738         = 0x0211
};

/* Control register (write) */
#define CTRL_RUN    0x0080
#define CTRL_IRQ_EN 0x0040
#define CTRL_REWIND 0x0020

/* Interrupt status register (read) */
#define STATUS_IRQ     0x0004
#define STATUS_OVERRUN 0x0003 /* one bit per direction */

/* GPIO register */
#define GPIO_RING    0x0001 /* read: ring detect from the DAA, active low */
#define GPIO_HOOK    0x0001 /* write: off-hook to the DAA, active low */
#define GPIO_SPEAKER 0x0008 /* write: speaker amplifier enable */

/* The DAA asks for the next FIFO word to be a register access with this. */
#define FRAME_SECONDARY 0x0001
#define FRAME_READ      0x2000

#define FIFO_SIZE 512 /* two buffers of up to 255 words */

typedef struct pct789t_t {
    uint32_t type;
    uint16_t io_base;
    uint8_t  pci_regs[256];
    uint8_t  own_slot;
    uint8_t *pci_slot;
    uint8_t  irq_state;
    uint8_t  int_pin;

    uint8_t  index;
    uint16_t ctrl;
    uint16_t status;
    uint16_t gpio;
    uint16_t clock;
    uint16_t missed_irqs;

    /* The chip goes through both halves of the FIFOs in a loop. The host is
       interrupted on every half, to exchange the one that was just done. */
    uint16_t tx_fifo[FIFO_SIZE];
    uint16_t rx_fifo[FIFO_SIZE];
    uint16_t rx_latch;
    uint16_t buf_size;
    uint16_t pos;
    uint16_t tx_ptr;
    uint16_t rx_ptr;

    modem_daa_t *daa;
} pct789t_t;

#ifdef ENABLE_PCT789T_LOG
int pct789t_do_log = ENABLE_PCT789T_LOG;

static void
pct789t_log(const char *fmt, ...)
{
    va_list ap;

    if (pct789t_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define pct789t_log(fmt, ...)
#endif

static void
pct789t_update_irq(pct789t_t *dev)
{
    if ((dev->status & STATUS_IRQ) && (dev->ctrl & CTRL_IRQ_EN))
        pci_set_irq(*dev->pci_slot, dev->int_pin, &dev->irq_state);
    else if (dev->irq_state)
        pci_clear_irq(*dev->pci_slot, dev->int_pin, &dev->irq_state);
}

/* Handle a secondary frame, returning what the DAA sends back in it. */
static uint16_t
pct789t_daa_frame(pct789t_t *dev, uint16_t val)
{
    uint8_t reg = (val >> 8) & 0x1f;

    if (val & FRAME_READ) {
        val = (val & 0xff00) | modem_daa_read(dev->daa, reg);
        pct789t_log("PCT789T: daa_read(%02X) = %02X\n", reg, val & 0xff);
        return val;
    }

    pct789t_log("PCT789T: daa_write(%02X, %02X)\n", reg, val & 0xff);

    modem_daa_write(dev->daa, reg, val);

    return val;
}

/* Take the next word from the transmit FIFO, putting one in the receive FIFO. */
static void
pct789t_advance(pct789t_t *dev, uint16_t rx)
{
    /* Received words take one more to get through the PCT789T. */
    dev->rx_fifo[dev->pos] = (dev->type == PCTEL_CMI8738) ? rx : dev->rx_latch;
    dev->rx_latch          = rx;

    if (++dev->pos >= (dev->buf_size * 2))
        dev->pos = 0;

    if ((dev->pos == 0) || (dev->pos == dev->buf_size)) {
        if (dev->status & STATUS_IRQ) {
            dev->status |= STATUS_OVERRUN;
            if (dev->missed_irqs < 0x0fff)
                dev->missed_irqs++;
        }
        dev->status |= STATUS_IRQ;
        pct789t_update_irq(dev);
    }
}

static void
pct789t_sample(void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    uint16_t   tx  = dev->tx_fifo[dev->pos];
    int16_t    rx;

    /* Primary frame: exchange a sample with the line. */
    modem_daa_sample(dev->daa, (int16_t) (tx & ~FRAME_SECONDARY), &rx);
    pct789t_advance(dev, rx);

    /* Secondary frame, in the same sample period. */
    if (tx & FRAME_SECONDARY)
        pct789t_advance(dev, pct789t_daa_frame(dev, dev->tx_fifo[dev->pos]));
}

static void
pct789t_write_ctrl(pct789t_t *dev, uint16_t val)
{
    /* Go back to the start of both FIFOs without clearing them: drivers fill
       the transmit one in advance. */
    if ((val & ~dev->ctrl) & CTRL_REWIND) {
        dev->pos = dev->tx_ptr = dev->rx_ptr = 0;
        dev->status      = 0;
        dev->missed_irqs = 0;
    }

    modem_daa_set_running(dev->daa, val & CTRL_RUN);

    dev->ctrl = val;
    pct789t_update_irq(dev);
}

static uint8_t
pct789t_read(uint16_t addr, void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    uint8_t    ret = 0x00;

    /* The PCT789T has an index register at port 4, while the CMI8738 has its
       registers mapped directly, one per dword. */
    addr &= 0x3f;
    if (dev->type == PCTEL_CMI8738)
        addr |= 0x80;
    else if (addr < 0x02)
        addr |= dev->index << 2;
    else
        return (addr == 0x04) ? dev->index : ret;

    switch (addr) {
        case 0x00: /* receive FIFO */
        case 0x80:
            ret = dev->rx_fifo[dev->rx_ptr];
            break;

        case 0x01:
        case 0x81:
            ret = dev->rx_fifo[dev->rx_ptr] >> 8;
            if (++dev->rx_ptr >= (dev->buf_size * 2))
                dev->rx_ptr = 0;
            break;

        case 0x04: /* interrupt status */
        case 0x84:
            ret         = dev->status;
            dev->status = 0;
            pct789t_update_irq(dev);
            break;

        case 0x08: /* GPIO */
        case 0x88:
            ret = dev->gpio & ~GPIO_RING;
            if (!modem_daa_ring_detect(dev->daa))
                ret |= GPIO_RING;
            break;

        case 0x09:
            ret = dev->gpio >> 8;
            break;

        case 0x89: /* chip ID, checked by the Windows 9x driver */
            ret = 0x2c;
            break;

        case 0x0c: /* missed interrupt count */
        case 0x8c:
            ret = dev->missed_irqs;
            break;

        case 0x0d:
        case 0x8d:
            ret              = dev->missed_irqs >> 8;
            dev->missed_irqs = 0;
            break;

        default:
            break;
    }

    return ret;
}

static void
pct789t_write(uint16_t addr, uint8_t val, void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;

    addr &= 0x3f;
    if (dev->type == PCTEL_CMI8738)
        addr |= 0x80;
    else if (addr < 0x02)
        addr |= dev->index << 2;
    else {
        if (addr == 0x04)
            dev->index = val & 0x07;
        return;
    }

    if (addr & 0x3e) /* don't log the FIFO */
        pct789t_log("PCT789T: write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x00: /* transmit FIFO */
        case 0x80:
            dev->tx_fifo[dev->tx_ptr] = (dev->tx_fifo[dev->tx_ptr] & 0xff00) | val;
            break;

        case 0x01:
        case 0x81:
            dev->tx_fifo[dev->tx_ptr] = (dev->tx_fifo[dev->tx_ptr] & 0x00ff) | (val << 8);
            if (++dev->tx_ptr >= (dev->buf_size * 2))
                dev->tx_ptr = 0;
            break;

        case 0x04: /* control */
        case 0x84:
            pct789t_write_ctrl(dev, val);
            break;

        case 0x08: /* GPIO */
        case 0x88:
            dev->gpio = (dev->gpio & 0xff00) | val;
            modem_daa_set_hook(dev->daa, !(dev->gpio & GPIO_HOOK));
            modem_daa_set_speaker(dev->daa, (dev->gpio & GPIO_SPEAKER) ? MODEM_DAA_SPEAKER_MAX : 0);
            break;

        case 0x09:
        case 0x89:
            dev->gpio = (dev->gpio & 0x00ff) | (val << 8);
            break;

        case 0x0c: /* buffer size; the high byte is 20h, or A0h when shutting down */
        case 0x90:
            dev->buf_size = val;
            if (!dev->buf_size)
                dev->buf_size = 1;
            if (dev->pos >= (dev->buf_size * 2))
                dev->pos = 0;
            if (dev->tx_ptr >= (dev->buf_size * 2))
                dev->tx_ptr = 0;
            if (dev->rx_ptr >= (dev->buf_size * 2))
                dev->rx_ptr = 0;
            break;

        case 0x14: /* DAA master clock; drivers always write the same value */
        case 0x8c:
            dev->clock = (dev->clock & 0xff00) | val;
            break;

        case 0x15:
        case 0x8d:
            dev->clock = (dev->clock & 0x00ff) | (val << 8);
            break;

        default:
            break;
    }
}

static void
pct789t_remap(pct789t_t *dev)
{
    if (dev->io_base)
        io_removehandler(dev->io_base, 64, pct789t_read, NULL, NULL, pct789t_write, NULL, NULL, dev);

    /* The function has to be enabled and in D0. */
    dev->io_base = 0;
    if ((dev->pci_regs[0x04] & 0x01) && !(dev->pci_regs[0x44] & 0x03))
        dev->io_base = (dev->pci_regs[0x11] << 8) | (dev->pci_regs[0x10] & 0xc0);
    pct789t_log("PCT789T: remap(%04X)\n", dev->io_base);

    if (dev->io_base)
        io_sethandler(dev->io_base, 64, pct789t_read, NULL, NULL, pct789t_write, NULL, NULL, dev);
}

/* Reset everything but the PCI configuration. */
static void
pct789t_reset_chip(pct789t_t *dev)
{
    pct789t_write_ctrl(dev, 0);
    dev->index       = 0;
    dev->status      = 0;
    dev->missed_irqs = 0;
    dev->gpio        = GPIO_HOOK;
    modem_daa_set_hook(dev->daa, 0);
    modem_daa_set_speaker(dev->daa, 0);
    dev->clock       = 0;
    dev->buf_size    = 24;
    dev->pos = dev->tx_ptr = dev->rx_ptr = 0;
    dev->rx_latch                        = 0;
    memset(dev->tx_fifo, 0, sizeof(dev->tx_fifo));
    memset(dev->rx_fifo, 0, sizeof(dev->rx_fifo));

    modem_daa_reset(dev->daa);
}

uint8_t
pct789t_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const pct789t_t *dev = (pct789t_t *) priv;
    uint8_t          ret = 0xff;

    if (!func)
        ret = dev->pci_regs[addr & 0xff];

    pct789t_log("PCT789T: pci_read(%02X) = %02X\n", addr, ret);

    return ret;
}

void
pct789t_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    uint8_t    old;

    if (func)
        return;

    pct789t_log("PCT789T: pci_write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x04: /* no bus mastering */
            dev->pci_regs[addr] = val & 0x01;
            pct789t_remap(dev);
            break;

        case 0x05:
            dev->pci_regs[addr] = val & 0x01;
            break;

        case 0x10:
            dev->pci_regs[addr] = (val & 0xc0) | 0x01;
            pct789t_remap(dev);
            break;

        case 0x11:
            dev->pci_regs[addr] = val;
            pct789t_remap(dev);
            break;

        case 0x2c ... 0x2f:
            /* The CMI8738 has a write enable for this in its audio function. */
            if (dev->type == PCTEL_CMI8738)
                dev->pci_regs[addr] = val;
            break;

        case 0x3c:
            dev->pci_regs[addr] = val;
            break;

        case 0x44: /* power management control/status */
            old                 = dev->pci_regs[addr];
            dev->pci_regs[addr] = val & 0x03;
            if ((old & 0x03) == 0x03 && !(val & 0x03))
                pct789t_reset_chip(dev);
            pct789t_remap(dev);
            break;

        case 0x45:
            dev->pci_regs[addr] = val & 0x01; /* nothing sets the PME status */
            break;

        default:
            break;
    }
}

void
pct789t_reset(void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    int        cmi = (dev->type == PCTEL_CMI8738);

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00] = dev->pci_regs[0x2c] = cmi ? 0xf6 : 0x4d;
    dev->pci_regs[0x01] = dev->pci_regs[0x2d] = 0x13;
    dev->pci_regs[0x02]                       = dev->type;
    dev->pci_regs[0x03]                       = dev->type >> 8;
    dev->pci_regs[0x06]                       = 0x10;
    dev->pci_regs[0x07]                       = 0x02;
    /* PCT789T revision 02 has a class code of 070304 (16750-compatible modem)
       instead, but it's not register compatible with any UART either. */
    dev->pci_regs[0x08] = cmi ? 0x20 : 0x01;
    dev->pci_regs[0x0a] = 0x80;
    dev->pci_regs[0x0b] = 0x07;
    dev->pci_regs[0x0e] = cmi ? 0x80 : 0x00;
    dev->pci_regs[0x10] = 0x01;
    dev->pci_regs[0x2e] = cmi ? 0x11 : 0x01;
    dev->pci_regs[0x2f] = cmi ? 0x02 : 0x00;
    dev->pci_regs[0x34] = 0x40;
    dev->pci_regs[0x3d] = dev->int_pin;

    /* Power management capability: D2, PME# from all supported states. */
    dev->pci_regs[0x40] = 0x01;
    dev->pci_regs[0x42] = cmi ? 0x42 : 0x62;
    dev->pci_regs[0x43] = 0xec;

    pct789t_remap(dev);
    pct789t_reset_chip(dev);
    modem_daa_reset_line(dev->daa);
}

void
pct789t_speed_changed(void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;

    modem_daa_speed_changed(dev->daa);
}

static const modem_daa_callbacks_t pct789t_daa_callbacks = {
    .sample = pct789t_sample,
    .ring   = NULL
};

static void *
pct789t_init_common(uint32_t type, uint8_t int_pin, uint8_t *pci_slot)
{
    pct789t_t *dev = calloc(1, sizeof(pct789t_t));

    dev->type     = type;
    dev->int_pin  = int_pin;
    dev->pci_slot = pci_slot ? pci_slot : &dev->own_slot;
    pct789t_log("PCT789T: init(%04X)\n", dev->type);

    dev->daa = modem_daa_init(MODEM_DAA_SI3034, 7200.0, &pct789t_daa_callbacks, dev);
    /* The CMI8738 feeds the DAA half the clock, which its driver makes up for
       with the first PLL. */
    modem_daa_set_clock(dev->daa, (dev->type == PCTEL_CMI8738) ? 9216000.0 : 18432000.0);

    return dev;
}

void *
pct789t_cmi8738_init(uint8_t *pci_slot)
{
    pct789t_t *dev = pct789t_init_common(PCTEL_CMI8738, PCI_INTB, pci_slot);

    pct789t_reset(dev);

    return dev;
}

static void *
pct789t_init(const device_t *info)
{
    int        onboard = !!(info->local & PCTEL_PCT789T_ONBOARD);
    uint32_t   type    = onboard ? (info->local & 0xffff) : (uint32_t) device_get_config_int("device_id");
    pct789t_t *dev;

    dev = pct789t_init_common(type, PCI_INTA, NULL);

    pci_add_card(onboard ? PCI_ADD_MODEM : PCI_ADD_NORMAL, pct789t_pci_read, pct789t_pci_write, dev, dev->pci_slot);

    pct789t_reset(dev);

    return dev;
}

void
pct789t_close(void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;

    pct789t_log("PCT789T: close()\n");

    modem_daa_close(dev->daa);
    free(dev);
}

static const device_config_t pct789t_config[] = {
  // clang-format off
    {
        .name           = "device_id",
        .description    = "PCI Device ID",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 0x7890,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "7890", .value = 0x7890 },
            { .description = "7891", .value = 0x7891 },
            { .description = "7892", .value = 0x7892 },
            { .description = "7893", .value = 0x7893 },
            { .description = "7894", .value = 0x7894 },
            { .description = "7895", .value = 0x7895 },
            { .description = "7896", .value = 0x7896 },
            { .description = "7897", .value = 0x7897 },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
#include <86box/modem/modem_softmodem_config.h>
    { .name = "", .description = "", .type = CONFIG_END }
  // clang-format on
};

const device_t pct789t_device = {
    .name          = "PCTel PCT789T",
    .internal_name = "pct789t",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = pct789t_init,
    .close         = pct789t_close,
    .reset         = pct789t_reset,
    .available     = NULL,
    .speed_changed = pct789t_speed_changed,
    .force_redraw  = NULL,
    .config        = pct789t_config
};

const device_t pct789t_onboard_device = {
    .name          = "PCTel PCT789T (On-Board)",
    .internal_name = "pct789t_onboard",
    .flags         = DEVICE_PCI,
    .local         = PCTEL_PCT789T_ONBOARD,
    .init          = pct789t_init,
    .close         = pct789t_close,
    .reset         = pct789t_reset,
    .available     = NULL,
    .speed_changed = pct789t_speed_changed,
    .force_redraw  = NULL,
    .config        = &pct789t_config[1] /* no device ID */
};
