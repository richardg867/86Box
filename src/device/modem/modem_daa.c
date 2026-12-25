/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Data access arrangements (phone line interfaces) of PCI
 *          softmodems, including the sample clock and speaker output.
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
#include <86box/sound.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/modem/modem_daa.h>
#include <86box/modem/modem_softmodem.h>

#define RING_HZ 20

struct modem_daa_t {
    int                   type;
    modem_daa_callbacks_t callbacks;
    void                 *priv;

    uint8_t  regs[64];
    uint8_t  running;
    uint8_t  hook_pin;
    uint8_t  speaker;
    uint8_t  off_hook;
    uint8_t  ringing;
    uint16_t on_hook_delay;
    uint64_t ring_start;
    double   clock;
    double   rate;

    modem_softmodem_t *softmodem;
    pc_timer_t         timer;
    pc_timer_t         ring_timer;
    uint64_t           timer_latch;

    int16_t    out_l;
    int16_t    out_r;
    int        sound_pos;
    int32_t    buffer[SOUNDBUFLEN * 2];
    void      *src;
    const int *sound_clock;
};

#ifdef ENABLE_MODEM_DAA_LOG
int modem_daa_do_log = ENABLE_MODEM_DAA_LOG;

static void
modem_daa_log(const char *fmt, ...)
{
    va_list ap;

    if (modem_daa_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define modem_daa_log(fmt, ...)
#endif

static void
modem_daa_update_sound(modem_daa_t *dev)
{
    int clk = SOUND_CLOCK(dev->sound_clock, sound_pos_global);

    for (; dev->sound_pos < clk; dev->sound_pos++) {
        dev->buffer[dev->sound_pos * 2]     = dev->out_l;
        dev->buffer[dev->sound_pos * 2 + 1] = dev->out_r;
    }
}

static void
modem_daa_get_buffer(int32_t *buffer, uint16_t len, void *priv)
{
    modem_daa_t *dev = (modem_daa_t *) priv;

    modem_daa_update_sound(dev);

    for (int c = 0; c < len * 2; c++)
        buffer[c] += dev->buffer[c] / 2;

    dev->sound_pos = 0;
}

int
modem_daa_is_ringing(const modem_daa_t *dev)
{
    return dev->ringing;
}

/* The ring detector follows the ring signal, also while the sample clock is stopped. */
int
modem_daa_ring_detect(const modem_daa_t *dev)
{
    return dev->ringing && (((uint32_t) (((tsc - dev->ring_start) * (RING_HZ * 2.0)) / cpuclock)) & 1);
}

static void
modem_daa_ring_poll(void *priv)
{
    modem_daa_t *dev = (modem_daa_t *) priv;

    if (dev->ringing)
        timer_advance_u64(&dev->ring_timer, (1000000ULL / (RING_HZ * 2)) * TIMER_USEC);

    dev->callbacks.ring(dev->priv, modem_daa_ring_detect(dev));
}

static void
modem_daa_gpi(void *priv, uint16_t gpi)
{
    modem_daa_t *dev = (modem_daa_t *) priv;

    uint8_t ringing = !!(gpi & 0x0002);

    if (ringing == dev->ringing)
        return;

    modem_daa_log("DAA: Ring %s%s\n", ringing ? "on" : "off", dev->running ? "" : " (stopped)");
    if (ringing)
        dev->ring_start = tsc;
    dev->ringing = ringing;

    if (dev->callbacks.ring) {
        /* Sample the detector away from its edges. */
        if (ringing)
            timer_set_delay_u64(&dev->ring_timer, (1000000ULL / (RING_HZ * 4)) * TIMER_USEC);
        else {
            timer_disable(&dev->ring_timer);
            dev->callbacks.ring(dev->priv, 0);
        }
    }
}

static int
modem_daa_wants_off_hook(const modem_daa_t *dev)
{
    /* Through register 5 (OH), or the hook pin if register 5 allows it (OHE). */
    return (dev->regs[0x05] & 0x01) || ((dev->regs[0x05] & 0x02) && dev->hook_pin);
}

static void
modem_daa_update_hook(modem_daa_t *dev, int off_hook)
{
    if (dev->off_hook != off_hook) {
        modem_daa_log("DAA: %s-hook\n", off_hook ? "Off" : "On");
        dev->off_hook = off_hook;
        softmodem_set_gpo(dev->softmodem, off_hook);
    }
    dev->on_hook_delay = 0;
}

void
modem_daa_set_hook(modem_daa_t *dev, int off_hook)
{
    dev->hook_pin = !!off_hook;

    /* Nothing between the pin and the relay. */
    if (dev->type == MODEM_DAA_DISCRETE)
        modem_daa_update_hook(dev, dev->hook_pin);
}

void
modem_daa_set_speaker(modem_daa_t *dev, int volume)
{
    if (dev->speaker != volume)
        modem_daa_log("DAA: Speaker volume %d\n", volume);
    dev->speaker = volume;
}

void
modem_daa_set_running(modem_daa_t *dev, int running)
{
    if (dev->running == !!running)
        return;
    dev->running = !!running;

    if (running)
        timer_set_delay_u64(&dev->timer, dev->timer_latch);
    else {
        timer_disable(&dev->timer);
        modem_daa_update_sound(dev);
        dev->out_l = dev->out_r = 0;

        /* The Si30xx are held in reset without a clock. */
        if (dev->type != MODEM_DAA_DISCRETE)
            modem_daa_update_hook(dev, 0);
    }
}

void
modem_daa_speed_changed(modem_daa_t *dev)
{
    dev->timer_latch = (uint64_t) ((double) TIMER_USEC * (1000000.0 / dev->rate));
    sound_source_set_rate(dev->src, dev->rate);
}

void
modem_daa_set_rate(modem_daa_t *dev, double rate)
{
    /* Ignore what comes out of a partially programmed PLL. */
    if ((rate < 7200.0) || (rate > 16000.0) || (rate == dev->rate))
        return;

    modem_daa_log("DAA: Sample rate %.2f Hz\n", rate);
    modem_daa_update_sound(dev);
    dev->rate = rate;
    modem_daa_speed_changed(dev);
    softmodem_set_rate(dev->softmodem, (uint32_t) (rate + 0.5));
}

static void
modem_daa_update_rate(modem_daa_t *dev)
{
    double rate;

    if (dev->type == MODEM_DAA_SI3052) {
        static const double rates[16] = {
            7200.0, 8000.0, 57600.0 / 7.0, 8400.0, 9000.0, 9600.0, 72000.0 / 7.0, 12000.0, 96000.0 / 7.0, 16000.0
        };
        rate = rates[dev->regs[0x07] & 0x0f];
    } else {
        rate = (dev->clock * (dev->regs[0x08] + 1)) / (dev->regs[0x07] + 1);
        rate = (rate * ((dev->regs[0x09] & 0x0f) + 1)) / ((dev->regs[0x09] >> 4) + 1);
        if (dev->regs[0x0a] & 0x01) /* CGM */
            rate = (rate * 16.0) / 25.0;
        rate /= 5120.0;
    }

    modem_daa_set_rate(dev, rate);
}

void
modem_daa_set_clock(modem_daa_t *dev, double clock)
{
    dev->clock = clock;
}

uint8_t
modem_daa_read(modem_daa_t *dev, uint8_t reg)
{
    uint8_t ret;

    reg &= 0x3f;
    ret = dev->regs[reg];

    switch (reg) {
        case 0x05: /* DAA Control 1 */
            ret &= ~0x64;
            if (dev->ringing)
                ret |= 0x04 | (modem_daa_ring_detect(dev) ? 0x20 : 0x40); /* RDT, RDTP, RDTN */
            break;

        case 0x0c: /* Line Side Status */
            ret = 0x00;
            if (!(dev->regs[0x06] & 0x18)) { /* not powered down */
                ret |= 0x40; /* FDT */
                if (dev->off_hook)
                    ret |= (dev->type == MODEM_DAA_SI3052) ? 0x08 : 0x04; /* LCS: about 24 mA */
            }
            break;

        default:
            break;
    }

    return ret;
}

void
modem_daa_write(modem_daa_t *dev, uint8_t reg, uint8_t val)
{
    reg &= 0x3f;

    switch (reg) {
        case 0x01: /* Control 1 */
            if (val & 0x80) { /* SR */
                modem_daa_reset(dev);
                break;
            }
            dev->regs[reg] = val;
            break;

        case 0x07 ... 0x0a: /* PLL, or only Sample Rate Control on the Si3052 */
            dev->regs[reg] = val;
            modem_daa_update_rate(dev);
            break;

        case 0x00:
        case 0x0b ... 0x0d: /* read-only */
            break;

        default:
            dev->regs[reg] = val;
            break;
    }
}

static int16_t
modem_daa_aout(int16_t sample, uint8_t level)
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

void
modem_daa_sample(modem_daa_t *dev, int16_t tx_sample, int16_t *rx_sample)
{
    *rx_sample = 0;
    softmodem_sample(dev->softmodem, tx_sample, rx_sample);

    /* The Si30xx receive the output of the ring detector at full scale while on-hook and not
       monitoring the line. SM56 drivers wait for it to go negative again after a ring. */
    if (!dev->off_hook && (dev->type != MODEM_DAA_DISCRETE) && (dev->ringing || !(dev->regs[0x05] & 0x08))) /* ONHM */
        *rx_sample = modem_daa_ring_detect(dev) ? 32767 : -32768;

    /* Play the call progress output, one channel per path. */
    if (dev->off_hook && dev->speaker) {
        uint8_t levels = (dev->type == MODEM_DAA_DISCRETE) ? 0x00 : dev->regs[0x06];
        int     shift  = MODEM_DAA_SPEAKER_MAX - dev->speaker;

        dev->out_l = modem_daa_aout(tx_sample, ((levels >> 5) & 0x02) | ((levels >> 1) & 0x01)) >> shift; /* ATM */
        dev->out_r = modem_daa_aout(*rx_sample, ((levels >> 4) & 0x02) | (levels & 0x01)) >> shift;       /* ARM */
    } else
        dev->out_l = dev->out_r = 0;
}

static void
modem_daa_poll(void *priv)
{
    modem_daa_t *dev = (modem_daa_t *) priv;

    timer_advance_u64(&dev->timer, dev->timer_latch);
    modem_daa_update_sound(dev);

    /* PCTel drivers toggle the hook enable in back to back register writes as a
       workaround for some DAA problem, which a relay is too slow to follow. */
    if (dev->type != MODEM_DAA_DISCRETE) {
        if (modem_daa_wants_off_hook(dev))
            modem_daa_update_hook(dev, 1);
        else if (dev->off_hook && (++dev->on_hook_delay >= 80))
            modem_daa_update_hook(dev, 0);
    }

    dev->callbacks.sample(dev->priv);
}

void
modem_daa_reset(modem_daa_t *dev)
{
    memset(dev->regs, 0, sizeof(dev->regs));

    switch (dev->type) {
        case MODEM_DAA_SI3034:
            dev->regs[0x02] = 0x03;
            dev->regs[0x06] = 0x70;
            dev->regs[0x0b] = 0x12; /* system side; PCTel drivers check for bits 7:4 = 1 */
            dev->regs[0x0d] = 0x4c; /* line side, international part */
            dev->regs[0x10] = 0x08;
            break;

        case MODEM_DAA_SI3052:
            dev->regs[0x02] = 0x03;
            dev->regs[0x06] = 0x78;
            dev->regs[0x0b] = 0x33; /* line side ID in bits 7:4: global */
            dev->regs[0x0d] = 0x60; /* line side revision in bits 5:2 */
            dev->regs[0x10] = 0x08;
            modem_daa_update_rate(dev);
            break;

        default:
            break;
    }
}

void
modem_daa_reset_line(modem_daa_t *dev)
{
    softmodem_reset(dev->softmodem);
}

modem_daa_t *
modem_daa_init(int type, double rate, const modem_daa_callbacks_t *callbacks, void *priv)
{
    modem_daa_t *dev = calloc(1, sizeof(modem_daa_t));

    dev->type      = type;
    dev->callbacks = *callbacks;
    dev->priv      = priv;
    dev->clock     = 18432000.0;
    dev->rate      = rate;

    timer_add(&dev->timer, modem_daa_poll, dev, 0);
    timer_add(&dev->ring_timer, modem_daa_ring_poll, dev, 0);

    dev->softmodem = softmodem_init(modem_daa_gpi, dev);
    /* Without any signal past 4 kHz, the CMI8738 driver only trains at V.90 if it happens
       to start sampling at the right point between two symbols. */
    softmodem_set_wide_rolloff(dev->softmodem, true);
    softmodem_set_rate(dev->softmodem, (uint32_t) (dev->rate + 0.5));

    dev->src = sound_source_add_stream(I_NORMAL, modem_daa_get_buffer, dev);
    sound_source_set_label(dev->src, "Modem");
    dev->sound_clock = sound_source_get_pos_ptr(dev->src);
    modem_daa_speed_changed(dev);

    return dev;
}

void
modem_daa_close(modem_daa_t *dev)
{
    timer_disable(&dev->timer);
    timer_disable(&dev->ring_timer);
    sound_source_remove(dev->src);
    softmodem_close(dev->softmodem);
    free(dev);
}
