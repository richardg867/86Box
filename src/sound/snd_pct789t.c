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
 *          The controller is little more than a pair of sample FIFOs
 *          between the PCI bus and a Silicon Labs Si3034-compatible DAA,
 *          so the actual modem runs in the guest's driver. The modem
 *          function of the C-Media CMI8738 is the same thing with another
 *          register layout.
 *
 *          There is no public documentation; this was worked out from the
 *          PCTel drivers for Linux (0.9.7) and Windows (8.00). The DAA
 *          registers are those of the Silicon Labs Si3034.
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
#include <86box/video.h>
#include <86box/snd_pct789t.h>
#include <86box/plat_unused.h>
#include <86box/modem/modem_common.h>
#include <86box/modem/modem_ppp.h>
#include <86box/modem/modem_softmodem.h>
#include <86box/modem/modem_sound.h>

enum {
    /* [16] = onboard flag
       [15:0] = PCI device ID */
    PCTEL_PCT789T_7891    = 0x7891,
    PCTEL_PCT789T_ONBOARD = 0x10000,
    PCTEL_CMI8738         = 0x0211
};

/* Registers, as numbered by the PCT789T. */
enum {
    PCT789T_FIFO  = 0, /* sample FIFOs */
    PCT789T_CTRL  = 1, /* write: control; read: interrupt status */
    PCT789T_GPIO  = 2, /* hook, speaker and ring */
    PCT789T_SIZE  = 3, /* write: buffer size; read: missed interrupt count */
    PCT789T_CLOCK = 5  /* DAA master clock */
};

/* PCT789T_CTRL write */
#define CTRL_RUN    0x0080
#define CTRL_IRQ_EN 0x0040
#define CTRL_REWIND 0x0020

/* PCT789T_CTRL read */
#define STATUS_IRQ     0x0004
#define STATUS_OVERRUN 0x0003 /* one bit per direction */

/* PCT789T_GPIO */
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

    uint8_t  daa_regs[32];
    uint8_t  off_hook;
    uint16_t on_hook_delay;
    uint8_t  ringing;
    uint64_t ring_start;
    double   rate;

    modem_softmodem_t *softmodem;
    pc_timer_t         timer;
    uint64_t           timer_latch;

    int16_t    out_l;
    int16_t    out_r;
    int        sound_pos;
    int32_t    buffer[SOUNDBUFLEN * 2];
    void      *src;
    const int *sound_clock;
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

static void
pct789t_update_sound(pct789t_t *dev)
{
    int clk = SOUND_CLOCK(dev->sound_clock, sound_pos_global);

    for (; dev->sound_pos < clk; dev->sound_pos++) {
        dev->buffer[dev->sound_pos * 2]     = dev->out_l;
        dev->buffer[dev->sound_pos * 2 + 1] = dev->out_r;
    }
}

static void
pct789t_get_buffer(int32_t *buffer, uint16_t len, void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;

    pct789t_update_sound(dev);

    for (int c = 0; c < len * 2; c++)
        buffer[c] += dev->buffer[c] / 2;

    dev->sound_pos = 0;
}

static void
pct789t_gpi(void *priv, uint16_t gpi)
{
    pct789t_t *dev = (pct789t_t *) priv;

    uint8_t ringing = !!(gpi & 0x0002);

    if (ringing && !dev->ringing)
        dev->ring_start = tsc;
    dev->ringing = ringing;
}

/* The ring detector follows the 20 Hz ring signal, also while the sample clock is stopped. */
static int
pct789t_ring_detect(const pct789t_t *dev)
{
    return dev->ringing && (((uint32_t) (((tsc - dev->ring_start) * 40.0) / cpuclock)) & 1);
}

static int
pct789t_wants_off_hook(const pct789t_t *dev)
{
    /* The DAA is held in reset without a clock. */
    if (!(dev->ctrl & CTRL_RUN))
        return 0;

    /* Through register 5 (OH), or the hook pin if register 5 allows it (OHE). */
    return (dev->daa_regs[0x05] & 0x01) || ((dev->daa_regs[0x05] & 0x02) && !(dev->gpio & GPIO_HOOK));
}

static void
pct789t_set_hook(pct789t_t *dev, int off_hook)
{
    if (dev->off_hook != off_hook) {
        pct789t_log("PCT789T: %s-hook\n", off_hook ? "Off" : "On");
        dev->off_hook = off_hook;
        softmodem_set_gpo(dev->softmodem, off_hook);
    }
    dev->on_hook_delay = 0;
}

static void
pct789t_daa_update_rate(pct789t_t *dev)
{
    /* The CMI8738 feeds the DAA half the clock, which its driver makes up for
       with the first PLL. */
    double freq = (dev->type == PCTEL_CMI8738) ? 9216000.0 : 18432000.0;

    freq = (freq * (dev->daa_regs[0x08] + 1)) / (dev->daa_regs[0x07] + 1);
    freq = (freq * ((dev->daa_regs[0x09] & 0x0f) + 1)) / ((dev->daa_regs[0x09] >> 4) + 1);
    if (dev->daa_regs[0x0a] & 0x01) /* CGM */
        freq = (freq * 16.0) / 25.0;
    freq /= 5120.0;

    /* Ignore what comes out of a partially programmed PLL. */
    if ((freq < 7200.0) || (freq > 16000.0) || (freq == dev->rate))
        return;

    pct789t_log("PCT789T: Sample rate %.2f Hz\n", freq);
    pct789t_update_sound(dev);
    dev->rate = freq;
    pct789t_speed_changed(dev);
    softmodem_set_rate(dev->softmodem, (uint32_t) (freq + 0.5));
}

static void
pct789t_daa_reset(pct789t_t *dev)
{
    memset(dev->daa_regs, 0, sizeof(dev->daa_regs));
    dev->daa_regs[0x02] = 0x03;
    dev->daa_regs[0x06] = 0x70;
    dev->daa_regs[0x0b] = 0x12; /* system side; drivers check for bits 7:4 = 1 */
    dev->daa_regs[0x0d] = 0x4c; /* line side, international part */
    dev->daa_regs[0x10] = 0x08;
}

static uint8_t
pct789t_daa_read(pct789t_t *dev, uint8_t reg)
{
    uint8_t ret = dev->daa_regs[reg];

    switch (reg) {
        case 0x05: /* DAA Control 1 */
            ret &= ~0x64;
            if (dev->ringing)
                ret |= 0x04 | (pct789t_ring_detect(dev) ? 0x20 : 0x40); /* RDT, RDTP, RDTN */
            break;

        case 0x0c: /* Line Side Status */
            ret = 0x00;
            if (!(dev->daa_regs[0x06] & 0x18)) { /* not powered down */
                ret |= 0x40; /* FDT */
                if (dev->off_hook)
                    ret |= 0x04; /* LCS: about 24 mA */
            }
            break;

        default:
            break;
    }

    return ret;
}

/* Handle a secondary frame, returning what the DAA sends back in it. */
static uint16_t
pct789t_daa_frame(pct789t_t *dev, uint16_t val)
{
    uint8_t reg = (val >> 8) & 0x1f;

    if (val & FRAME_READ) {
        val = (val & 0xff00) | pct789t_daa_read(dev, reg);
        pct789t_log("PCT789T: daa_read(%02X) = %02X\n", reg, val & 0xff);
        return val;
    }

    pct789t_log("PCT789T: daa_write(%02X, %02X)\n", reg, val & 0xff);

    switch (reg) {
        case 0x01: /* Control 1 */
            if (val & 0x80) { /* SR */
                pct789t_daa_reset(dev);
                break;
            }
            dev->daa_regs[reg] = val;
            break;

        case 0x07 ... 0x0a: /* PLL */
            dev->daa_regs[reg] = val;
            pct789t_daa_update_rate(dev);
            break;

        case 0x00:
        case 0x0b ... 0x0d: /* read-only */
            break;

        default:
            dev->daa_regs[reg] = val;
            break;
    }

    return val;
}

static int16_t
pct789t_aout(int16_t sample, uint8_t level)
{
    switch (level) {
        default:
        case 0x00: /* -20 dB */
            return sample;
        case 0x01: /* -32 dB */
            return sample >> 2;
        case 0x02: /* mute */
            return 0;
        case 0x03: /* -26 dB */
            return sample >> 1;
    }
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
pct789t_poll(void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    uint16_t   tx  = dev->tx_fifo[dev->pos];
    int16_t    tx_sample;
    int16_t    rx_sample = 0;

    timer_advance_u64(&dev->timer, dev->timer_latch);
    pct789t_update_sound(dev);

    /* Drivers toggle the hook enable in back to back register writes as a
       workaround for some DAA problem, which a relay is too slow to follow. */
    if (pct789t_wants_off_hook(dev))
        pct789t_set_hook(dev, 1);
    else if (dev->off_hook && (++dev->on_hook_delay >= 80))
        pct789t_set_hook(dev, 0);

    /* Primary frame: exchange a sample with the line. */
    tx_sample = (int16_t) (tx & ~FRAME_SECONDARY);
    softmodem_sample(dev->softmodem, tx_sample, &rx_sample);
    if (dev->ringing && !dev->off_hook) /* the ring detector also drives the received data to full scale */
        rx_sample = pct789t_ring_detect(dev) ? 32767 : -32768;
    pct789t_advance(dev, rx_sample);

    /* Secondary frame, in the same sample period. */
    if (tx & FRAME_SECONDARY)
        pct789t_advance(dev, pct789t_daa_frame(dev, dev->tx_fifo[dev->pos]));

    /* Play the DAA's call progress output, one channel per path. */
    if (dev->off_hook && (dev->gpio & GPIO_SPEAKER)) {
        uint8_t levels = dev->daa_regs[0x06];

        dev->out_l = pct789t_aout(tx_sample, ((levels >> 5) & 0x02) | ((levels >> 1) & 0x01)); /* ATM */
        dev->out_r = pct789t_aout(rx_sample, ((levels >> 4) & 0x02) | (levels & 0x01));        /* ARM */
    } else
        dev->out_l = dev->out_r = 0;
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

    if ((val ^ dev->ctrl) & CTRL_RUN) {
        if (val & CTRL_RUN)
            timer_set_delay_u64(&dev->timer, dev->timer_latch);
        else {
            timer_disable(&dev->timer);
            pct789t_update_sound(dev);
            dev->out_l = dev->out_r = 0;
            pct789t_set_hook(dev, 0);
        }
    }

    dev->ctrl = val;
    pct789t_update_irq(dev);
}

static uint16_t
pct789t_read_reg(pct789t_t *dev, uint8_t reg)
{
    uint16_t ret = 0x0000;

    switch (reg) {
        case PCT789T_FIFO:
            ret = dev->rx_fifo[dev->rx_ptr];
            if (++dev->rx_ptr >= (dev->buf_size * 2))
                dev->rx_ptr = 0;
            return ret; /* don't log */

        case PCT789T_CTRL:
            ret         = dev->status;
            dev->status = 0;
            pct789t_update_irq(dev);
            return ret;

        case PCT789T_GPIO:
            ret = dev->gpio & ~GPIO_RING;
            if (!pct789t_ring_detect(dev))
                ret |= GPIO_RING;
            /* Chip ID, checked by the Windows 9x driver. */
            if (dev->type == PCTEL_CMI8738)
                ret = (ret & 0x00ff) | 0x2c00;
            break;

        case PCT789T_SIZE:
            ret              = dev->missed_irqs;
            dev->missed_irqs = 0;
            break;

        default:
            break;
    }

    return ret;
}

static void
pct789t_write_reg(pct789t_t *dev, uint8_t reg, uint16_t val)
{
    if (reg != PCT789T_FIFO)
        pct789t_log("PCT789T: write_reg(%d, %04X)\n", reg, val);

    switch (reg) {
        case PCT789T_FIFO:
            dev->tx_fifo[dev->tx_ptr] = val;
            if (++dev->tx_ptr >= (dev->buf_size * 2))
                dev->tx_ptr = 0;
            break;

        case PCT789T_CTRL:
            pct789t_write_ctrl(dev, val);
            break;

        case PCT789T_GPIO:
            dev->gpio = val;
            break;

        case PCT789T_SIZE:
            /* The high byte is 20h, or A0h when shutting down. */
            dev->buf_size = val & 0xff;
            if (!dev->buf_size)
                dev->buf_size = 1;
            if (dev->pos >= (dev->buf_size * 2))
                dev->pos = 0;
            if (dev->tx_ptr >= (dev->buf_size * 2))
                dev->tx_ptr = 0;
            if (dev->rx_ptr >= (dev->buf_size * 2))
                dev->rx_ptr = 0;
            break;

        case PCT789T_CLOCK:
            /* Drivers always write the same value. */
            dev->clock = val;
            break;

        default:
            break;
    }
}

/* Find the PCT789T register for a port, or -1 for the index register. */
static int
pct789t_decode(const pct789t_t *dev, uint16_t addr, int write)
{
    static const int8_t cmi8738_regs[2][8] = {
        { PCT789T_FIFO, PCT789T_CTRL, PCT789T_GPIO, PCT789T_SIZE, 7, 7, 7, 7 },
        { PCT789T_FIFO, PCT789T_CTRL, PCT789T_GPIO, PCT789T_CLOCK, PCT789T_SIZE, 7, 7, 7 }
    };

    addr &= 0x3e;

    /* The CMI8738 has all registers mapped directly, one per dword. */
    if (dev->type == PCTEL_CMI8738)
        return (addr & 0x22) ? 7 : cmi8738_regs[write][addr >> 2];

    switch (addr) {
        case 0x00:
            return dev->index;
        case 0x04:
            return -1;
        default:
            return 7;
    }
}

static uint16_t
pct789t_readw(uint16_t addr, void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    int        reg = pct789t_decode(dev, addr, 0);

    return (reg < 0) ? dev->index : pct789t_read_reg(dev, reg);
}

static void
pct789t_writew(uint16_t addr, uint16_t val, void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;
    int        reg = pct789t_decode(dev, addr, 1);

    if (reg < 0)
        dev->index = val & 0x07;
    else
        pct789t_write_reg(dev, reg, val);
}

static void
pct789t_remap(pct789t_t *dev)
{
    if (dev->io_base)
        io_removehandler(dev->io_base, 64, NULL, pct789t_readw, NULL, NULL, pct789t_writew, NULL, dev);

    /* The function has to be enabled and in D0. */
    dev->io_base = 0;
    if ((dev->pci_regs[0x04] & 0x01) && !(dev->pci_regs[0x44] & 0x03))
        dev->io_base = (dev->pci_regs[0x11] << 8) | (dev->pci_regs[0x10] & 0xc0);
    pct789t_log("PCT789T: remap(%04X)\n", dev->io_base);

    if (dev->io_base)
        io_sethandler(dev->io_base, 64, NULL, pct789t_readw, NULL, NULL, pct789t_writew, NULL, dev);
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
    dev->clock       = 0;
    dev->buf_size    = 24;
    dev->pos = dev->tx_ptr = dev->rx_ptr = 0;
    dev->rx_latch                        = 0;
    memset(dev->tx_fifo, 0, sizeof(dev->tx_fifo));
    memset(dev->rx_fifo, 0, sizeof(dev->rx_fifo));

    pct789t_daa_reset(dev);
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
    softmodem_reset(dev->softmodem);
}

void
pct789t_speed_changed(void *priv)
{
    pct789t_t *dev = (pct789t_t *) priv;

    dev->timer_latch = (uint64_t) ((double) TIMER_USEC * (1000000.0 / dev->rate));
    sound_source_set_rate(dev->src, dev->rate);
}

static void *
pct789t_init_common(uint32_t type, uint8_t int_pin, uint8_t *pci_slot)
{
    pct789t_t *dev = calloc(1, sizeof(pct789t_t));

    dev->type     = type;
    dev->int_pin  = int_pin;
    dev->pci_slot = pci_slot ? pci_slot : &dev->own_slot;
    dev->rate     = 7200.0;
    pct789t_log("PCT789T: init(%04X)\n", dev->type);

    dev->softmodem = softmodem_init(pct789t_gpi, dev);
    /* Without any signal past 4 kHz, the CMI8738 driver only trains at V.90 if it happens
       to start sampling at the right point between two symbols. */
    softmodem_set_wide_rolloff(dev->softmodem, true);
    softmodem_set_rate(dev->softmodem, (uint32_t) dev->rate);

    timer_add(&dev->timer, pct789t_poll, dev, 0);

    dev->src = sound_source_add_stream(I_NORMAL, pct789t_get_buffer, dev);
    sound_source_set_label(dev->src, "Modem");
    dev->sound_clock = sound_source_get_pos_ptr(dev->src);
    pct789t_speed_changed(dev);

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

    timer_disable(&dev->timer);
    sound_source_remove(dev->src);
    softmodem_close(dev->softmodem);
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

static const device_config_t pct789t_onboard_config[] = {
  // clang-format off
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
    .local         = PCTEL_PCT789T_ONBOARD | PCTEL_PCT789T_7891,
    .init          = pct789t_init,
    .close         = pct789t_close,
    .reset         = pct789t_reset,
    .available     = NULL,
    .speed_changed = pct789t_speed_changed,
    .force_redraw  = NULL,
    .config        = pct789t_onboard_config
};
