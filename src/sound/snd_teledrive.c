/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ESS TeleDrive (ES2838) PCI softmodem emulation.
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
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/pci.h>
#include <86box/sound.h>
#include <86box/plat_unused.h>
#include <86box/modem/modem_common.h>
#include <86box/modem/modem_daa.h>
#include <86box/modem/modem_ppp.h>
#include <86box/modem/modem_softmodem.h>
#include <86box/modem/modem_sound.h>

/* Indexed registers */
#define REG_THRESHOLD  0x002
#define REG_RING_RISE  0x004 /* timestamps of the last ring signal edges */
#define REG_RING_FALL  0x006
#define REG_ID         0x010 /* bit 14 is set on the ES2839 */
#define REG_CTRL       0x014
#define REG_GPIO       0x154
#define REG_RATE       0x15a

#define CTRL_HOLD      0x0010 /* stop the codec and clear the FIFOs */

#define GPIO_OFF_HOOK  0x0040
#define GPIO_LINE_FREE 0x0200 /* input: no other device is using the line */
#define GPIO_SPEAKER   0x0800

/* Interrupt enable and status registers */
#define INT_RING 0x01
#define INT_FIFO 0x02

#define RING_CLOCK 32000.0
#define FIFO_SIZE  512

typedef struct teledrive_t {
    uint16_t io_base;
    uint8_t  pci_regs[256];
    uint8_t  pci_slot;
    uint8_t  irq_state;

    uint16_t index;
    uint16_t regs[256];
    uint16_t codec_index;
    uint16_t codec_data;
    uint16_t codec_regs[64];
    uint8_t  int_enable;
    uint8_t  int_status;
    uint8_t  ring_state;

    uint16_t tx_fifo[FIFO_SIZE];
    uint16_t rx_fifo[FIFO_SIZE];
    uint16_t tx_latch;
    uint16_t tx_rd;
    uint16_t tx_count;
    uint16_t rx_rd;
    uint16_t rx_count;

    modem_daa_t *daa;
} teledrive_t;

#ifdef ENABLE_TELEDRIVE_LOG
int teledrive_do_log = ENABLE_TELEDRIVE_LOG;

static void
teledrive_log(const char *fmt, ...)
{
    va_list ap;

    if (teledrive_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define teledrive_log(fmt, ...)
#endif

static void
teledrive_update_irq(teledrive_t *dev)
{
    if (dev->rx_count && (dev->rx_count >= dev->regs[REG_THRESHOLD >> 1]))
        dev->int_status |= INT_FIFO;
    else
        dev->int_status &= ~INT_FIFO;

    if (dev->int_status & dev->int_enable)
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
    else if (dev->irq_state)
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
}

static void
teledrive_sample(void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;
    int16_t      tx  = 0;
    int16_t      rx;

    if (dev->tx_count) {
        tx         = dev->tx_fifo[dev->tx_rd];
        dev->tx_rd = (dev->tx_rd + 1) % FIFO_SIZE;
        dev->tx_count--;
    } else
        teledrive_log("TeleDrive: Transmit underrun, %d received\n", dev->rx_count);

    modem_daa_sample(dev->daa, tx, &rx);

    if (dev->rx_count < FIFO_SIZE) {
        dev->rx_fifo[(dev->rx_rd + dev->rx_count) % FIFO_SIZE] = rx;
        dev->rx_count++;
    } else
        teledrive_log("TeleDrive: Receive overrun\n");
    teledrive_update_irq(dev);
}

static void
teledrive_ring(void *priv, int state)
{
    teledrive_t *dev = (teledrive_t *) priv;

    if (state == dev->ring_state)
        return;
    dev->ring_state = state;

    dev->regs[(state ? REG_RING_RISE : REG_RING_FALL) >> 1] = (uint16_t) (uint64_t) ((tsc * RING_CLOCK) / cpuclock);
    if (state) {
        dev->int_status |= INT_RING;
        teledrive_update_irq(dev);
    }
}

static void
teledrive_update_rate(teledrive_t *dev)
{
    static const double rates[16] = {
        [0x01] = 72000.0 / 7.0,
        [0x02] = 9600.0,
        [0x03] = 9000.0,
        [0x04] = 8400.0,
        [0x05] = 57600.0 / 7.0,
        [0x06] = 7200.0,
        [0x0b] = 8000.0
    };

    modem_daa_set_rate(dev->daa, rates[dev->regs[REG_RATE >> 1] >> 12]);
}

static void
teledrive_update_ctrl(teledrive_t *dev)
{
    if (dev->regs[REG_CTRL >> 1] & CTRL_HOLD) {
        modem_daa_set_running(dev->daa, 0);

        /* Drivers only write as much as they have read, so there has to be
           enough in the transmit FIFO to last until the first interrupt is handled. */
        memset(dev->tx_fifo, 0, sizeof(dev->tx_fifo));
        dev->tx_rd    = 0;
        dev->tx_count = dev->regs[REG_THRESHOLD >> 1] * 2;
        if (dev->tx_count > (FIFO_SIZE / 2))
            dev->tx_count = FIFO_SIZE / 2;
        dev->rx_rd = dev->rx_count = 0;
        teledrive_update_irq(dev);
    } else
        modem_daa_set_running(dev->daa, 1);
}

static uint8_t
teledrive_read(uint16_t addr, void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;
    uint8_t      ret = 0x00;
    uint16_t     val;

    switch (addr & 0x0f) {
        case 0x00:
            ret = dev->index;
            break;

        case 0x01:
            ret = dev->index >> 8;
            break;

        case 0x02 ... 0x03:
            val = dev->regs[dev->index >> 1];
            if (dev->index == REG_GPIO)
                val |= GPIO_LINE_FREE;
            ret = (addr & 1) ? (val >> 8) : val;
            break;

        case 0x04: /* receive FIFO */
            if (dev->rx_count)
                ret = dev->rx_fifo[dev->rx_rd];
            break;

        case 0x05:
            if (dev->rx_count) {
                ret        = dev->rx_fifo[dev->rx_rd] >> 8;
                dev->rx_rd = (dev->rx_rd + 1) % FIFO_SIZE;
                dev->rx_count--;
                teledrive_update_irq(dev);
            }
            break;

        case 0x06: /* receive FIFO word count */
            ret = dev->rx_count;
            break;

        case 0x07:
            ret = dev->rx_count >> 8;
            break;

        case 0x08: /* codec register index; bit 0 is set while busy */
            ret = dev->codec_index & 0xfe;
            break;

        case 0x0a:
            ret = dev->codec_data;
            break;

        case 0x0b:
            ret = dev->codec_data >> 8;
            break;

        case 0x0c:
            ret = dev->int_enable;
            break;

        case 0x0e:
            ret = dev->int_status;
            break;

        default:
            break;
    }

    return ret;
}

static void
teledrive_write(uint16_t addr, uint8_t val, void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;
    uint16_t    *reg;

    addr &= 0x0f;
    if ((addr != 0x04) && (addr != 0x05)) /* don't log the FIFO */
        teledrive_log("TeleDrive: write(%X, %02X) index %03X\n", addr, val, dev->index);

    switch (addr) {
        case 0x00:
            dev->index = (dev->index & 0x0100) | (val & 0xfe);
            break;

        case 0x01:
            dev->index = (dev->index & 0x00fe) | ((val & 0x01) << 8);
            break;

        case 0x02:
            if ((dev->index == REG_ID) || (dev->index == REG_RING_RISE) || (dev->index == REG_RING_FALL))
                break;
            reg  = &dev->regs[dev->index >> 1];
            *reg = (*reg & 0xff00) | val;

            if (dev->index == REG_CTRL)
                teledrive_update_ctrl(dev);
            else if (dev->index == REG_GPIO)
                modem_daa_set_hook(dev->daa, val & GPIO_OFF_HOOK);
            break;

        case 0x03:
            if ((dev->index == REG_ID) || (dev->index == REG_RING_RISE) || (dev->index == REG_RING_FALL))
                break;
            reg  = &dev->regs[dev->index >> 1];
            *reg = (*reg & 0x00ff) | (val << 8);

            if (dev->index == REG_RATE)
                teledrive_update_rate(dev);
            else if (dev->index == REG_GPIO)
                modem_daa_set_speaker(dev->daa, (*reg & GPIO_SPEAKER) ? MODEM_DAA_SPEAKER_MAX : 0);
            break;

        case 0x04: /* transmit FIFO */
            dev->tx_latch = val;
            break;

        case 0x05:
            if (dev->tx_count < FIFO_SIZE) {
                dev->tx_fifo[(dev->tx_rd + dev->tx_count) % FIFO_SIZE] = dev->tx_latch | (val << 8);
                dev->tx_count++;
            }
            break;

        case 0x08: /* codec register index; writes are done right away, so never busy */
            dev->codec_index = val;
            if (val & 0x80)
                dev->codec_data = dev->codec_regs[(val & 0x7e) >> 1];
            else
                dev->codec_regs[(val & 0x7e) >> 1] = dev->codec_data;
            break;

        case 0x0a:
            dev->codec_data = (dev->codec_data & 0xff00) | val;
            break;

        case 0x0b:
            dev->codec_data = (dev->codec_data & 0x00ff) | (val << 8);
            break;

        case 0x0c:
            dev->int_enable = val & (INT_FIFO | INT_RING);
            teledrive_update_irq(dev);
            break;

        case 0x0e: /* clear ring interrupt by writing 0 */
            dev->int_status &= val | ~INT_RING;
            teledrive_update_irq(dev);
            break;

        default:
            break;
    }
}

static void
teledrive_remap(teledrive_t *dev)
{
    if (dev->io_base)
        io_removehandler(dev->io_base, 16, teledrive_read, NULL, NULL, teledrive_write, NULL, NULL, dev);

    /* The function has to be enabled and in D0. */
    dev->io_base = 0;
    if ((dev->pci_regs[0x04] & 0x01) && !(dev->pci_regs[0xc4] & 0x03))
        dev->io_base = (dev->pci_regs[0x11] << 8) | (dev->pci_regs[0x10] & 0xf0);
    teledrive_log("TeleDrive: remap(%04X)\n", dev->io_base);

    if (dev->io_base)
        io_sethandler(dev->io_base, 16, teledrive_read, NULL, NULL, teledrive_write, NULL, NULL, dev);
}

/* Reset everything but the PCI configuration. */
static void
teledrive_reset_chip(teledrive_t *dev)
{
    dev->index = dev->codec_index = dev->codec_data = 0;
    dev->int_enable = dev->int_status = dev->ring_state = 0;
    memset(dev->regs, 0, sizeof(dev->regs));
    memset(dev->codec_regs, 0, sizeof(dev->codec_regs));
    dev->regs[REG_THRESHOLD >> 1] = 0x0030;
    dev->regs[REG_CTRL >> 1]      = CTRL_HOLD;
    dev->regs[REG_RATE >> 1]      = 0x6909;

    modem_daa_set_hook(dev->daa, 0);
    modem_daa_set_speaker(dev->daa, 0);
    teledrive_update_rate(dev);
    teledrive_update_ctrl(dev);
}

static uint8_t
teledrive_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const teledrive_t *dev = (teledrive_t *) priv;

    return func ? 0xff : dev->pci_regs[addr & 0xff];
}

static void
teledrive_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;
    uint8_t      old;

    if (func)
        return;

    teledrive_log("TeleDrive: pci_write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case 0x04: /* no bus mastering */
            dev->pci_regs[addr] = val & 0x01;
            teledrive_remap(dev);
            break;

        case 0x05:
            dev->pci_regs[addr] = val & 0x01;
            break;

        case 0x10:
            dev->pci_regs[addr] = (val & 0xf0) | 0x01;
            teledrive_remap(dev);
            break;

        case 0x11:
            dev->pci_regs[addr] = val;
            teledrive_remap(dev);
            break;

        case 0x3c:
            dev->pci_regs[addr] = val;
            break;

        case 0xc4: /* power management control/status */
            old                 = dev->pci_regs[addr];
            dev->pci_regs[addr] = val & 0x03;
            if ((old & 0x03) == 0x03 && !(val & 0x03))
                teledrive_reset_chip(dev);
            teledrive_remap(dev);
            break;

        case 0xc5:
            dev->pci_regs[addr] = val & 0x01; /* nothing sets the PME status */
            break;

        default:
            break;
    }
}

static void
teledrive_reset(void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00] = dev->pci_regs[0x2c] = 0x5d;
    dev->pci_regs[0x01] = dev->pci_regs[0x2d] = 0x12;
    dev->pci_regs[0x02]                       = 0x38;
    dev->pci_regs[0x03]                       = 0x28;
    dev->pci_regs[0x06]                       = 0x10;
    dev->pci_regs[0x07]                       = 0x02;
    dev->pci_regs[0x08]                       = 0x01;
    dev->pci_regs[0x0a]                       = 0x80;
    dev->pci_regs[0x0b]                       = 0x07;
    dev->pci_regs[0x10]                       = 0x01;
    dev->pci_regs[0x2e]                       = 0x32;
    dev->pci_regs[0x2f]                       = 0x04;
    dev->pci_regs[0x34]                       = 0xc0;
    dev->pci_regs[0x3d]                       = PCI_INTA;

    /* Power management capability: D2, PME# from all supported states. */
    dev->pci_regs[0xc0] = 0x01;
    dev->pci_regs[0xc2] = 0x02;
    dev->pci_regs[0xc3] = 0xec;

    teledrive_remap(dev);
    teledrive_reset_chip(dev);
    modem_daa_reset_line(dev->daa);
}

static void
teledrive_speed_changed(void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;

    modem_daa_speed_changed(dev->daa);
}

static const modem_daa_callbacks_t teledrive_daa_callbacks = {
    .sample = teledrive_sample,
    .ring   = teledrive_ring
};

static void *
teledrive_init(UNUSED(const device_t *info))
{
    teledrive_t *dev = calloc(1, sizeof(teledrive_t));

    teledrive_log("TeleDrive: init()\n");

    dev->daa = modem_daa_init(MODEM_DAA_DISCRETE, 7200.0, &teledrive_daa_callbacks, dev);

    pci_add_card(PCI_ADD_NORMAL, teledrive_pci_read, teledrive_pci_write, dev, &dev->pci_slot);

    teledrive_reset(dev);

    return dev;
}

static void
teledrive_close(void *priv)
{
    teledrive_t *dev = (teledrive_t *) priv;

    teledrive_log("TeleDrive: close()\n");

    modem_daa_close(dev->daa);
    free(dev);
}

static const device_config_t teledrive_config[] = {
  // clang-format off
/* Drivers never settle on a V.90 rate: they keep trying faster ones and dropping back,
   which leaves the line several times slower than V.34. */
#define SOFTMODEM_DEFAULT_STANDARD MODEM_SOUND_STD_V34
#include <86box/modem/modem_softmodem_config.h>
    { .name = "", .description = "", .type = CONFIG_END }
  // clang-format on
};

const device_t teledrive_device = {
    .name          = "ESS TeleDrive (ES2838)",
    .internal_name = "teledrive",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = teledrive_init,
    .close         = teledrive_close,
    .reset         = teledrive_reset,
    .available     = NULL,
    .speed_changed = teledrive_speed_changed,
    .force_redraw  = NULL,
    .config        = teledrive_config
};
