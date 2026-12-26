/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Smart Link SmartPCI PCI softmodem emulation.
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
#include <86box/snd_ac97.h>
#include <86box/sound.h>
#include <86box/timer.h>
#include <86box/plat_unused.h>
#include <86box/modem/modem_common.h>
#include <86box/modem/modem_ppp.h>
#include <86box/modem/modem_sound.h>

/* Both are AC-Link controllers for the same codec as the riser cards. */
enum {
    SMARTLINK_SL1500 = 0x11313400, /* Philips UCB1500 */
    SMARTLINK_SL1800 = 0x163c5459  /* ALi M5459 */
};

enum {
    DMA_OUT = 0,
    DMA_IN  = 1
};

/* SL1500 I/O registers */
#define UCB_DATA         0x00
#define UCB_INDEX        0x02
#define UCB_DMA_STATUS   0x04
#define UCB_GPIO_STATUS  0x0c

/* SL1500 indexed registers */
#define UCB_IN_DMA       0x18 /* descriptor table address, state, command */
#define UCB_OUT_DMA      0x1c
#define UCB_IN_COUNT     0x38 /* and block number after each */
#define UCB_OUT_COUNT    0x3c
#define UCB_DMA_INT_EN   0x5e
#define UCB_AC97_CMD     0xc8
#define UCB_AC97_CTRL    0xc9
#define UCB_AC97_DATA    0xca
#define UCB_AC97_GPO     0xcd
#define UCB_GPIO_INT_EN  0xd3
#define UCB_AC97_READY   0xd5

#define UCB_CMD_READ     0x0100
#define UCB_CMD_BUSY     0x0200
#define UCB_CTRL_RESET   0x0002
#define UCB_CTRL_READY   0x0004

#define UCB_DMA_START    0x0004
#define UCB_DMA_ABORT    0x0010
#define UCB_DMA_RESET    0x0020
#define UCB_DMA_ACTIVE   0x0100
#define UCB_DMA_ABORTED  0x1000
#define UCB_DESC_IRQ     0x00400000
#define UCB_DESC_LINK    0x80000000

/* SL1800 registers */
#define ALI_CTRL         0x00
#define ALI_DMA_CTRL     0x08 /* start bits, then pause bits in the last byte */
#define ALI_FIFO_CTRL    0x0c
#define ALI_INT_EN       0x14
#define ALI_INT_STATUS   0x18
#define ALI_AC97_CMD     0x20
#define ALI_AC97_DATA    0x24
#define ALI_AC97_GPO     0x28
#define ALI_AC97_STATUS  0x38
#define ALI_OUT_DMA      0x40
#define ALI_IN_DMA       0x50

#define ALI_INT_GPIO     0x10
#define ALI_DMA_RUNNING  0x01
#define ALI_DMA_STOPPED  0x02
#define ALI_DMA_LAST     0x04
#define ALI_DMA_IRQ      0x08
#define ALI_DMA_RESET    0x02
#define ALI_DMA_IRQ_EN   0x10
#define ALI_DESC_IRQ     0x80000000

typedef struct smartlink_dma_t {
    uint32_t table;
    uint32_t entry;  /* SL1500: address of the next descriptor */
    uint32_t addr;
    uint32_t size;
    uint32_t pos;
    uint8_t  loaded;
    uint8_t  running;
    uint8_t  irq;    /* interrupt at the end of this block */
    uint8_t  block;
    uint8_t  last;   /* SL1800: last valid block */
    uint8_t  status; /* SL1800 */
    uint8_t  ctrl;   /* SL1800 */
    uint16_t cmd;    /* SL1500 */
} smartlink_dma_t;

typedef struct smartlink_t {
    uint32_t type;
    uint16_t io_base;
    uint8_t  pci_regs[256];
    uint8_t  pci_slot;
    uint8_t  irq_state;

    uint8_t  index;
    uint16_t indexed[256]; /* SL1500 */
    uint8_t  regs[256];    /* SL1800 */
    uint8_t  gpio_int;
    uint32_t dma_int;

    smartlink_dma_t dma[2];

    ac97_codec_t *codec;
    pc_timer_t    timer;
    uint64_t      timer_latch;
    mem_mapping_t mmio_mapping;

    int16_t    out_l;
    int16_t    out_r;
    int        sound_pos;
    int32_t    buffer[SOUNDBUFLEN * 2];
    void      *src;
    const int *sound_clock;
} smartlink_t;

#ifdef ENABLE_SMARTLINK_LOG
int smartlink_do_log = ENABLE_SMARTLINK_LOG;

static void
smartlink_log(const char *fmt, ...)
{
    va_list ap;

    if (smartlink_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define smartlink_log(fmt, ...)
#endif

static void
smartlink_update_irq(smartlink_t *dev)
{
    int irq;

    if (dev->type == SMARTLINK_SL1500) {
        irq = ((dev->dma_int & 0x00000008) && (dev->indexed[UCB_DMA_INT_EN] & 0x0001))
            || ((dev->dma_int & 0x00080000) && (dev->indexed[UCB_DMA_INT_EN] & 0x8000))
            || (dev->gpio_int && (dev->indexed[UCB_GPIO_INT_EN] & 0x0008));
    } else {
        irq = dev->gpio_int && (dev->regs[ALI_INT_EN] & ALI_INT_GPIO);
        for (int i = 0; i < 2; i++)
            irq |= (dev->dma[i].status & ALI_DMA_IRQ) && (dev->dma[i].ctrl & ALI_DMA_IRQ_EN);
    }

    if (irq)
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
    else if (dev->irq_state)
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
}

static void
smartlink_gpi_change(void *priv, uint16_t changed)
{
    smartlink_t *dev = (smartlink_t *) priv;

    /* The codec only signals an interrupt for the pins it was told to. */
    if (changed & dev->codec->regs[0x52 >> 1]) {
        dev->gpio_int = 1;
        smartlink_update_irq(dev);
    }
}

static void
smartlink_update_sound(smartlink_t *dev)
{
    int clk = SOUND_CLOCK(dev->sound_clock, sound_pos_global);

    for (; dev->sound_pos < clk; dev->sound_pos++) {
        dev->buffer[dev->sound_pos * 2]     = dev->out_l;
        dev->buffer[dev->sound_pos * 2 + 1] = dev->out_r;
    }
}

static void
smartlink_get_buffer(int32_t *buffer, uint16_t len, void *priv)
{
    smartlink_t *dev = (smartlink_t *) priv;

    smartlink_update_sound(dev);

    for (int c = 0; c < len * 2; c++)
        buffer[c] += dev->buffer[c] / 2;

    dev->sound_pos = 0;
}

static void
smartlink_speed_changed(void *priv)
{
    smartlink_t *dev  = (smartlink_t *) priv;
    uint32_t     rate = ac97_codec_getrate(dev->codec, 0x40);

    if (!rate)
        return;
    dev->timer_latch = (uint64_t) ((double) TIMER_USEC * (1000000.0 / rate));
    sound_source_set_rate(dev->src, rate);
}

/* Get the current block from the descriptor table. */
static void
smartlink_dma_load(smartlink_t *dev, smartlink_dma_t *dma)
{
    uint32_t desc[2];

    if (dev->type == SMARTLINK_SL1500) {
        /* The table ends with a link back to its start. */
        for (int i = 0; i < 2; i++) {
            dma_bm_read(dma->entry, (uint8_t *) desc, 8, 4);
            if (!(desc[1] & UCB_DESC_LINK))
                break;
            dma->entry = desc[0];
            dma->block = 0;
        }
        dma->entry += 8;
        dma->size = desc[1] & 0xffff;
        dma->irq  = !!(desc[1] & UCB_DESC_IRQ);
    } else {
        dma_bm_read(dma->table + (dma->block << 3), (uint8_t *) desc, 8, 4);
        dma->size = (desc[1] & 0xffff) << 1;
        dma->irq  = !!(desc[1] & ALI_DESC_IRQ);
    }

    dma->addr   = desc[0];
    dma->pos    = 0;
    dma->loaded = 1;
}

static void
smartlink_dma_stop(smartlink_t *dev, int channel)
{
    smartlink_dma_t *dma = &dev->dma[channel];

    dma->running = 0;
    dma->status  = (dma->status & ~ALI_DMA_RUNNING) | ALI_DMA_STOPPED;
    dev->regs[ALI_DMA_CTRL] &= ~((channel == DMA_IN) ? 0x04 : 0x01);

    if (!dev->dma[DMA_OUT].running && !dev->dma[DMA_IN].running) {
        timer_disable(&dev->timer);
        smartlink_update_sound(dev);
        dev->out_l = dev->out_r = 0;
    }
}

static void
smartlink_dma_start(smartlink_t *dev, int channel)
{
    smartlink_dma_t *dma = &dev->dma[channel];

    if (dma->running)
        return;
    dma->running = 1;
    dma->status  = (dma->status & ~(ALI_DMA_STOPPED | ALI_DMA_LAST)) | ALI_DMA_RUNNING;

    if (channel == DMA_IN)
        ac97_codec_modem_rx_start(dev->codec);
    if (!timer_is_enabled(&dev->timer))
        timer_set_delay_u64(&dev->timer, dev->timer_latch);
}

static void
smartlink_dma_reset(smartlink_t *dev, int channel)
{
    smartlink_dma_t *dma = &dev->dma[channel];

    smartlink_dma_stop(dev, channel);
    dma->entry  = dma->table;
    dma->pos    = 0;
    dma->loaded = dma->block = dma->last = 0;
    dma->status = ALI_DMA_STOPPED;
    dma->ctrl   = 0;
}

static void
smartlink_dma_transfer(smartlink_t *dev, int channel, int16_t *sample)
{
    smartlink_dma_t *dma = &dev->dma[channel];

    if (!dma->running || !(dev->pci_regs[0x04] & 0x04))
        return;
    if (!dma->loaded)
        smartlink_dma_load(dev, dma);

    if (dma->pos < dma->size) {
        if (channel == DMA_IN)
            dma_bm_write(dma->addr + dma->pos, (uint8_t *) sample, 2, 2);
        else
            dma_bm_read(dma->addr + dma->pos, (uint8_t *) sample, 2, 2);
        dma->pos += 2;
    }
    if (dma->pos < dma->size)
        return;

    /* End of block. */
    dma->loaded = 0;
    if (dma->irq) {
        dma->status  |= ALI_DMA_IRQ;
        dev->dma_int |= (channel == DMA_IN) ? 0x00000008 : 0x00080000;
    }
    if (dev->type == SMARTLINK_SL1500) {
        dma->block++;
        smartlink_dma_load(dev, dma);
    } else if (dma->block == dma->last) {
        dma->status |= ALI_DMA_LAST;
        smartlink_dma_stop(dev, channel);
    } else {
        dma->block = (dma->block + 1) & 0x1f;
        dma->pos   = 0;
    }
    smartlink_update_irq(dev);
}

static void
smartlink_poll(void *priv)
{
    smartlink_t *dev     = (smartlink_t *) priv;
    int16_t      tx      = 0;
    int16_t      rx      = 0;
    int16_t      aout_tx = 0;
    int16_t      aout_rx = 0;

    timer_advance_u64(&dev->timer, dev->timer_latch);
    smartlink_update_sound(dev);

    smartlink_dma_transfer(dev, DMA_OUT, &tx);
    ac97_codec_modem_sample(dev->codec, tx, &rx, &aout_tx, &aout_rx);
    smartlink_dma_transfer(dev, DMA_IN, &rx);

    /* Play the codec's speaker output, one channel per path. */
    dev->out_l = aout_tx;
    dev->out_r = aout_rx;
}

static void
smartlink_codec_write(smartlink_t *dev, uint8_t reg, uint16_t val)
{
    ac97_codec_writew(dev->codec, reg, val);
    if ((reg & 0x7e) == 0x40)
        smartlink_speed_changed(dev);
}

static uint16_t
sl1500_indexed_read(smartlink_t *dev)
{
    const smartlink_dma_t *in  = &dev->dma[DMA_IN];
    const smartlink_dma_t *out = &dev->dma[DMA_OUT];
    uint16_t               ret = dev->indexed[dev->index];

    switch (dev->index) {
        case UCB_IN_DMA + 2: /* bit 15 is set while a descriptor is being read */
        case UCB_OUT_DMA + 2:
            ret &= 0x7fff;
            break;

        case UCB_IN_DMA + 3:
            ret = in->cmd | (in->running ? UCB_DMA_ACTIVE : 0);
            break;

        case UCB_OUT_DMA + 3:
            ret = out->cmd | (out->running ? UCB_DMA_ACTIVE : 0);
            break;

        case UCB_IN_COUNT: /* bytes received */
            ret = in->pos;
            break;

        case UCB_OUT_COUNT: /* bytes left */
            ret = out->loaded ? (out->size - out->pos) : 0;
            break;

        case UCB_IN_COUNT + 1:
            ret = in->block;
            break;

        case UCB_OUT_COUNT + 1:
            ret = out->block;
            break;

        case UCB_AC97_READY: /* primary codec */
            ret |= 0x0004;
            break;

        default:
            break;
    }

    return ret;
}

static void
sl1500_dma_write(smartlink_t *dev, int channel, uint8_t reg)
{
    smartlink_dma_t *dma  = &dev->dma[channel];
    uint8_t          base = (channel == DMA_IN) ? UCB_IN_DMA : UCB_OUT_DMA;
    uint16_t         val  = dev->indexed[base | reg];

    switch (reg) {
        case 0x02:
            if (val & 0x4000) { /* load the start of the table */
                dma->table = dev->indexed[base] | ((uint32_t) dev->indexed[base | 1] << 16);
                dma->entry = dma->table;
                dma->block = 0;
                smartlink_dma_load(dev, dma);
            }
            break;

        case 0x03:
            dma->cmd = val & 0x00ff;
            if (val & UCB_DMA_ABORT) {
                smartlink_dma_stop(dev, channel);
                dma->cmd |= UCB_DMA_ABORTED;
            } else if (val & UCB_DMA_START)
                smartlink_dma_start(dev, channel);
            else if (val & UCB_DMA_RESET)
                smartlink_dma_stop(dev, channel);
            break;

        default:
            break;
    }
}

/* Called after the high byte of a data write. */
static void
sl1500_indexed_write(smartlink_t *dev)
{
    uint16_t *reg = &dev->indexed[dev->index];

    smartlink_log("SmartLink: indexed_write(%02X, %04X)\n", dev->index, *reg);

    switch (dev->index) {
        case UCB_IN_DMA + 2 ... UCB_IN_DMA + 3:
            sl1500_dma_write(dev, DMA_IN, dev->index & 0x03);
            break;

        case UCB_OUT_DMA + 2 ... UCB_OUT_DMA + 3:
            sl1500_dma_write(dev, DMA_OUT, dev->index & 0x03);
            break;

        case UCB_AC97_CMD:
            if (*reg & UCB_CMD_BUSY) {
                if (*reg & 0x4000) { /* secondary codec */
                    if (*reg & UCB_CMD_READ)
                        dev->indexed[UCB_AC97_DATA] = 0xffff;
                } else if (*reg & UCB_CMD_READ)
                    dev->indexed[UCB_AC97_DATA] = ac97_codec_readw(dev->codec, *reg & 0x7e);
                else
                    smartlink_codec_write(dev, *reg & 0x7e, dev->indexed[UCB_AC97_DATA]);
                *reg &= ~UCB_CMD_BUSY;
            }
            break;

        case UCB_AC97_CTRL:
            if (*reg & UCB_CTRL_RESET) /* warm reset, done right away */
                *reg &= ~UCB_CTRL_RESET;
            *reg |= UCB_CTRL_READY;
            break;

        case UCB_AC97_GPO:
            ac97_codec_setgpo(dev->codec, *reg);
            break;

        case UCB_DMA_INT_EN:
        case UCB_GPIO_INT_EN:
            smartlink_update_irq(dev);
            break;

        default:
            break;
    }
}

static uint8_t
sl1500_read(smartlink_t *dev, uint8_t addr)
{
    uint8_t ret = 0x00;

    switch (addr) {
        case UCB_DATA ... UCB_DATA + 1:
            ret = sl1500_indexed_read(dev) >> ((addr & 1) << 3);
            break;

        case UCB_INDEX:
            ret = dev->index;
            break;

        case UCB_DMA_STATUS ... UCB_DMA_STATUS + 3:
            ret = dev->dma_int >> ((addr & 3) << 3);
            break;

        case UCB_GPIO_STATUS + 3:
            ret = dev->gpio_int;
            break;

        default:
            break;
    }

    return ret;
}

static void
sl1500_write(smartlink_t *dev, uint8_t addr, uint8_t val)
{
    uint16_t *reg = &dev->indexed[dev->index];

    switch (addr) {
        case UCB_DATA:
            *reg = (*reg & 0xff00) | val;
            break;

        case UCB_DATA + 1:
            *reg = (*reg & 0x00ff) | (val << 8);
            sl1500_indexed_write(dev);
            break;

        case UCB_INDEX:
            dev->index = val;
            break;

        case UCB_DMA_STATUS ... UCB_DMA_STATUS + 3:
            dev->dma_int &= ~((uint32_t) val << ((addr & 3) << 3));
            smartlink_update_irq(dev);
            break;

        case UCB_GPIO_STATUS + 3:
            dev->gpio_int &= ~val;
            smartlink_update_irq(dev);
            break;

        default:
            break;
    }
}

static uint8_t
sl1800_read(smartlink_t *dev, uint8_t addr)
{
    const smartlink_dma_t *dma = &dev->dma[(addr & 0x10) ? DMA_IN : DMA_OUT];
    uint8_t                ret = dev->regs[addr];

    switch (addr) {
        case ALI_INT_STATUS:
            ret = dev->gpio_int ? ALI_INT_GPIO : 0x00;
            break;

        case ALI_AC97_STATUS: /* ready for commands, data and GPIO */
            ret = 0x07;
            break;

        case ALI_OUT_DMA ... ALI_OUT_DMA + 0x0f:
        case ALI_IN_DMA ... ALI_IN_DMA + 0x0f:
            switch (addr & 0x0f) {
                case 0x00 ... 0x03:
                    ret = dma->table >> ((addr & 3) << 3);
                    break;

                case 0x04:
                    ret = dma->block;
                    break;

                case 0x05:
                    ret = dma->last;
                    break;

                case 0x06:
                    ret = dma->status;
                    break;

                case 0x08: /* samples transferred */
                    ret = dma->pos >> 1;
                    break;

                case 0x09:
                    ret = dma->pos >> 9;
                    break;

                case 0x0b:
                    ret = dma->ctrl;
                    break;

                default:
                    ret = 0x00;
                    break;
            }
            break;

        default:
            break;
    }

    return ret;
}

static void
sl1800_write(smartlink_t *dev, uint8_t addr, uint8_t val)
{
    int              channel = (addr & 0x10) ? DMA_IN : DMA_OUT;
    smartlink_dma_t *dma     = &dev->dma[channel];
    int              shift   = (addr & 3) << 3;
    uint16_t         data;

    smartlink_log("SmartLink: write(%02X, %02X)\n", addr, val);

    switch (addr) {
        case ALI_CTRL: /* warm reset, done right away */
            dev->regs[addr] = val & ~0x01;
            break;

        case ALI_CTRL + 3: /* reset, done right away */
            dev->regs[addr] = val & ~0x80;
            if (val & 0x80) {
                smartlink_dma_reset(dev, DMA_OUT);
                smartlink_dma_reset(dev, DMA_IN);
            }
            break;

        case ALI_DMA_CTRL:
            dev->regs[addr] = val;
            if (val & 0x01)
                smartlink_dma_start(dev, DMA_OUT);
            if (val & 0x04)
                smartlink_dma_start(dev, DMA_IN);
            break;

        case ALI_DMA_CTRL + 3:
            dev->regs[addr] = val;
            if (val & 0x01)
                smartlink_dma_stop(dev, DMA_OUT);
            if (val & 0x04)
                smartlink_dma_stop(dev, DMA_IN);
            break;

        case ALI_FIFO_CTRL ... ALI_FIFO_CTRL + 3: /* FIFO resets, done right away */
            dev->regs[addr] = val & 0x7f;
            break;

        case ALI_INT_EN:
            dev->regs[addr] = val;
            smartlink_update_irq(dev);
            break;

        case ALI_INT_STATUS:
            if (val & ALI_INT_GPIO)
                dev->gpio_int = 0;
            smartlink_update_irq(dev);
            break;

        case ALI_AC97_CMD ... ALI_AC97_CMD + 1:
            dev->regs[addr] = val;
            break;

        case ALI_AC97_CMD + 2:
            if (val & 0x80) {
                data                          = ac97_codec_readw(dev->codec, val & 0x7e);
                dev->regs[ALI_AC97_DATA]      = data;
                dev->regs[ALI_AC97_DATA + 1]  = data >> 8;
                dev->regs[ALI_AC97_DATA + 2]  = val & 0x7f;
            } else
                smartlink_codec_write(dev, val & 0x7e, dev->regs[ALI_AC97_CMD] | (dev->regs[ALI_AC97_CMD + 1] << 8));
            break;

        case ALI_AC97_GPO ... ALI_AC97_GPO + 1:
            dev->regs[addr] = val;
            break;

        case ALI_AC97_GPO + 2: /* a whole 20-bit slot */
            ac97_codec_setgpo(dev->codec, (dev->regs[ALI_AC97_GPO] >> 4) | (dev->regs[ALI_AC97_GPO + 1] << 4) | (val << 12));
            break;

        case ALI_AC97_DATA ... ALI_AC97_DATA + 3: /* read-only */
        case ALI_AC97_STATUS:
            break;

        case ALI_OUT_DMA ... ALI_OUT_DMA + 0x0f:
        case ALI_IN_DMA ... ALI_IN_DMA + 0x0f:
            switch (addr & 0x0f) {
                case 0x00 ... 0x03:
                    dma->table = (dma->table & ~(0xffU << shift)) | ((uint32_t) val << shift);
                    break;

                case 0x05:
                    dma->last = val & 0x1f;
                    break;

                case 0x06:
                    dma->status &= ~(val & (ALI_DMA_IRQ | ALI_DMA_LAST));
                    smartlink_update_irq(dev);
                    break;

                case 0x0b:
                    if (val & ALI_DMA_RESET)
                        smartlink_dma_reset(dev, channel);
                    dma->ctrl = val & ~ALI_DMA_RESET;
                    smartlink_update_irq(dev);
                    break;

                default:
                    break;
            }
            break;

        default:
            dev->regs[addr] = val;
            break;
    }
}

static uint8_t
smartlink_io_read(uint16_t addr, void *priv)
{
    smartlink_t *dev = (smartlink_t *) priv;

    return (dev->type == SMARTLINK_SL1500) ? sl1500_read(dev, addr) : sl1800_read(dev, addr);
}

static void
smartlink_io_write(uint16_t addr, uint8_t val, void *priv)
{
    smartlink_t *dev = (smartlink_t *) priv;

    if (dev->type == SMARTLINK_SL1500)
        sl1500_write(dev, addr, val);
    else
        sl1800_write(dev, addr, val);
}

static uint8_t
smartlink_mmio_read(uint32_t addr, void *priv)
{
    return (addr & 0xf00) ? 0x00 : smartlink_io_read(addr, priv);
}

static void
smartlink_mmio_write(uint32_t addr, uint8_t val, void *priv)
{
    if (!(addr & 0xf00))
        smartlink_io_write(addr, val, priv);
}

static void
smartlink_remap(smartlink_t *dev)
{
    uint32_t mmio_base = 0;
    uint8_t  bar       = (dev->type == SMARTLINK_SL1500) ? 0x10 : 0x14;

    if (dev->io_base)
        io_removehandler(dev->io_base, 256, smartlink_io_read, NULL, NULL, smartlink_io_write, NULL, NULL, dev);
    mem_mapping_disable(&dev->mmio_mapping);

    dev->io_base = (dev->pci_regs[0x04] & 0x01) ? (dev->pci_regs[bar | 1] << 8) : 0;
    if ((dev->type == SMARTLINK_SL1800) && (dev->pci_regs[0x04] & 0x02))
        mmio_base = (dev->pci_regs[0x13] << 24) | (dev->pci_regs[0x12] << 16) | (dev->pci_regs[0x11] << 8);
    smartlink_log("SmartLink: remap(%04X, %08X)\n", dev->io_base, mmio_base);

    if (dev->io_base)
        io_sethandler(dev->io_base, 256, smartlink_io_read, NULL, NULL, smartlink_io_write, NULL, NULL, dev);
    if (mmio_base)
        mem_mapping_set_addr(&dev->mmio_mapping, mmio_base, 4096);
}

static uint8_t
smartlink_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const smartlink_t *dev = (smartlink_t *) priv;

    return func ? 0xff : dev->pci_regs[addr & 0xff];
}

static void
smartlink_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    smartlink_t *dev = (smartlink_t *) priv;
    uint8_t      pm  = dev->pci_regs[0x34];

    if (func)
        return;

    smartlink_log("SmartLink: pci_write(%02X, %02X)\n", addr, val);

    if (addr == (pm + 4)) { /* power management control/status */
        dev->pci_regs[addr] = val & 0x03;
        return;
    } else if (addr == (pm + 5)) { /* nothing sets the PME status */
        dev->pci_regs[addr] = val & 0x01;
        return;
    }

    switch (addr) {
        case 0x04:
            dev->pci_regs[addr] = val & ((dev->type == SMARTLINK_SL1500) ? 0x05 : 0x07);
            smartlink_remap(dev);
            break;

        case 0x05:
            dev->pci_regs[addr] = val & 0x01;
            break;

        case 0x11: /* I/O BAR on the SL1500, memory BAR on the SL1800 */
            dev->pci_regs[addr] = (dev->type == SMARTLINK_SL1500) ? val : (val & 0xf0);
            smartlink_remap(dev);
            break;

        case 0x12 ... 0x13:
        case 0x15: /* I/O BAR */
            if (dev->type == SMARTLINK_SL1800) {
                dev->pci_regs[addr] = val;
                smartlink_remap(dev);
            }
            break;

        case 0x3c:
            dev->pci_regs[addr] = val;
            break;

        case 0x48 ... 0x5b: /* codec and power options */
            if (dev->type == SMARTLINK_SL1800)
                dev->pci_regs[addr] = val;
            break;

        default:
            break;
    }
}

static void
smartlink_reset(void *priv)
{
    smartlink_t *dev = (smartlink_t *) priv;
    uint8_t      pm  = (dev->type == SMARTLINK_SL1500) ? 0x80 : 0x40;

    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00] = dev->type >> 16;
    dev->pci_regs[0x01] = dev->type >> 24;
    dev->pci_regs[0x02] = dev->type;
    dev->pci_regs[0x03] = dev->type >> 8;
    dev->pci_regs[0x06] = 0x10;
    dev->pci_regs[0x07] = 0x02;
    dev->pci_regs[0x0a] = 0x03; /* modem */
    dev->pci_regs[0x0b] = 0x07;
    dev->pci_regs[0x2c] = 0x3c;
    dev->pci_regs[0x2d] = 0x16;
    if (dev->type == SMARTLINK_SL1500) {
        dev->pci_regs[0x10] = 0x01;
        dev->pci_regs[0x2e] = 0x01;
        dev->pci_regs[0x2f] = 0x40;
    } else {
        dev->pci_regs[0x14] = 0x01;
        dev->pci_regs[0x2e] = 0x59;
        dev->pci_regs[0x2f] = 0x54;
    }
    dev->pci_regs[0x34] = pm;
    dev->pci_regs[0x3d] = PCI_INTA;

    /* Power management capability: D2, PME# from all supported states. */
    dev->pci_regs[pm]     = 0x01;
    dev->pci_regs[pm + 2] = 0x02;
    dev->pci_regs[pm + 3] = 0xec;

    smartlink_remap(dev);

    dev->index    = 0;
    dev->gpio_int = 0;
    dev->dma_int  = 0;
    memset(dev->indexed, 0, sizeof(dev->indexed));
    memset(dev->regs, 0, sizeof(dev->regs));
    dev->indexed[UCB_AC97_CTRL] = UCB_CTRL_READY;
    for (int i = 0; i < 2; i++) {
        smartlink_dma_reset(dev, i);
        dev->dma[i].table = 0;
        dev->dma[i].cmd   = 0;
    }
    smartlink_update_irq(dev);

    si3036_2_device.reset(dev->codec);
    smartlink_speed_changed(dev);
}

static void *
smartlink_init(const device_t *info)
{
    smartlink_t *dev = calloc(1, sizeof(smartlink_t));

    dev->type = info->local;
    smartlink_log("SmartLink: init(%08X)\n", dev->type);

    /* Not added as a device, so that it takes the options of this one. */
    ac97_codec_attach(&dev->codec, 1);
    si3036_2_device.init(&si3036_2_device);
    dev->codec->gpi_change      = smartlink_gpi_change;
    dev->codec->gpi_change_priv = dev;

    timer_add(&dev->timer, smartlink_poll, dev, 0);

    dev->src = sound_source_add_stream(I_NORMAL, smartlink_get_buffer, dev);
    sound_source_set_label(dev->src, "Modem");
    dev->sound_clock = sound_source_get_pos_ptr(dev->src);

    mem_mapping_add(&dev->mmio_mapping, 0, 0, smartlink_mmio_read, NULL, NULL, smartlink_mmio_write, NULL, NULL, NULL, MEM_MAPPING_EXTERNAL, dev);

    pci_add_card(PCI_ADD_NORMAL, smartlink_pci_read, smartlink_pci_write, dev, &dev->pci_slot);

    smartlink_reset(dev);

    return dev;
}

static void
smartlink_close(void *priv)
{
    smartlink_t *dev = (smartlink_t *) priv;

    smartlink_log("SmartLink: close()\n");

    timer_disable(&dev->timer);
    sound_source_remove(dev->src);
    si3036_2_device.close(dev->codec);
    free(dev);
}

static const device_config_t smartlink_config[] = {
  // clang-format off
#include <86box/modem/modem_softmodem_config.h>
    { .name = "", .description = "", .type = CONFIG_END }
  // clang-format on
};

const device_t sl1500_device = {
    .name          = "Smart Link SL1500",
    .internal_name = "sl1500",
    .flags         = DEVICE_PCI,
    .local         = SMARTLINK_SL1500,
    .init          = smartlink_init,
    .close         = smartlink_close,
    .reset         = smartlink_reset,
    .available     = NULL,
    .speed_changed = smartlink_speed_changed,
    .force_redraw  = NULL,
    .alias         = "Philips UCB1500",
    .config        = smartlink_config
};

const device_t sl1800_device = {
    .name          = "Smart Link SL1800",
    .internal_name = "sl1800",
    .flags         = DEVICE_PCI,
    .local         = SMARTLINK_SL1800,
    .init          = smartlink_init,
    .close         = smartlink_close,
    .reset         = smartlink_reset,
    .available     = NULL,
    .speed_changed = smartlink_speed_changed,
    .force_redraw  = NULL,
    .alias         = "ALi M5459",
    .config        = smartlink_config
};
