/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Definitions for the data access arrangements (phone line
 *          interfaces) of PCI softmodems.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
#ifndef EMU_MODEM_DAA_H
#define EMU_MODEM_DAA_H

typedef struct modem_daa_t modem_daa_t;

enum {
    MODEM_DAA_DISCRETE = 0, /* controlled by GPIO pins */
    MODEM_DAA_SI3034,       /* Silicon Labs Si3034, or Si3021/Si3014 chipset */
    MODEM_DAA_SI3052        /* Silicon Labs Si3052 internal DAA */
};

/* All the callbacks are optional, except for the sample one. */
typedef struct modem_daa_callbacks_t {
    /* Called on every sample period while running, to do a single modem_daa_sample. */
    void (*sample)(void *priv);
    /* Called on both edges of the ring signal, also while not running. */
    void (*ring)(void *priv, int state);
} modem_daa_callbacks_t;

extern modem_daa_t *modem_daa_init(int type, double rate, const modem_daa_callbacks_t *callbacks, void *priv);
extern void         modem_daa_close(modem_daa_t *dev);
extern void         modem_daa_reset(modem_daa_t *dev); /* registers only */
extern void         modem_daa_reset_line(modem_daa_t *dev);
extern void         modem_daa_speed_changed(modem_daa_t *dev);

extern void modem_daa_set_running(modem_daa_t *dev, int running);
extern void modem_daa_set_rate(modem_daa_t *dev, double rate);
/* Master clock for the PLL in the Si3034. */
extern void modem_daa_set_clock(modem_daa_t *dev, double clock);
/* Hook control pin; the Si30xx ones also have hook control in register 5. */
extern void modem_daa_set_hook(modem_daa_t *dev, int off_hook);
/* 0 = off; levels are 6 dB apart. The Si30xx also have their own attenuation. */
#define MODEM_DAA_SPEAKER_MAX 3
extern void modem_daa_set_speaker(modem_daa_t *dev, int volume);

extern int  modem_daa_is_ringing(const modem_daa_t *dev);  /* anywhere in the ring signal */
extern int  modem_daa_ring_detect(const modem_daa_t *dev); /* follows the ring signal */
extern void modem_daa_sample(modem_daa_t *dev, int16_t tx_sample, int16_t *rx_sample);

extern uint8_t modem_daa_read(modem_daa_t *dev, uint8_t reg);
extern void    modem_daa_write(modem_daa_t *dev, uint8_t reg, uint8_t val);

#endif /* EMU_MODEM_DAA_H */
