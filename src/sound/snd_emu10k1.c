/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Creative EMU10K1 (SB Live) audio controller emulation.
 *
 *          Based on the emu10k1 ALSA driver written by Jaroslav Kysela
 *          in turn based on Creative's original open source driver.
 *          Some portions based on the kX driver and Creative literature.
 *
 *
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2023-2026 RichardG.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <inttypes.h>
#include <stdatomic.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/timer.h>
#include <86box/thread.h>
#include <86box/i2c.h>
#include <86box/random.h>
#include <86box/nmi.h>
#include <86box/pci.h>
#include <86box/plat.h>
#include <86box/gameport.h>
#include <86box/sound.h>
#include <86box/snd_ac97.h>
#include <86box/snd_emu8k.h>
#include <86box/snd_mpu401.h>
#include <86box/version.h>
#include "cpu.h"
#include <86box/plat_fallthrough.h>
#include <86box/plat_unused.h>

enum {
    EMU10K1 = 0x0002
};
enum {
    SB_LIVE_CT4670     = (EMU10K1 << 16) | 0x0020,
    SB_LIVE_CT4620     = (EMU10K1 << 16) | 0x0021,
    SB_LIVE_CT4780     = (EMU10K1 << 16) | 0x8022,
    SB_LIVE_CT4760     = (EMU10K1 << 16) | 0x8024,
    SB_LIVE_SB0060     = (EMU10K1 << 16) | 0x8061,
    SB_LIVE_SB0150     = (EMU10K1 << 16) | 0x8071,
    SB_LIVE_SB0220     = (EMU10K1 << 16) | 0x8065,
    SB_LIVE_SB0220_6CH = (EMU10K1 << 16) | 0x100a,
};

enum {
    TRAP_DMA1 = 0,
    TRAP_DMA2,
    TRAP_PIC1,
    TRAP_PIC2,
    TRAP_SB,
    TRAP_OPL,
    TRAP_MPU,
    TRAP_MAX
};

static const struct {
    const device_t *codec;
    uint32_t        id;
    const uint8_t   rev[2];
} emu10k1_models[] = {
    {
        .id    = SB_LIVE_CT4670,
        .rev   = { 0x04, 0x01 },
        .codec = &ct1297_device
    },
    {
        .id    = SB_LIVE_CT4620,
        .rev   = { 0x04, 0x01 },
        .codec = &ct1297_device
    },
    {
        .id    = SB_LIVE_CT4780,
        .rev   = { 0x07, 0x07 },
        .codec = &cs4297a_device
    },
    {
        .id    = SB_LIVE_CT4760,
        .rev   = { 0x07, 0x07 },
        .codec = &stac9721_device
    },
    {
        .id    = SB_LIVE_SB0060,
        .rev   = { 0x07, 0x07 },
        .codec = &stac9708_device
    },
    {
        .id    = SB_LIVE_SB0150,
        .rev   = { 0x07, 0x07 },
        .codec = &ct1297_device
    },
    {
        .id    = SB_LIVE_SB0220,
        .rev   = { 0x0a, 0x0a },
        .codec = &stac9708_device
    },
    {
        .id    = SB_LIVE_SB0220_6CH,
        .rev   = { 0x0a, 0x0a },
        .codec = &stac9758_device
    }
};

/* Special cases of decoded DSP instructions. */
enum {
    EMU10K1_DSP_SPECIAL_RNG_A = 0x01, /* operand read from a random number generator */
    EMU10K1_DSP_SPECIAL_RNG_X = 0x02,
    EMU10K1_DSP_SPECIAL_RNG_Y = 0x04,
    EMU10K1_DSP_SPECIAL_INT   = 0x08, /* result written to the interrupt register */
    EMU10K1_DSP_SPECIAL_FILL  = 0x10, /* an operand has its low bits filled from the sign */
    EMU10K1_DSP_SPECIAL_GPRXY = 0x20  /* X and Y are both GPRs */
};

/* Special handling of the A operand. */
enum {
    EMU10K1_DSP_A_NORMAL = 0,
    EMU10K1_DSP_A_ACC,  /* accumulator, on anything but MACMV */
    EMU10K1_DSP_A_FLAGS /* flags, on anything but MACMV: they go to the fraction */
};

#define EMU10K1_IN_RING 16384 /* host input frames held for the AC97 ADC */

#define EMU10K1_DSP_WO_NONE  0xfffe /* no last written register */
#define EMU10K1_DSP_WO_NEVER 0xffff /* operand never reads one back */

typedef struct {
    struct _emu10k1_ *dev;
    void             *trap;
    uint8_t           flag;
} emu10k1_io_trap_t;

/* A capture buffer's sample rate converter, which takes the 48 KHz DSP outputs. */
typedef struct {
    int64_t  acc[2];
    int      count;
    uint32_t phase;
} emu10k1_capture_src_t;

typedef struct _emu10k1_ {
    emu8k_t emu8k; /* at the beginning so we can cast back */

    int      type;
    int      model;
    uint8_t  pci_slot;
    uint8_t  irq_state;
    uint16_t io_base;

    uint8_t  pci_regs[256];
    uint8_t  pci_game_regs[256];
    uint8_t  io_regs[32];
    uint32_t indirect_regs[4096];
    uint32_t pagemask;
    uint32_t temp_ipr;
    int      timer_interval;
    int      timer_count;
    uint8_t  mpu0_rx_irq : 1; /* MPU-401 interrupts (receive data available) */
    uint8_t  mpu1_rx_irq : 1;
    uint8_t  fxbuf_half_looped : 1;
    uint8_t  adcbuf_half_looped : 1;
    uint8_t  micbuf_half_looped : 1;

    emu10k1_capture_src_t adc_src;
    emu10k1_capture_src_t mic_src;

    /* Audio input. The host's frames (the microphone) and the line in's
       (at in_rate, four values each) wait in in_ring until the AC97 ADC,
       running at 48 KHz, takes them for the DSP. */
    int16_t  in_ring[EMU10K1_IN_RING * 4];
    uint32_t in_wr;
    uint32_t in_rd;
    double   in_frac;
    int      in_rate;
    int      in_primed;
    int      codec_mic_adc;  /* AC97 codec has a dedicated microphone ADC */
    uint16_t in_gain_reg[2]; /* record gain registers the factors below were calculated from */
    double   in_gain[3];     /* left, right, mic */

    struct {
        int64_t  acc;  /* 67-bit in hardware: a 36-bit integer part... */
        uint32_t frac; /* ...with 31 bits of fraction */
        uint32_t regs[256];
        atomic_uint code_dirty[16]; /* instructions changed since they were last decoded, one bit each */
        atomic_int  code_dirty_any; /* any bit set above */
        uint32_t sink;       /* destination of results that go nowhere */
        struct {             /* microcode decoded into word indexes from indirect_regs */
            uint32_t mask[3];   /* A, X and Y operands: (word & mask) << shift, with the bits */
            uint32_t fill[3];   /* below the shift set from the sign as in fill */
            uint16_t src[3];
            uint16_t wo_cmp[3]; /* DSP address read back as the last written value, or none */
            uint16_t fwd_a;     /* DSP address A reads back as written two instructions before, or none */
            uint8_t  shift[3];
            uint8_t  op;
            uint8_t  amode;     /* EMU10K1_DSP_A_* */
            uint8_t  special;   /* EMU10K1_DSP_SPECIAL_* */
            uint16_t dst;       /* result: *dst = (*dst & dkeep) | ((rval >> dshift) & dmask) */
            uint32_t dkeep;
            uint32_t dmask;
            uint8_t  dshift;
            uint16_t r;
            uint16_t run_end;     /* end of the constant-only run this instruction starts, or 0 */
            int16_t  run_sat;     /* last instruction of the run that saturates, or -1 */
            uint8_t  const_flags; /* flags this constant-only instruction leaves */
            int32_t  const_rval;  /* and the result it writes */
            uint32_t run_flags;
            int64_t  run_acc;
            uint32_t run_frac;
        } code[512];
        uint32_t etram_mask;
        uint16_t itram[8192]; /* internal TRAM */
        int      skip;     /* instructions left to skip from the start of the next pass */
        int      skip_len; /* and how many the last SKIP that skipped skips */
        uint16_t pipe_r[2]; /* DSP addresses the last two instructions wrote, the last first, or none */
        uint32_t pipe_v[2]; /* and the values they wrote */
        int      interrupt;
        int      etram_access; /* external TRAM accessed on this run */
        int      pause : 1, stop : 1;

        thread_t  *thread;
        event_t   *wake_dsp_thread; /* only signaled while sleeping is set */
        atomic_int go;              /* main thread to DSP thread: run */
        atomic_int done;            /* DSP thread to main thread: run finished */
        atomic_int sleeping;        /* DSP thread stopped spinning and waits on its event */
    } dsp;

    void      *src; /* sound source, at the card's 48 kHz */
    pc_timer_t poll_timer;
    uint64_t   timer_latch;

    ac97_codec_t     *codec;
    mpu_t             mpu[2];
    void             *gameport;
    uint16_t          gameport_off_base; /* game port held by HCFG_JOYENABLE = 0 */
    emu10k1_io_trap_t io_traps[TRAP_MAX];

    int master_vol_l;
    int master_vol_r;
    int pcm_vol_l;
    int pcm_vol_r;
    int cd_vol_l;
    int cd_vol_r;

    uint8_t front_src[2]; /* DSP outputs on the AC97 codec's front DAC slots, 0 for none */

    void *line_mon; /* the codec's mixer playing the line in */
} emu10k1_t;

#ifdef ENABLE_EMU10K1_LOG
int emu10k1_do_log = ENABLE_EMU10K1_LOG;

static void
emu10k1_log(const char *fmt, ...)
{
    va_list ap;

    if (emu10k1_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}

#    define emu10k1_log_push() if (emu10k1_do_log >= 1) { emu10k1_do_log++; };
#    define emu10k1_log_pop()  if (emu10k1_do_log >= 2) { emu10k1_do_log--; };
#else
#    define emu10k1_log(fmt, ...)
#    define emu10k1_log_push()
#    define emu10k1_log_pop()
#endif

//#define EMU10K1_SAMPLE_DUMP 1
#ifdef EMU10K1_SAMPLE_DUMP
#    ifdef _WIN32
#        include <windows.h>
#    endif
static const char *sample_dump_fn[2]                                                 = { "e10k1fx.wav", "e10k1out.wav" }; /* short names for Audacity UI */
static FILE       *sample_dump_f[sizeof(sample_dump_fn) / sizeof(sample_dump_fn[0])] = { 0 };
static struct {
    struct {
        char     signature[4];
        uint32_t size;
        char     type[4];
    } riff;
    struct {
        char     signature[4];
        uint32_t size;
        uint16_t format;
        uint16_t channels;
        uint32_t sample_rate;
        uint32_t byte_rate;
        uint16_t block_align;
        uint16_t bits_sample;
    } fmt;
    struct {
        char     signature[4];
        uint32_t size;
    } data;
} wav_header = {
    .riff = {
        .signature = {'R', 'I', 'F', 'F'},
        .size = 0,
        .type = {'W', 'A', 'V', 'E'}
    },
    .fmt = {
        .signature = {'f', 'm', 't', ' '},
        .size = 16,
        .format = 1,
        .bits_sample = 16
    },
    .data = {
        .signature = {'d', 'a', 't', 'a'},
        .size = 0
    }
};
#endif

static const uint32_t dsp_constants[] = {
    0x00000000, 0x00000001, 0x00000002, 0x00000003, 0x00000004, 0x00000008, 0x00000010, 0x00000020, /* 40 */
    0x00000100, 0x00010000, 0x00080000, 0x10000000, 0x20000000, 0x40000000, 0x80000000, 0x7fffffff, /* 48 */
    0xffffffff, 0xfffffffe, 0xc0000000, 0x4f1bbcdc, 0x5a7ef9db, 0x00100000                          /* 50 */
};
/* ADC capture buffer rates by ADCCR, with the gain their sample rate converter has
   in 1/16384ths, as measured on the EMU10K1. The EMU10K2's gains are assumed to match. */
static const struct {
    uint16_t rate;
    uint16_t gain;
} emu10k1_adc_rates[] = {
    { 48000, 16384 }, { 44100, 15453 }, { 32000, 13673 }, { 24000, 13809 },
    { 22050, 13545 }, { 16000, 13596 }, { 11025, 15464 }, { 8000, 15468 }
}, emu10k2_adc_rates[] = {
    { 48000, 16384 }, { 44100, 15453 }, { 32000, 13673 }, { 24000, 13809 },
    { 22050, 13545 }, { 16000, 13596 }, { 12000, 15464 }, { 11025, 15464 },
    { 8000, 15468 }
};
#define EMU10K1_MIC_RATE 8000
#define EMU10K1_MIC_GAIN 15468 /* same as the ADC at 8 KHz */
static const int record_buffer_sizes[] = {
    0, 384, 448, 512,
    640, 384 * 2, 448 * 2, 512 * 2,
    640 * 2, 384 * 4, 448 * 4, 512 * 4,
    640 * 4, 384 * 8, 448 * 8, 512 * 8,
    640 * 8, 384 * 16, 448 * 16, 512 * 16,
    640 * 16, 384 * 32, 448 * 32, 512 * 32,
    640 * 32, 384 * 64, 448 * 64, 512 * 64,
    640 * 64, 384 * 128, 448 * 128, 512 * 128
};

static uint16_t emu10k1_readw(uint16_t addr, void *priv);
static uint32_t emu10k1_readl(uint16_t addr, void *priv);
static void     emu10k1_writeb_io(uint16_t addr, uint8_t val, void *priv);
static void     emu10k1_writew(uint16_t addr, uint16_t val, void *priv);
static void     emu10k1_writel(uint16_t addr, uint32_t val, void *priv);

/* The main thread hands each sample to the DSP thread and back. Both sides spin
   for the other, as an event round trip costs several times the sample's work;
   the DSP thread falls back to sleeping on its event if no sample comes within
   this many nanoseconds, so it does not burn a host core while emulation is
   paused or the sound card is idle. */
#define EMU10K1_DSP_SPIN_NS 100000

typedef struct {
    int64_t  acc;   /* integer part of the accumulator, unsaturated */
    uint32_t frac;  /* and its 31 bits of fraction, from products shifted right */
    uint32_t afrac; /* fraction of the A operand: the accumulator's or the flags if read as A, 0 otherwise */
    int      a_acc; /* A operand is the accumulator */
    uint32_t flags;
    int      skip;     /* instructions left to skip */
    int      skip_len; /* and how many the last SKIP that skipped skips */
} emu10k1_dsp_state_t;

static inline int32_t
emu10k1_dsp_saturate(emu10k1_dsp_state_t *st, int64_t i)
{
    /* Check for overflow. */
    if (i > 2147483647)
        i = 2147483647;
    else if (i < -2147483648)
        i = -2147483648;
    else
        return i; /* no overflow */

    /* Set saturation flag. */
    st->flags |= 0x10; /* S */

    return i;
}

/* The borrow flag of the sum r = a + b is the inverse of its carry out of the sign bits:
   set if a and b are both positive or zero, never if both are negative, and if their
   signs differ, set if r is negative. */
static inline uint32_t
emu10k1_dsp_borrow(int64_t a, int64_t b, int64_t r)
{
    return (uint32_t) ((((uint64_t) ~a & (uint64_t) ~b) | (((uint64_t) a ^ (uint64_t) b) & (uint64_t) r)) >> 63) << 1; /* B */
}

/* The accumulator's integer part is 36 bits wide and wraps around. */
static inline int64_t
emu10k1_dsp_wrap(int64_t i)
{
    return (int64_t) ((uint64_t) i << 28) >> 28;
}

static inline int64_t
emu10k1_dsp_add(emu10k1_dsp_state_t *st, int64_t a, int64_t b)
{
    int64_t ret = a + b;
    st->flags |= emu10k1_dsp_borrow(a, b, ret);
    return ret;
}

/* The accumulator is a fixed point value with 31 bits of fraction, which keeps the bits
   of products shifted out of the integer part, unsaturated: only results saturate. This
   adds a product to A (with the accumulator's fraction if A is the accumulator) and
   returns the integer part, leaving the fraction in the state. */
static inline int64_t
emu10k1_dsp_mac(emu10k1_dsp_state_t *st, int64_t a, uint32_t afrac, int64_t prod)
{
    uint32_t frac = afrac + (uint32_t) (prod & 0x7fffffff);
    int64_t  ret  = a + (prod >> 31) + (frac >> 31);
    st->frac      = frac & 0x7fffffff;

    /* Borrow flag as with emu10k1_dsp_add, at full precision. */
    st->flags |= emu10k1_dsp_borrow(a, prod, ret);
    return emu10k1_dsp_wrap(ret);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACS(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, (int64_t) x * y);
    return emu10k1_dsp_saturate(st, st->acc);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACS1(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, -((int64_t) x * y)); /* negated after widening, for X = Y = 0x80000000 */
    return emu10k1_dsp_saturate(st, st->acc);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACW(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, (int64_t) x * y);
    emu10k1_dsp_saturate(st, st->acc); /* saturation flag still calculated */
    return st->acc;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACW1(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, -((int64_t) x * y));
    emu10k1_dsp_saturate(st, st->acc); /* saturation flag still calculated */
    return st->acc;
}

static inline void
emu10k1_dsp_macint(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* MACINT operations add the product unshifted: the accumulator becomes A + X * Y,
       with A as an integer, or the whole accumulator, fraction included, if A is the
       accumulator. The flags read as A go to the same lowest bits as an integer A.
       The borrow flag comes from the full precision product.

       Not emulated: on hardware, when the result is small, mostly -1, 0 or 1, the
       N, M, Z and S flags are sometimes calculated as if it were off by a carry into
       bit 30 or above (-1 seen as -1 - 2^30, 0 and 1 as 0x40000000 and up), while the
       result and accumulator are right. Whether it happens depends on the operands of
       this and the previous multiplying instruction (X's low 16 bits and Y), as if the
       flags were taken from the multiplier's carry-save form with leftover state; it
       hit about half of the -1 results of random operands, and no larger result. */
    int64_t prod = (int64_t) x * y;
    if (st->a_acc) {
        st->acc = emu10k1_dsp_mac(st, a, st->afrac, prod);
    } else {
        int64_t ret = emu10k1_dsp_add(st, a + st->afrac, prod);
        st->acc     = ret >> 31;
        st->frac    = ret & 0x7fffffff;
    }
}

static inline int64_t
emu10k1_dsp_macint_ret(emu10k1_dsp_state_t *st)
{
    /* The accumulator as an integer, clamped to just past the 32-bit range. */
    if (st->acc > 0)
        return 0x80000000LL;
    else if (st->acc < -1)
        return -0x80000001LL;
    return (st->acc * 0x80000000LL) + st->frac;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACINTS(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    emu10k1_dsp_macint(st, a, x, y);
    return emu10k1_dsp_saturate(st, emu10k1_dsp_macint_ret(st));
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACINTW(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    emu10k1_dsp_macint(st, a, x, y);
    emu10k1_dsp_saturate(st, emu10k1_dsp_macint_ret(st)); /* saturation flag still calculated */
    return st->frac;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opACC3(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* X and Y are added first without borrow flag calculation, then A is added
       to X+Y with borrow flag calculation. The accumulator keeps A's fraction. */
    st->acc  = emu10k1_dsp_wrap(emu10k1_dsp_add(st, a, (int64_t) x + y));
    st->frac = st->afrac;
    return emu10k1_dsp_saturate(st, st->acc);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opMACMV(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* Clearing up unclear documentation:
       - The order is MAC *then* move.
       - The product is added to the whole accumulator like MACS/MACW. */
    st->acc = emu10k1_dsp_mac(st, st->acc, st->frac, (int64_t) x * y);
    emu10k1_dsp_saturate(st, st->acc); /* saturation flag still calculated */
    return a;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opANDXOR(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* The accumulator gets A + (X + 1) * Y like LOG and EXP. */
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, ((int64_t) x + 1) * y);
    return (a & x) ^ y;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opTSTNEG(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* For the 3 test operations, the operands are subtracted
       into the accumulator and the comparison is done on that.
       The borrow flag is set if the accumulator is negative. */
    st->acc  = emu10k1_dsp_wrap(a - y);
    st->frac = st->afrac;
    if (st->acc < 0) {
        x = ~x;
        st->flags |= 0x02; /* B */
    }
    return x;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opLIMIT(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    st->acc  = emu10k1_dsp_wrap(a - y);
    st->frac = st->afrac;
    if (st->acc < 0) {
        st->flags |= 0x02; /* B */
        return y;
    }
    return x;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opLIMIT1(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    st->acc  = emu10k1_dsp_wrap(a - y);
    st->frac = st->afrac;
    if (st->acc < 0) {
        st->flags |= 0x02; /* B */
        return x;
    }
    return y;
}

/* log2i(), inlined for the DSP thread: the index of the most significant set bit, 0 for 0. */
static inline int
emu10k1_msb(uint32_t i)
{
#if defined(__GNUC__) || defined(__clang__)
    return i ? (31 - __builtin_clz(i)) : 0;
#else
    return log2i(i);
#endif
}

/* The index of the least significant set bit of a nonzero value. */
static inline int
emu10k1_lsb(uint32_t i)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctz(i);
#else
    return log2i(i & (~i + 1));
#endif
}

static uint32_t
emu10k1_dsp_logcompress(int32_t val, int max_exp)
{
    /* Special case: 0 divides the value by 2. */
    if (UNLIKELY(max_exp == 0))
        return val >> 1;

    /* Tweaked from a kX plugin API function written by someone smarter than me. */
    int      exp_bits = emu10k1_msb(max_exp) + 1;
    uint32_t ret      = (val < 0) ? ~val : val; /* actually's one complement */
    if (!ret) /* 0 and -1 come out as is */
        return val;
    int      msb      = 31 - emu10k1_msb(ret);
    ret <<= msb;
    int exp = max_exp - msb;
    if (exp >= 0) {
        ret <<= 1;
        exp++;
    } else {
        ret >>= -1 - exp;
        exp = 0;
    }
    ret = (exp << (31 - exp_bits)) | (ret >> (exp_bits + 1));
    return (val < 0) ? ~ret : ret; /* same here */
}

static inline void
emu10k1_dsp_logexp_acc(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* Both LOG and EXP are meant to be used with X = 2~31 and Y = 0~3, which they mask
       into range for the result. The accumulator gets A + (X + 1) * Y, multiplied like
       MACS but with the unmasked operands and without saturation. */
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, ((int64_t) x + 1) * y);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opLOG(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    int32_t r = emu10k1_dsp_logcompress(a, x & 0x1f);
    emu10k1_dsp_logexp_acc(st, a, x, y);

    /* The normalized flag is also set when the value took the normal
       path through the compressor, with a non-zero exponent. */
    uint32_t mag = ((int32_t) a < 0) ? ~((uint32_t) a) : (uint32_t) a;
    if ((x & 0x1f) && mag && (((x & 0x1f) + emu10k1_msb(mag) + 1) >= 32))
        st->flags |= 0x01; /* N */

    /* Apply one's complement transformations. */
    switch (y & 0x3) {
        case 0x1:
            if (r < 0)
                r = ~r;
            break;

        case 0x2:
            if (r < 0)
                break;
            fallthrough;

        case 0x3:
            r = ~r;
            break;
    }

    return r;
}

static uint32_t
emu10k1_dsp_logdecompress(int32_t val, int max_exp)
{
    /* Special case: 0 multiplies the value by 2, and adds 1 if negative. */
    if (UNLIKELY(max_exp == 0))
        return (val << 1) + (val < 0);

    /* Also based on kX and validated on hardware. */
    uint32_t ret      = (val < 0) ? ~val : val; /* still two's complement */
    int      exp_bits = emu10k1_msb(max_exp) + 1;
    int      msb      = 31 - emu10k1_msb(ret);
    if (msb <= exp_bits) {
        int exp = ret >> (31 - exp_bits);
        ret <<= exp_bits + 1;
        ret >>= exp_bits + 1;
        ret <<= exp_bits + 1;
        ret >>= 1;
        ret += 2147483648;
        ret >>= max_exp + 1 - exp;
    } else {
        uint64_t ret64 = (uint64_t) ret << (exp_bits + 1);
        ret64 <<= msb - exp_bits - 1;
        ret64 >>= msb + max_exp - exp_bits;
        ret = ret64;
    }
    return (val < 0) ? ~ret : ret;
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opEXP(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    int32_t v = a; /* the low 32 bits of the accumulator, if read as A */
    emu10k1_dsp_logexp_acc(st, a, x, y);

    /* Apply one's complement transformations. */
    switch (y & 0x3) {
        case 0x1:
            if (v < 0)
                v = ~v;
            break;

        case 0x2:
            if (v < 0)
                break;
            fallthrough;

        case 0x3:
            v = ~v;
            break;
    }

    return emu10k1_dsp_logdecompress(v, x & 0x1f);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opINTERP(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* Y - A wraps around into the range from -2^32 + 1 to 2^32, so -2^32
       comes out as 2^32. The accumulator read as A goes into it as its
       sign and low 32 bits. */
    int64_t a33  = (int64_t) (((uint64_t) a & 0xffffffff) | ((uint64_t) (a >> 63) << 32));
    int64_t diff = ((int64_t) ((uint64_t) (y - a33 - 1) << 31) >> 31) + 1;
    st->acc      = emu10k1_dsp_mac(st, a, st->afrac, (int64_t) x * diff);
    return emu10k1_dsp_saturate(st, st->acc);
}

static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_opSKIP(emu10k1_dsp_state_t *st, int64_t a, int32_t x, int32_t y)
{
    /* SKIP tests the lowest 5 bits of A's fraction as the flags, which
       are the flags if they are read as A, the accumulator's fraction if
       it is read as A, or all clear with any other A. The result is the
       flags tested. */
    uint32_t cc = st->afrac & 0x1f;

    /* The accumulator gets A + (X + 1) * Y like ANDXOR, LOG and EXP. */
    st->acc = emu10k1_dsp_mac(st, a, st->afrac, ((int64_t) x + 1) * y);

    /* Generate CC bit string. */
    uint32_t cmp = cc & 0x1f;                  /* S Z M B N */
    cmp          = cmp | ((~cmp & 0x1f) << 5); /* S Z M B N S' Z' M' B' N' (hereinafter flags) */

    /* Perform bit testing. */
    uint32_t i = x & 0x3ff;
    uint32_t j = (x >> 10) & 0x3ff;
    uint32_t k = (x >> 20) & 0x3ff;
    switch ((uint32_t) x >> 30) { /* boolean equation */
        case 0x0:                 /* OR(AND(flags), AND(flags), AND(flags)) => used most of the time... */
            cmp = (i && ((i & cmp) == i)) || (j && ((j & cmp) == j)) || (k && ((k & cmp) == k));
            break;

        case 0x1: /* AND(OR(flags), OR(flags), OR(flags)) => ...notable exception of this one as a magic always skip (0x7fffffff) */
            cmp = (i & cmp) && (j & cmp) && (k & cmp);
            break;

        case 0x2: /* OR(AND(flags), AND(flags), OR(flags)) */
            cmp = (i && ((i & cmp) == i)) || (j && ((j & cmp) == j)) || (k & cmp);
            break;

        case 0x3: /* AND(OR(flags), OR(flags), AND(flags)) */
            cmp = (i & cmp) && (j & cmp) && (k && ((k & cmp) == k));
            break;
    }

    /* Mark instruction skip if the test resulted in true. */
    if (cmp)
        st->skip = st->skip_len = y & 0x1ff; /* can go past the end, on into the next pass, but the value is masked */

    return cc;
}

/* The operations are forced inline into the run loop, as the compiler would
   leave the larger ones as calls; that is about 3% faster on effect programs. */
static inline __attribute__((always_inline)) int32_t
emu10k1_dsp_op(emu10k1_dsp_state_t *st, int op, int64_t a, int32_t x, int32_t y)
{
    switch (op) {
        case 0x0:
            return emu10k1_dsp_opMACS(st, a, x, y);
        case 0x1:
            return emu10k1_dsp_opMACS1(st, a, x, y);
        case 0x2:
            return emu10k1_dsp_opMACW(st, a, x, y);
        case 0x3:
            return emu10k1_dsp_opMACW1(st, a, x, y);
        case 0x4:
            return emu10k1_dsp_opMACINTS(st, a, x, y);
        case 0x5:
            return emu10k1_dsp_opMACINTW(st, a, x, y);
        case 0x6:
            return emu10k1_dsp_opACC3(st, a, x, y);
        case 0x7:
            return emu10k1_dsp_opMACMV(st, a, x, y);
        case 0x8:
            return emu10k1_dsp_opANDXOR(st, a, x, y);
        case 0x9:
            return emu10k1_dsp_opTSTNEG(st, a, x, y);
        case 0xa:
            return emu10k1_dsp_opLIMIT(st, a, x, y);
        case 0xb:
            return emu10k1_dsp_opLIMIT1(st, a, x, y);
        case 0xc:
            return emu10k1_dsp_opLOG(st, a, x, y);
        case 0xd:
            return emu10k1_dsp_opEXP(st, a, x, y);
        case 0xe:
            return emu10k1_dsp_opINTERP(st, a, x, y);
        default:
            return emu10k1_dsp_opSKIP(st, a, x, y);
    }
}

/* Flags each operation leaves as the previous instruction set them, instead of
   calculating them; SKIP keeps them all. TSTNEG and the LIMITs pass on S and N,
   ANDXOR, LOG and EXP pass on S and B, INTERP passes on B and MACINTW passes on M. */
static const uint8_t emu10k1_dsp_flags_kept[16] = {
    [0x5] = 0x04, /* M */
    [0x8] = 0x12, /* S, B */
    [0x9] = 0x11, /* S, N */
    [0xa] = 0x11,
    [0xb] = 0x11,
    [0xc] = 0x12,
    [0xd] = 0x12,
    [0xe] = 0x02, /* B */
    [0xf] = 0x1f
};

static inline uint16_t
emu10k1_dsp_tramcompress(int32_t val)
{
    /* The TRAM format, as stored in external TRAM on an SB Live! 5.1: sign,
       3-bit exponent and 12-bit mantissa without the leading 1 (implied when
       the exponent isn't 0) of the 20-bit value's one's complement magnitude,
       with the mantissa inverted on negative values. */
    int32_t  v   = (int32_t) ((uint32_t) val << 12);
    uint32_t mag = v ^ (v >> 31);
    uint32_t ret;
    if (mag < 0x01000000) {
        ret = mag >> 12;
    } else {
        int exp = emu10k1_msb(mag) - 23;
        ret     = (exp << 12) | ((mag >> (11 + exp)) & 0x0fff);
    }
    return (v < 0) ? (0x8000 | (ret ^ 0x0fff)) : ret;
}

static inline uint32_t
emu10k1_dsp_tramdecompress(int16_t val)
{
    /* The reverse; the bits below the mantissa come back as the sign. */
    uint32_t neg = (val < 0) ? 0xffffffff : 0;
    uint32_t w   = (val ^ (neg & 0x0fff)) & 0x7fff;
    int      exp = w >> 12;
    uint32_t ret = exp ? ((0x1000 | (w & 0x0fff)) << (11 + exp)) : (w << 12);
    return (ret ^ neg) >> 12;
}

static void
emu10k1_dsp_decode_opnd(emu10k1_t *dev, int pc, int i, int addr)
{
    /* Default: DSP registers, read as stored, including the flags
       (kept up to date in the register file by the executor). */
    uint32_t *word = &dev->dsp.regs[addr & 0xff];
    uint32_t  mask = 0xffffffff;
    uint32_t  fill = 0;
    int       shift = 0;
    int       wo_cmp = EMU10K1_DSP_WO_NEVER;

    switch (addr) {
        case 0x58 ... 0x59: /* RNGs */
            dev->dsp.code[pc].special |= EMU10K1_DSP_SPECIAL_RNG_A << i;
            break;

        case 0x5b: /* DBAC */
            /* Justified to second most significant bit from the DSP's point of view. */
            mask  = 0x000fffff;
            shift = 11;
            break;

        case 0x100 ... 0x1ff: /* GPR */
            word = &dev->indirect_regs[addr];
            break;

        case 0x200 ... 0x2ff: /* TRAM data */
            /* Justified to most significant bit from the DSP's point of view,
               with the bits below filled from the sign. Read during the next
               instruction, the full value last written by the DSP comes back. */
            word   = &dev->indirect_regs[addr];
            mask   = 0x000fffff;
            fill   = 0x00000fff;
            shift  = 12;
            wo_cmp = addr;
            break;

        case 0x300 ... 0x3ff: /* TRAM address */
            /* Justified to second most significant bit from the DSP's point of view.
               The opcode in the upper bits is discarded and therefore not visible.
               Read during the next instruction, the full value last written by the
               DSP comes back, fraction included. */
            word   = &dev->indirect_regs[addr];
            mask   = 0x000fffff;
            shift  = 11;
            wo_cmp = addr;
            break;

        case 0x00 ... 0x3f: /* inputs and outputs */
            /* Outputs can't be read: either address reads the input. */
            word = &dev->dsp.regs[addr & 0x1f];
            fallthrough;

        case 0x80 ... 0xff: /* unmapped */
            /* These return the last written value *only* when read back during the next instruction. */
            wo_cmp = addr;
            break;

        default:
            break;
    }

    dev->dsp.code[pc].src[i]    = word - dev->indirect_regs;
    dev->dsp.code[pc].mask[i]   = mask;
    dev->dsp.code[pc].fill[i]   = fill;
    if (fill)
        dev->dsp.code[pc].special |= EMU10K1_DSP_SPECIAL_FILL;
    dev->dsp.code[pc].shift[i]  = shift;
    dev->dsp.code[pc].wo_cmp[i] = wo_cmp;
}

#define CLAMP(x, min, max) (((x) < (min)) ? (min) : (((x) > (max)) ? (max) : (x)))
/* A voice adds sample * volume * send amount * 2^14 to an FX bus, where the send amount
   is 1/256ths and the volume 1/65536ths; the voice engine accumulates that in units of
   2^8, which the DSP sees as is. 16-bit audio taken from a DSP output, for playback or
   the capture buffers, is its upper 16 bits. */
#define SAMPLE_16_TO_32(x) ((int32_t) CLAMP((int64_t) (x) * 256, -2147483648LL, 2147483647LL))
#define SAMPLE_32_TO_16(x) ((int16_t) ((int32_t) (x) >> 16))

/* Calculation of effective TRAM addresses (addr + DBAC +- align bit) */
#define tram_addr(align, mask) ((tram_op + dev->dsp.regs[0x5b] + (!!(tram_op & 0x00400000) * (align))) & (mask))
#define itram_addr(align)      tram_addr(align, (sizeof(dev->dsp.itram) / sizeof(dev->dsp.itram[0])) - 1)

/* One frame of the inputs at the AC97 ADC's 48 KHz, the host's input (the
   microphone) in in[0] and in[1] and the line in in in[2] and in[3] (linear
   interpolation; silence while none has come). */
static void
emu10k1_input_frame(emu10k1_t *dev, int *in)
{
    uint32_t i0    = dev->in_rd % EMU10K1_IN_RING;
    uint32_t i1    = (dev->in_rd + 1) % EMU10K1_IN_RING;
    uint32_t avail = dev->in_wr - dev->in_rd;

    /* The host's input comes in blocks; 40 ms in hand keeps the ADC from
       running dry at the end of each block, which would slip samples. */
    if (!dev->in_primed && (avail >= (uint32_t) (dev->in_rate / 25)))
        dev->in_primed = 1;
    if (!dev->in_primed || (avail < 2)) {
        dev->in_primed = 0;
        in[0] = in[1] = in[2] = in[3] = 0;
        return;
    }

    for (int c = 0; c < 4; c++)
        in[c] = (int) (dev->in_ring[i0 * 4 + c] + ((dev->in_ring[i1 * 4 + c] - dev->in_ring[i0 * 4 + c]) * dev->in_frac));

    dev->in_frac += (double) dev->in_rate / 48000.0;
    while ((dev->in_frac >= 1.0) && ((dev->in_wr - dev->in_rd) > 1)) {
        dev->in_frac -= 1.0;
        dev->in_rd++;
    }
    if (dev->in_frac >= 1.0)
        dev->in_frac = 0.0;
}

/* AC97 record gain register: mute, 0 to +22.5 dB in 1.5 dB steps. */
static double
emu10k1_ac97_gain(uint16_t reg, int shift)
{
    if (reg & 0x8000)
        return 0.0;
    return pow(10.0, (((reg >> shift) & 0x0f) * 1.5) / 20.0);
}

/* What the AC97 codec's record select (1Ah) puts on one ADC channel. The
   microphone is the host's input mixed to mono, after the 20 dB boost (0Eh
   bit 6) and before the Mic volume; Line In is the devices cabled to it.
   The stereo mix is what the codec's mixer adds up for its outputs before
   the master volume: Line In and Mic at their volumes, and the PCM the card
   sends to the front DAC at the PCM Out volume; the mono mix is its two
   channels averaged. CD, video, aux and phone have nothing. */
static int
emu10k1_ac97_source(emu10k1_t *dev, int sel, int right, const int *in, int mic, const int *pcm)
{
    double val;
    int    vol_l;
    int    vol_r;

    switch (sel) {
        case 0: /* Mic */
            return mic;

        case 4: /* Line In */
            return in[2 + right];

        case 5: /* Stereo Mix */
            ac97_codec_getattn(dev->codec, 0x10, &vol_l, &vol_r);
            val = ((double) in[2 + right] * (right ? vol_r : vol_l)) / 32767.0;
            ac97_codec_getattn(dev->codec, 0x0e, &vol_l, &vol_r);
            val += ((double) mic * vol_r) / 32767.0;
            val += ((double) pcm[right] * (right ? dev->pcm_vol_r : dev->pcm_vol_l)) / 32767.0;
            return (int) val;

        case 6: /* Mono Mix */
            return (emu10k1_ac97_source(dev, 5, 0, in, mic, pcm) + emu10k1_ac97_source(dev, 5, 1, in, mic, pcm)) / 2;

        default: /* CD, video, aux, phone */
            return 0;
    }
}

/* The AC97 codec's ADCs, which feed the DSP's EXTIN 0x10 and 0x11 (stereo) and,
   with a codec that has a dedicated microphone ADC, 0x1E (mono). The real card's
   STAC9708 has none, and that input reads 0 whatever the record source. Samples
   arrive left-justified: the STAC9708's 18 bits occupy bits 31:14. An ADC powered
   down (PR0, or PRL for the microphone) leaves its input at the last sample. out
   is the frame the card sends to the front DAC, which the stereo mix takes back;
   with HCFG_AUDIOENABLE clear the codec gets none, but its ADC keeps running. */
static void
emu10k1_ac97_adc(emu10k1_t *dev, const int32_t *out)
{
    int in[4];
    int pcm[2] = { 0, 0 };
    int mic;

    if (!dev->codec)
        return;

    emu10k1_input_frame(dev, in);

    mic = (in[0] + in[1]) / 2;
    if (ac97_codec_readw(dev->codec, 0x0e) & 0x0040) /* 20 dB boost */
        mic *= 10;

    uint16_t reg = ac97_codec_readw(dev->codec, 0x1c);
    if (reg != dev->in_gain_reg[0]) {
        dev->in_gain_reg[0] = reg;
        dev->in_gain[0]     = emu10k1_ac97_gain(reg, 8);
        dev->in_gain[1]     = emu10k1_ac97_gain(reg, 0);
    }
    if (!(ac97_codec_readw(dev->codec, 0x26) & 0x0100)) { /* PR0 */
        uint16_t sel = ac97_codec_readw(dev->codec, 0x1a);

        if (dev->io_regs[0x14] & 0x01) { /* HCFG_AUDIOENABLE */
            pcm[0] = out[0];
            pcm[1] = out[1];
        }
        dev->dsp.regs[0x10] = (uint32_t) CLAMP((int) (emu10k1_ac97_source(dev, (sel >> 8) & 7, 0, in, mic, pcm) * dev->in_gain[0]), -32768, 32767) << 16;
        dev->dsp.regs[0x11] = (uint32_t) CLAMP((int) (emu10k1_ac97_source(dev, sel & 7, 1, in, mic, pcm) * dev->in_gain[1]), -32768, 32767) << 16;
    }

    if (dev->codec_mic_adc && !(ac97_codec_readw(dev->codec, 0x2a) & AC97_PRL)) {
        reg = ac97_codec_readw(dev->codec, 0x1e);
        if (reg != dev->in_gain_reg[1]) {
            dev->in_gain_reg[1] = reg;
            dev->in_gain[2]     = emu10k1_ac97_gain(reg, 0);
        }
        dev->dsp.regs[0x1e] = (uint32_t) CLAMP((int) (mic * dev->in_gain[2]), -32768, 32767) << 16;
    }
}

/* A capture buffer's sample rate converter: averages the DSP outputs over each period
   of the buffer's rate. The real one is a filter that rings for about 20 samples after
   a transient; only its gain at DC, which depends on the rate, is reproduced. */
static int
emu10k1_capture_src(emu10k1_capture_src_t *src, uint32_t rate, uint32_t gain, int32_t l, int32_t r, int16_t *out)
{
    src->acc[0] += l;
    src->acc[1] += r;
    src->count++;
    src->phase += rate;
    if (src->phase < 48000)
        return 0;
    src->phase -= 48000;

    out[0] = SAMPLE_32_TO_16(((src->acc[0] * gain) >> 14) / src->count);
    out[1] = SAMPLE_32_TO_16(((src->acc[1] * gain) >> 14) / src->count);

    src->acc[0] = src->acc[1] = 0;
    src->count                = 0;
    return 1;
}

/* The EMU10K1 sends the front pair (0x20/0x21) on AC-Link output slots 3/4, and when
   enabled in AC97SLOT, 0x31/0x32 (bits 4/5) on slots 7/8 and 0x2D/0x2E (bits 0/1) on
   slots 6/9, as measured on an SB0220 with the STAC9708's surround DAC (on the
   Center/LFE jack) looped back to Line In, through its slot mapping register. The
   codec decides which slots its front DAC takes; only the front output is emulated. */
static void
emu10k1_update_slots(emu10k1_t *dev)
{
    uint32_t slots   = dev->indirect_regs[0x5f];
    uint8_t  src[12] = { [3] = 0x20, [4] = 0x21 };
    int      l;
    int      r;

    dev->front_src[0] = 0x20;
    dev->front_src[1] = 0x21;
    if (!dev->codec)
        return;

    if (slots & 0x01)
        src[6] = 0x2d;
    if (slots & 0x02)
        src[9] = 0x2e;
    if (slots & 0x10)
        src[7] = 0x31;
    if (slots & 0x20)
        src[8] = 0x32;

    ac97_codec_getslots(dev->codec, 0x18, &l, &r);
    dev->front_src[0] = src[l];
    dev->front_src[1] = src[r];
}

void
emu10k1_dsp_exec(emu10k1_t *dev, int pos, int32_t *buf)
{
    /* Wait for DSP thread. */
    while (!atomic_load_explicit(&dev->dsp.done, memory_order_acquire))
        thread_pause();
    atomic_store_explicit(&dev->dsp.done, 0, memory_order_relaxed);

    /* Send DSP outputs from the previous run to the audio buffer.
       This should actually be 20 bits sent to the AC97 codec. */
    buf[0] = dev->front_src[0] ? SAMPLE_32_TO_16(dev->dsp.regs[dev->front_src[0]]) : 0;
    buf[1] = dev->front_src[1] ? SAMPLE_32_TO_16(dev->dsp.regs[dev->front_src[1]]) : 0;

    /* Loop DSP outputs back into the FX capture buffer if enabled. */
    int i;
    if (dev->indirect_regs[0x43] && dev->indirect_regs[0x4b]) { /* any FXWC and FXBS set? */
        /* Note that for all capture buffers, neither the base
           nor the size are necessarily aligned to a power of 2. */
        int      buf_size  = record_buffer_sizes[dev->indirect_regs[0x4b]];
        uint32_t base_addr = dev->indirect_regs[0x47];
        uint32_t idx       = dev->indirect_regs[0x65];

        /* The selected outputs are written in the order 30, 31, 0, 1 ... 29, as the upper
           16 bits of each. The buffer wraps between any two words, splitting a frame
           when the frame size doesn't divide the buffer size. */
        uint32_t fxwc = (dev->indirect_regs[0x43] >> 30) | (dev->indirect_regs[0x43] << 2);
        do {
            mem_writew_phys(base_addr + idx, dev->dsp.regs[0x20 | ((emu10k1_lsb(fxwc) + 30) & 31)] >> 16);
            idx += 2;
            if (UNLIKELY(idx >= buf_size))
                idx %= buf_size;
            fxwc &= fxwc - 1;
        } while (fxwc);
        dev->indirect_regs[0x65] = idx; /* write new position */

        /* Process loop interrupts. */
        buf_size /= 2; /* compare against half buffer size */
        if (!dev->fxbuf_half_looped && (idx >= buf_size)) {
            dev->temp_ipr |= (AS_U32(dev->io_regs[0x0c]) & 0x00000020) ? 0x00001000 : 0; /* INTE_EFXBUFENABLE -> IPR_EFXBUFHALFFULL */
            dev->fxbuf_half_looped = 1;
        } else if (dev->fxbuf_half_looped && (idx < buf_size)) {
            dev->temp_ipr |= (AS_U32(dev->io_regs[0x0c]) & 0x00000020) ? 0x00002000 : 0; /* INTE_EFXBUFENABLE -> IPR_EFXBUFFULL */
            dev->fxbuf_half_looped = 0;
        }
    }

    /* Feed samples into the regular capture buffers, through their sample rate converters. */
    int16_t cap[2];
    if (UNLIKELY(dev->indirect_regs[0x49]) && /* any MICBS set? */
        emu10k1_capture_src(&dev->mic_src, EMU10K1_MIC_RATE, EMU10K1_MIC_GAIN, dev->dsp.regs[0x2c], 0, cap)) {
        int      buf_size  = record_buffer_sizes[dev->indirect_regs[0x49]];
        uint32_t base_addr = dev->indirect_regs[0x45];
        uint32_t idx       = dev->indirect_regs[0x63 + (dev->type != EMU10K1)];

        mem_writew_phys(base_addr + idx, cap[0]);
        dev->indirect_regs[0x63 + (dev->type != EMU10K1)] = (idx + 2) % buf_size; /* write new position */

        /* Process loop interrupts. */
        buf_size /= 2; /* compare against half buffer size */
        if (!dev->micbuf_half_looped && (idx >= buf_size)) {
            dev->temp_ipr |= (AS_U32(dev->io_regs[0x0c]) & 0x00000080) ? 0x00010000 : 0; /* INTE_MICBUFENABLE -> IPR_MICBUFHALFFULL */
            dev->micbuf_half_looped = 1;
        } else if (dev->micbuf_half_looped && (idx < buf_size)) {
            dev->temp_ipr |= (AS_U32(dev->io_regs[0x0c]) & 0x00000080) ? 0x00020000 : 0; /* INTE_MICBUFENABLE -> IPR_MICBUFFULL */
            dev->micbuf_half_looped = 0;
        }
    }

    /* ADCCR selects the channels (none stops the buffer) and the rate. */
    int adc_chans;
    int adc_rate;
    if (dev->type == EMU10K1) {
        adc_chans = (dev->indirect_regs[0x42] >> 3) & 3;
        adc_rate  = MIN(dev->indirect_regs[0x42] & 0x07, (sizeof(emu10k1_adc_rates) / sizeof(emu10k1_adc_rates[0])) - 1);
    } else {
        adc_chans = (dev->indirect_regs[0x42] >> 4) & 3;
        adc_rate  = MIN(dev->indirect_regs[0x42] & 0x0f, (sizeof(emu10k2_adc_rates) / sizeof(emu10k2_adc_rates[0])) - 1);
    }
    if (UNLIKELY(dev->indirect_regs[0x4a]) && adc_chans && /* any ADCBS and channels set? */
        emu10k1_capture_src(&dev->adc_src,
                            (dev->type == EMU10K1) ? emu10k1_adc_rates[adc_rate].rate : emu10k2_adc_rates[adc_rate].rate,
                            (dev->type == EMU10K1) ? emu10k1_adc_rates[adc_rate].gain : emu10k2_adc_rates[adc_rate].gain,
                            dev->dsp.regs[0x2a], dev->dsp.regs[0x2b], cap)) {
        int      buf_size  = record_buffer_sizes[dev->indirect_regs[0x4a]];
        uint32_t base_addr = dev->indirect_regs[0x46];
        uint32_t idx       = dev->indirect_regs[0x64 - (dev->type != EMU10K1)];

        if (adc_chans == 3) {
            mem_writel_phys(base_addr + idx, (uint16_t) cap[0] | ((uint16_t) cap[1] << 16));
            dev->indirect_regs[0x64 - (dev->type != EMU10K1)] = (idx + 4) % buf_size; /* write new position */
        } else { /* mono: left or right only */
            mem_writew_phys(base_addr + idx, cap[adc_chans - 1]);
            dev->indirect_regs[0x64 - (dev->type != EMU10K1)] = (idx + 2) % buf_size;
        }

        /* Process loop interrupts. */
        buf_size /= 2; /* compare against half buffer size */
        if (!dev->adcbuf_half_looped && (idx >= buf_size)) {
            dev->temp_ipr |= (AS_U32(dev->io_regs[0x0c]) & 0x00000040) ? 0x00004000 : 0; /* INTE_ADCBUFENABLE -> IPR_ADCBUFHALFFULL */
            dev->adcbuf_half_looped = 1;
        } else if (dev->adcbuf_half_looped && (idx < buf_size)) {
            dev->temp_ipr |= (AS_U32(dev->io_regs[0x0c]) & 0x00000040) ? 0x00008000 : 0; /* INTE_ADCBUFENABLE -> IPR_ADCBUFFULL */
            dev->adcbuf_half_looped = 0;
        }
    }

    /* Populate the AC97 ADC inputs. */
    emu10k1_ac97_adc(dev, buf);

    /* Populate FX bus inputs. */
#ifdef EMU10K1_SAMPLE_DUMP
    int16_t fx_samples[dev->emu8k.emu10k1_fxbuses];
    int16_t out_samples[dev->emu8k.emu10k1_fxbuses];
#endif
    for (i = 0; i < dev->emu8k.emu10k1_fxbuses; i++) {
#ifdef EMU10K1_SAMPLE_DUMP
        fx_samples[i]  = CLAMP(dev->emu8k.fx_buffer[pos][i] >> 8, -32768, 32767);
        out_samples[i] = SAMPLE_32_TO_16(dev->dsp.regs[0x20 | i]); /* from previous run */
#endif
        dev->dsp.regs[i] = SAMPLE_16_TO_32(dev->emu8k.fx_buffer[pos][i]);
        if (dev->type != EMU10K1)
            dev->dsp.regs[0x20 | i] = dev->dsp.regs[i];
    }

    /* Each output starts the sample as its input, FX buses and external inputs
       alike, so any the program doesn't write pass their input through. */
    if (dev->type == EMU10K1)
        memcpy(&dev->dsp.regs[0x20], &dev->dsp.regs[0x00], 32 * sizeof(dev->dsp.regs[0]));
#ifdef EMU10K1_SAMPLE_DUMP
    if (sample_dump_f[0])
        fwrite(fx_samples, sizeof(fx_samples[0]), dev->emu8k.emu10k1_fxbuses, sample_dump_f[0]);
    if (sample_dump_f[1])
        fwrite(out_samples, sizeof(out_samples[0]), dev->emu8k.emu10k1_fxbuses, sample_dump_f[1]);
#endif

    /* Don't execute if the DSP is paused: the DSP thread is left idle, with its
       hand-off marked done for the next sample, and the inputs pass through. */
    if ((dev->indirect_regs[0x52] & 0x00008000) || UNLIKELY(dev->dsp.pause)) {
        if (dev->type != EMU10K1)
            memset(&dev->dsp.regs[0x20], 0, 32 * sizeof(dev->dsp.regs[0]));
        atomic_store_explicit(&dev->dsp.done, 1, memory_order_release);
        return;
    }

    /* Decrement DBAC. */
    dev->dsp.regs[0x5b] = (dev->dsp.regs[0x5b] - 1) & 0xfffff;

    /* External TRAM is accessed by the DSP thread, unless HCFG_LOCKTANKCACHE is set. */
    dev->dsp.etram_access = !(dev->io_regs[0x14] & 0x04);

    /* Wake DSP thread. The sequentially consistent go store and sleeping load
       pair with the opposite ones in the DSP thread, so either the DSP thread
       sees go before sleeping, or this sees it sleeping and signals the event. */
    atomic_store(&dev->dsp.go, 1);
    if (atomic_load(&dev->dsp.sleeping))
        thread_set_event(dev->dsp.wake_dsp_thread);
}

#define RAW_FETCH()    AS_U64(dev->indirect_regs[0x400 + (pc << 1)])
#define RAW_A()        ((RAW_FETCH() >> 32) & 0x3ff)
#define RAW_X()        ((RAW_FETCH() >> 10) & 0x3ff)
#define RAW_Y()        (RAW_FETCH() & 0x3ff)
#define ANY_REG(v)     ((insn->r == (v)) || (RAW_A() == (v)) || (RAW_X() == (v)) || (RAW_Y() == (v)))
#define ANY_REG_VAL(v) ((rval == (v)) || (aval == (v)) || (xval == (v)) || (yval == (v)))
#if 0
#define EMU10K1_DSP_TRACE dev->dsp.regs[0] && (ANY_REG(0x00) || ANY_REG(0x04) || ANY_REG(0x20) || ANY_REG(0x100) || ANY_REG(0x102) || ANY_REG(0x10c) || ANY_REG(0x114))
#endif
#ifdef ENABLE_EMU10K1_DSP_TRACE /* trace while Shift is held */
extern uint8_t keyboard_get_shift(void);
#    define EMU10K1_DSP_TRACE (keyboard_get_shift() & 0x01)
#endif

static void
emu10k1_dsp_decode_insn(emu10k1_t *dev, int pc)
{
    uint64_t fetch = AS_U64(dev->indirect_regs[0x400 + (pc << 1)]);
    int      op    = (fetch >> (*OP_BASE ^ 014)) & 0xf;
    int      a     = (fetch >> 32) & 0x3ff;
    int      x     = (fetch >> 10) & 0x3ff;
    int      y     = fetch & 0x3ff;
    int      r     = (fetch >> 42) & 0x3ff;

    dev->dsp.code[pc].op      = op;
    dev->dsp.code[pc].special = 0;
    emu10k1_dsp_decode_opnd(dev, pc, 0, a);
    emu10k1_dsp_decode_opnd(dev, pc, 1, x);
    emu10k1_dsp_decode_opnd(dev, pc, 2, y);
    if (((x & 0x300) == 0x100) && ((y & 0x300) == 0x100))
        dev->dsp.code[pc].special |= EMU10K1_DSP_SPECIAL_GPRXY;

    /* The A operand has some special cases. */
    if ((a == 0x56) && (op != 0x07))
        dev->dsp.code[pc].amode = EMU10K1_DSP_A_ACC;
    else if ((a == 0x57) && (op != 0x07))
        dev->dsp.code[pc].amode = EMU10K1_DSP_A_FLAGS;
    else
        dev->dsp.code[pc].amode = EMU10K1_DSP_A_NORMAL;

    /* A also reads back the result written two instructions before to its
       address, if that instruction wasn't skipped: on MACMV, which moves A
       as read earlier than it is read for arithmetic, at any address (and
       never the result written by the previous instruction), on anything
       else at the addresses that are not storage, being constants, the
       noise generators, the interrupt register, DBAC or unmapped. */
    if (op == 0x07) {
        dev->dsp.code[pc].fwd_a     = a;
        dev->dsp.code[pc].wo_cmp[0] = EMU10K1_DSP_WO_NEVER;
    } else if (((a >= 0x40) && (a <= 0x55)) || ((a >= 0x58) && (a <= 0xff))) {
        dev->dsp.code[pc].fwd_a = a;
    } else {
        dev->dsp.code[pc].fwd_a = EMU10K1_DSP_WO_NEVER;
    }

    /* Result operand. */
    uint32_t *word  = &dev->dsp.sink;
    uint32_t  keep  = 0x00000000;
    uint32_t  mask  = 0xffffffff;
    int       shift = 0;
    switch (r) {
        case 0x00 ... 0x3f: /* external and FX bus inputs and outputs */
            /* Inputs can't be written: either address writes the output. */
            word = &dev->dsp.regs[0x20 | (r & 0x1f)];
            break;

        case 0x5a: /* interrupt register */
            dev->dsp.code[pc].special |= EMU10K1_DSP_SPECIAL_INT;
            break;

        case 0x100 ... 0x1ff: /* GPR */
            word = &dev->indirect_regs[r];
            break;

        case 0x200 ... 0x2ff: /* TRAM data */
            /* Justified to most significant bit from the DSP's point of view. */
            word  = &dev->indirect_regs[r];
            mask  = 0x000fffff;
            shift = 12;
            break;

        case 0x300 ... 0x3ff: /* TRAM address */
            /* Justified to second most significant bit from the DSP's point of view.
               The opcode in the upper bits is inaccessible and must be kept intact. */
            word  = &dev->indirect_regs[r];
            keep  = 0xfff00000;
            mask  = 0x000fffff;
            shift = 11;
            break;

        default: /* not writable */
            break;
    }
    dev->dsp.code[pc].r      = r;
    dev->dsp.code[pc].dst    = word - dev->indirect_regs;
    dev->dsp.code[pc].dkeep  = keep;
    dev->dsp.code[pc].dmask  = mask;
    dev->dsp.code[pc].dshift = shift;
}

/* Instructions that only read constants and write nowhere always leave the
   same accumulator and flags behind, which depend on nothing before them,
   unless the two instructions before wrote other values to the constants
   they read as A, which is checked when a run is entered. A run of them can
   be replaced by the state the last one leaves (and the results the last
   two write, for later instructions to read back), plus what the others
   leave in the debug register; this is common in the unused part of a
   program. Each instruction's run data is derived from its own and the
   next instruction's, so an instruction must be analyzed after the next one.
   Returns whether the instruction is part of a run. */
static int
emu10k1_dsp_analyze_run(emu10k1_t *dev, int pc)
{
    uint64_t fetch = AS_U64(dev->indirect_regs[0x400 + (pc << 1)]);
    int      y     = fetch & 0x3ff;
    int      x     = (fetch >> 10) & 0x3ff;
    int      a     = (fetch >> 32) & 0x3ff;
    int      r     = (fetch >> 42) & 0x3ff;
    int      op    = dev->dsp.code[pc].op;
    if ((op == 0x07) || emu10k1_dsp_flags_kept[op] || (a < 0x40) || (a > 0x55) || (x < 0x40) || (x > 0x55) || (y < 0x40) || (y > 0x55) ||
        (r < 0x40) || (r == 0x5a) || (r > 0x7f)) {
        dev->dsp.code[pc].run_end = 0;
        return 0;
    }

    emu10k1_dsp_state_t st   = { .acc = 0, .flags = 0, .skip = 0 };
    int32_t             rval = emu10k1_dsp_op(&st, op, (int32_t) dev->dsp.regs[a], dev->dsp.regs[x], dev->dsp.regs[y]);

    /* A constant written over with a different value would be read back as A two
       instructions later, so such an instruction is left out of runs; then all
       the values read back as A within a run are the constants themselves. */
    if ((r <= 0x55) && (rval != (int32_t) dev->dsp.regs[r])) {
        dev->dsp.code[pc].run_end = 0;
        return 0;
    }

    st.flags |= ((rval < -0x40000000) || (rval >= 0x40000000)) | ((rval < 0) << 2) | ((rval == 0) << 3);
    dev->dsp.code[pc].const_flags = st.flags;
    dev->dsp.code[pc].const_rval  = rval;
    if ((pc == 0x1ff) || !dev->dsp.code[pc + 1].run_end) { /* last instruction of a run */
        dev->dsp.code[pc].run_end   = pc + 1;
        dev->dsp.code[pc].run_sat   = (st.flags & 0x10) ? pc : -1;
        dev->dsp.code[pc].run_acc   = st.acc;
        dev->dsp.code[pc].run_frac  = st.frac;
        dev->dsp.code[pc].run_flags = st.flags;
    } else {
        dev->dsp.code[pc].run_end   = dev->dsp.code[pc + 1].run_end;
        dev->dsp.code[pc].run_sat   = ((dev->dsp.code[pc + 1].run_sat < 0) && (st.flags & 0x10)) ? pc : dev->dsp.code[pc + 1].run_sat;
        dev->dsp.code[pc].run_acc   = dev->dsp.code[pc + 1].run_acc;
        dev->dsp.code[pc].run_frac  = dev->dsp.code[pc + 1].run_frac;
        dev->dsp.code[pc].run_flags = dev->dsp.code[pc + 1].run_flags;
    }
    return 1;
}

/* Decode the instructions changed since the last run. Their run data is
   updated along with that of the run leading into each, which may change. */
static void
emu10k1_dsp_decode(emu10k1_t *dev)
{
    uint32_t dirty[16];
    int      lo = 0x200;
    int      hi = -1;

    atomic_store_explicit(&dev->dsp.code_dirty_any, 0, memory_order_relaxed);
    for (int i = 0; i < 16; i++) {
        dirty[i] = atomic_exchange_explicit(&dev->dsp.code_dirty[i], 0, memory_order_acq_rel);
        for (uint32_t bits = dirty[i]; bits; bits &= bits - 1) {
            int pc = (i << 5) | emu10k1_lsb(bits);
            emu10k1_dsp_decode_insn(dev, pc);
            lo = MIN(lo, pc);
            hi = pc;
        }
    }

    int chain = 0;
    for (int pc = hi; pc >= 0; pc--) {
        int changed = (dirty[pc >> 5] >> (pc & 31)) & 1;
        if (changed)
            chain = emu10k1_dsp_analyze_run(dev, pc) | 1; /* the run before may have ended here */
        else if (chain)
            chain = emu10k1_dsp_analyze_run(dev, pc);
        else if (pc < lo)
            break;
    }
}

/* Mark an instruction for decoding before the next run. */
static void
emu10k1_dsp_code_changed(emu10k1_t *dev, int pc)
{
    atomic_fetch_or_explicit(&dev->dsp.code_dirty[pc >> 5], 1U << (pc & 31), memory_order_release);
    atomic_store_explicit(&dev->dsp.code_dirty_any, 1, memory_order_release);
}

/* The TRAM engine works through the TRAM slots while the microcode runs, taking a
   slot's write data three instructions before it hands over the slot's read: internal
   slot n takes its write before instruction 3n - 1 and its read arrives before
   instruction 3n + 2, then external slot n takes its write before instruction
   383 + 4n and its read arrives before instruction 386 + 4n. A program writing a
   data register too late has the write go out on the next sample, and one reading
   it too early gets the previous sample's read. External slots 30 and 31 already use
   the next sample's DBAC. The accesses are numbered in that order: access 2n writes
   slot n, access 2n + 1 reads it, with slots 128 onwards being the external ones. */
#define EMU10K1_TRAM_ACCESSES 0x140
#define EMU10K1_TRAM_ACCESS_PC(i) (((i) < 0x100) ? ((3 * ((i) >> 1)) + (((i) & 1) ? 2 : -1)) : \
                                                   ((4 * (((i) - 0x100) >> 1)) + (((i) & 1) ? 386 : 383)))

static inline uint32_t
emu10k1_dsp_etram_addr(emu10k1_t *dev, int tram, int align)
{
    uint32_t tram_op = dev->indirect_regs[0x380 | tram];
    uint32_t base    = tram_op + dev->dsp.regs[0x5b] - (tram >= 30); /* next sample's DBAC from slot 30 on */

    if (tram_op & 0x00400000) /* ALIGN */
        base += align;
    return dev->indirect_regs[0x41] + ((base & dev->dsp.etram_mask) << 1);
}

static inline void
emu10k1_dsp_tram_access(emu10k1_t *dev, int access)
{
    int      tram = access >> 1;
    uint32_t tram_op;
    uint32_t addr;

    /* The CLEAR flag has no measurable effect on internal or external TRAM, with or without
       ALIGN: it neither clears the location on its own nor after a READ, it doesn't stop a
       WRITE, and the data register reads the same. Nor does it clear anything while the DSP
       is halted or the tank cache is locked. Creative's effects set it on delay line taps,
       which must keep the data for the taps further down the line. */
    if (tram < 0x80) {
        tram_op = dev->indirect_regs[0x300 | tram];
        if (access & 1) {
            if (tram_op & 0x00100000) /* READ */
                dev->indirect_regs[0x200 | tram] = emu10k1_dsp_tramdecompress(dev->dsp.itram[itram_addr(-1)]);
        } else if (tram_op & 0x00200000) { /* WRITE */
            dev->dsp.itram[itram_addr(1)] = emu10k1_dsp_tramcompress(dev->indirect_regs[0x200 | tram]);
        }
        return;
    }

    /* External TRAM is accessed on the DSP thread, as the chip does through bus
       master cycles, with the memory map locked from the first external access
       until the end of the run so that a rebuild on another thread isn't seen half
       done. Only plain memory is accessed: a device's handlers are not safe to call
       from this thread, so TRAM placed on a device reads as an empty bus and drops
       writes. Drivers always place it in system RAM. Unlike the hardware, which goes
       through a write-back cache, a write is visible to reads right away; that only
       matters for delay lines shorter than a few dozen samples, which drivers keep
       in internal TRAM. */
    if (!dev->dsp.etram_access) {
        /* With HCFG_LOCKTANKCACHE set, reads return zero and writes are dropped. */
        if ((access & 1) && (dev->indirect_regs[0x380 | (tram & 0x1f)] & 0x00100000))
            dev->indirect_regs[0x280 | (tram & 0x1f)] = 0;
        return;
    }
    if (access == 0x100)
        mem_mapping_lock();
    tram &= 0x1f;
    tram_op = dev->indirect_regs[0x380 | tram];
    if (access & 1) {
        if (tram_op & 0x00100000) { /* READ */
            addr                             = emu10k1_dsp_etram_addr(dev, tram, -1);
            dev->indirect_regs[0x280 | tram] = emu10k1_dsp_tramdecompress(mem_phys_ptr(addr, 2) ? mem_readw_phys(addr) : 0xffff);
        }
    } else if (tram_op & 0x00200000) { /* WRITE */
        addr = emu10k1_dsp_etram_addr(dev, tram, 1);
        if (mem_phys_ptr(addr, 2))
            mem_writew_phys(addr, emu10k1_dsp_tramcompress(dev->indirect_regs[0x280 | tram]));
    }
}

#define EMU10K1_DSP_OPND(i) ((regs[insn->src[i]] & insn->mask[i]) << insn->shift[i])

/* Start skipping a number of instructions from pc first, which can go on
   into the next pass. A skipped instruction only calculates the accumulator,
   so the ones before the last that doesn't use the accumulator it is given
   are left out. Returns the instruction to go on from, leaving the number
   of instructions still to skip from there. */
static inline int
emu10k1_dsp_skip_start(emu10k1_t *dev, int first, int *skip)
{
    int last = first + *skip - 1;
    int pc   = MIN(last, 0x1ff);
    if (pc < first)
        return first;
    while ((pc > first) && ((dev->dsp.code[pc].amode == EMU10K1_DSP_A_ACC) || (dev->dsp.code[pc].op == 0x07)))
        pc--;
    *skip = last - pc + 1;
    return pc;
}

static void
emu10k1_dsp_run(emu10k1_t *dev)
{
    /* Instructions are decoded once after they change. */
    if (atomic_load_explicit(&dev->dsp.code_dirty_any, memory_order_acquire))
        emu10k1_dsp_decode(dev);

    /* Run state is kept local and stored back at the end. */
    uint32_t           *regs        = dev->indirect_regs;
    emu10k1_dsp_state_t st          = { .acc = dev->dsp.acc, .frac = dev->dsp.frac, .flags = dev->dsp.regs[0x57], .skip = dev->dsp.skip, .skip_len = dev->dsp.skip_len };
    int                 step_pc     = regs[0x52] & 0x1ff; /* DBG reports the flags this instruction leaves, */
    int                 step_flags  = -1;
    int                 sat_pc      = -1; /* and the last instruction that saturated */
    uint32_t            p1_reg      = dev->dsp.pipe_r[0]; /* result written by the previous instruction, */
    uint32_t            p1_val      = dev->dsp.pipe_v[0];
    uint32_t            p2_reg      = dev->dsp.pipe_r[1]; /* and by the one before, carried across passes */
    uint32_t            p2_val      = dev->dsp.pipe_v[1];
    int                 pc          = 0;
    int                 tram_access = 0; /* next TRAM access, see EMU10K1_TRAM_ACCESS_PC */
    int                 tram_pc     = EMU10K1_TRAM_ACCESS_PC(0);

    /* Go on skipping from the previous pass. Skipped instructions write nothing. */
    if (UNLIKELY(st.skip)) {
        pc = emu10k1_dsp_skip_start(dev, 0, &st.skip);
        if (pc > 0) {
            p2_reg = (pc > 1) ? EMU10K1_DSP_WO_NONE : p1_reg;
            p2_val = p1_val;
            p1_reg = EMU10K1_DSP_WO_NONE;
        }
    }

    while (pc < 0x200) {
        /* Make the TRAM accesses due before this instruction. */
        if (UNLIKELY(pc >= tram_pc)) {
            do
                emu10k1_dsp_tram_access(dev, tram_access++);
            while ((tram_access < EMU10K1_TRAM_ACCESSES) && (EMU10K1_TRAM_ACCESS_PC(tram_access) <= pc));
            tram_pc = (tram_access < EMU10K1_TRAM_ACCESSES) ? EMU10K1_TRAM_ACCESS_PC(tram_access) : 0x200;
        }

        const typeof(dev->dsp.code[0]) *insn = &dev->dsp.code[pc];
        int                             op   = insn->op;
        int64_t                         aval;
        int32_t                         xval;
        int32_t                         yval;

        /* Execute a run of constant-only instructions in one go, unless the
           results its first two instructions read back as A are not the constants. */
        if (insn->run_end && !st.skip && ((insn->fwd_a != p2_reg) || (p2_val == dev->dsp.regs[insn->fwd_a])) &&
            ((insn->run_end == (pc + 1)) || (insn[1].fwd_a != p1_reg) || (p1_val == dev->dsp.regs[insn[1].fwd_a]))) {
            const typeof(dev->dsp.code[0]) *last = &dev->dsp.code[insn->run_end - 1];
            st.acc              = insn->run_acc;
            st.frac             = insn->run_frac;
            st.flags            = insn->run_flags;
            dev->dsp.regs[0x57] = st.flags;
            if (insn->run_sat >= 0)
                sat_pc = insn->run_sat;
            if ((step_pc >= pc) && (step_pc < insn->run_end))
                step_flags = dev->dsp.code[step_pc].const_flags;
            if (last == insn) {
                p2_reg = p1_reg;
                p2_val = p1_val;
            } else {
                p2_reg = last[-1].r;
                p2_val = last[-1].const_rval;
            }
            p1_reg = last->r;
            p1_val = last->const_rval;
            pc     = insn->run_end;
            continue;
        }

        /* Read operands. */
        if (LIKELY(!(insn->special & (EMU10K1_DSP_SPECIAL_RNG_A | EMU10K1_DSP_SPECIAL_RNG_X | EMU10K1_DSP_SPECIAL_RNG_Y)))) {
            aval = (int32_t) EMU10K1_DSP_OPND(0);
            xval = EMU10K1_DSP_OPND(1);
            yval = EMU10K1_DSP_OPND(2);
        } else {
            /* The random number generators are read in operand order. */
            aval = (int32_t) ((insn->special & EMU10K1_DSP_SPECIAL_RNG_A) ? (random_generate() << 12) : EMU10K1_DSP_OPND(0));
            xval = (insn->special & EMU10K1_DSP_SPECIAL_RNG_X) ? (random_generate() << 12) : EMU10K1_DSP_OPND(1);
            yval = (insn->special & EMU10K1_DSP_SPECIAL_RNG_Y) ? (random_generate() << 12) : EMU10K1_DSP_OPND(2);
        }
        if (UNLIKELY(insn->special & EMU10K1_DSP_SPECIAL_FILL)) {
            /* TRAM data: the bits below the 20-bit value are filled from its sign. */
            aval = (int32_t) (aval | (((int32_t) aval >> 31) & insn->fill[0]));
            xval |= (xval >> 31) & insn->fill[1];
            yval |= (yval >> 31) & insn->fill[2];
        }

        /* Results read back, as they were written: the one written two instructions
           before (A only), then the one written by the previous instruction. */
        if (UNLIKELY(insn->fwd_a == p2_reg))
            aval = (int32_t) p2_val;
        if (UNLIKELY(insn->wo_cmp[0] == p1_reg))
            aval = (int32_t) p1_val;
        if (UNLIKELY(insn->wo_cmp[1] == p1_reg))
            xval = p1_val;
        if (UNLIKELY(insn->wo_cmp[2] == p1_reg))
            yval = p1_val;

        /* The A operand has some special cases which read as 0 if not fulfilled. */
        st.afrac = 0;
        st.a_acc = 0;
        if (UNLIKELY(insn->amode)) {
            switch (insn->amode) {
                case EMU10K1_DSP_A_ACC:
                    /* Accumulator can only be specified as A, except on MACMV where it can't be read. */
                    aval     = st.acc;
                    st.afrac = st.frac;
                    st.a_acc = 1;
                    break;

                default:
                    /* The flags are read into the lowest bits of A's fraction, with the
                       integer part 0, except on MACMV, which moves them as they are. */
                    st.afrac = aval;
                    aval     = 0;
                    break;
            }
        }

        /* Clear flags now, as operation code may set them, keeping
           the ones the operation passes on from the previous one. */
        uint32_t prev_flags = st.flags;
        int      skipped    = st.skip;
        st.flags            = 0;

        /* A skipped instruction with GPRs as X and Y reads Y's value as X too,
           unless it is the first one skipped or one of the last two. (With other
           Y operands, a GPR as X reads something else, which isn't emulated.) */
        if (UNLIKELY((skipped >= 3) && (skipped != st.skip_len) && (insn->special & EMU10K1_DSP_SPECIAL_GPRXY)))
            xval = yval;

        /* Execute operation. */
        int32_t rval = emu10k1_dsp_op(&st, op, aval, xval, yval);

        /* A skipped instruction only calculates the accumulator: it
           leaves the flags alone, writes no result and doesn't skip. */
        if (UNLIKELY(skipped)) {
            st.flags = prev_flags;
            st.skip  = skipped - 1;
            p2_reg   = p1_reg;
            p2_val   = p1_val;
            p1_reg   = EMU10K1_DSP_WO_NONE;
            pc++;
            continue;
        }

        /* Calculate remaining flags, unless we just processed a SKIP. */
        if (LIKELY(op != 0xf))
            st.flags |= ((rval < -0x40000000) || (rval >= 0x40000000)) | /* N = 0x01 */
                ((rval < 0) << 2) |                                      /* M = 0x04 */
                ((rval == 0) << 3);                                      /* Z = 0x08 */
        st.flags = (prev_flags & emu10k1_dsp_flags_kept[op]) | (st.flags & ~emu10k1_dsp_flags_kept[op]);
        dev->dsp.regs[0x57] = st.flags;

#ifdef EMU10K1_DSP_TRACE
        if (EMU10K1_DSP_TRACE)
            pclog("EMU10K1: %03X OP(%X, %03X:%08" PRIX32 ", %03X:%08" PRIX64 ", %03X:%08" PRIX32 ", %03X:%08" PRIX32 ") fl=%02" PRIX32 "\n",
                  pc, op, insn->r, rval, (int) RAW_A(), aval, (int) RAW_X(), xval, (int) RAW_Y(), yval, st.flags & 0x1f);
#endif

        /* Record what the debug register reports. */
        if (UNLIKELY(st.flags & 0x10))
            sat_pc = pc;
        if (UNLIKELY(pc == step_pc))
            step_flags = st.flags;

        /* Write result operand, saving the value written for reading back. */
        regs[insn->dst] = (regs[insn->dst] & insn->dkeep) | ((uint32_t) (rval >> insn->dshift) & insn->dmask);
        p2_reg          = p1_reg;
        p2_val          = p1_val;
        p1_reg          = insn->r;
        p1_val          = rval;
        if (UNLIKELY(insn->special & EMU10K1_DSP_SPECIAL_INT) && (rval & 0x80000000))
            dev->dsp.interrupt = 1;

        /* Increment program counter, or start skipping if a SKIP says so. */
        if (UNLIKELY(st.skip)) {
            int first = pc + 1;
            pc        = emu10k1_dsp_skip_start(dev, first, &st.skip);
            if (pc > first) {
                p2_reg = (pc > (first + 1)) ? EMU10K1_DSP_WO_NONE : p1_reg;
                p2_val = p1_val;
                p1_reg = EMU10K1_DSP_WO_NONE;
            }
        } else {
            pc++;
        }
    }

    /* Make any accesses left, which a SKIP past the end can leave. */
    while (tram_access < EMU10K1_TRAM_ACCESSES)
        emu10k1_dsp_tram_access(dev, tram_access++);
    if (dev->dsp.etram_access)
        mem_mapping_unlock();

    dev->dsp.acc       = st.acc;
    dev->dsp.frac      = st.frac;
    dev->dsp.skip      = st.skip;
    dev->dsp.skip_len  = st.skip_len;
    dev->dsp.pipe_r[0] = p1_reg;
    dev->dsp.pipe_v[0] = p1_val;
    dev->dsp.pipe_r[1] = p2_reg;
    dev->dsp.pipe_v[1] = p2_val;

    /* Update the debug register status fields. */
    uint32_t debug = regs[0x52];
    if (step_flags >= 0)
        debug = (debug & ~0x00003e00) | ((step_flags & 0x1f) << 9);
    if (sat_pc >= 0)
        debug = (debug & ~0x01ff0000) | 0x02000000 | (sat_pc << 16);
    regs[0x52] = debug;
}

void
emu10k1_dsp_thread(void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    uint64_t   spin_start;
    int        spins;

    atomic_store_explicit(&dev->dsp.done, 1, memory_order_release);

    while (!dev->dsp.stop) {
        /* Wait for main thread, spinning for a while before sleeping. */
        spin_start = plat_get_ns();
        spins      = 0;
        while (!atomic_load_explicit(&dev->dsp.go, memory_order_acquire)) {
            thread_pause();
            if (!(++spins & 63) && ((plat_get_ns() - spin_start) >= EMU10K1_DSP_SPIN_NS)) {
                atomic_store(&dev->dsp.sleeping, 1);
                while (!atomic_load(&dev->dsp.go)) {
                    thread_wait_event(dev->dsp.wake_dsp_thread, -1);
                    thread_reset_event(dev->dsp.wake_dsp_thread);
                }
                atomic_store(&dev->dsp.sleeping, 0);
                break;
            }
        }
        atomic_store_explicit(&dev->dsp.go, 0, memory_order_relaxed);

#ifdef EMU10K1_DSP_TRACE
        if (EMU10K1_DSP_TRACE)
            pclog("EMU10K1: DSP in %08" PRIX32 " %08" PRIX32 "\n", dev->dsp.regs[0], dev->dsp.regs[1]);
#endif

        /* Execute DSP instruction stream. */
        emu10k1_dsp_run(dev);

        /* Wake main thread. */
        atomic_store_explicit(&dev->dsp.done, 1, memory_order_release);
    }
}

static void
emu10k1_update_irqs(emu10k1_t *dev)
{
    /* Load interrupt enable flags and current status. */
    uint32_t ipr  = AS_U32(dev->io_regs[0x08]);
    uint32_t inte = AS_U32(dev->io_regs[0x0c]);

    /* Set channel loop interrupts. */
    if (dev->emu8k.lip) {
        /* Does any channel still have pending interrupts? */
        uint64_t any_ip = AS_U64(dev->indirect_regs[0x5a]) | AS_U64(dev->indirect_regs[0x68]);
        if (any_ip) {
            /* IPR_CHANNELNUMBER is the highest channel with one. */
            int channel = (any_ip >> 32) ? (32 + emu10k1_msb(any_ip >> 32)) : emu10k1_msb(any_ip);
            ipr         = (ipr & ~0x0000007f) | 0x40 | channel; /* IPR_CHANNELLOOP | IPR_CHANNELNUMBER */
        } else {
            /* Clear interrupt if no channels are left. */
            dev->emu8k.lip = 0;
            ipr &= ~0x0000007f; /* clear IPR_CHANNELLOOP | IPR_CHANNELNUMBER */
        }
    }

    /* Set MPU-401 receive buffer non-empty interrupt as long as the MPU-401 has its interrupt raised. */
    ipr &= ~0x08000080; /* automatically cleared once conditions clear */
    if (dev->mpu0_rx_irq)
        ipr |= (inte & 0x00000001) ? 0x00000080 : 0; /* INTE_MIDIRXENABLE -> IPR_MIDIRECVBUFEMPTY (a misnomer) */
    if (dev->mpu1_rx_irq)
        ipr |= (inte & 0x00010000) ? 0x08000000 : 0; /* INTE_A_MIDIRXENABLE2 -> IPR_A_MIDIRECVBUFEMPTY2 (a misnomer) */

    /* Set forced interrupt flag. */
    ipr |= (inte & 0x00100000) ? 0x00400000 : 0; /* INTE_FORCEINT -> IPR_FORCEINT */

    /* Save new interrupt pending status. */
    AS_U32(dev->io_regs[0x08]) = ipr;

    /* Raise or lower IRQ according to interrupt flags. */
    if (ipr) {
        pci_set_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
        emu10k1_log("EMU10K1: Raising IRQ\n");
    } else {
        pci_clear_irq(dev->pci_slot, PCI_INTA, &dev->irq_state);
        emu10k1_log("EMU10K1: Lowering IRQ\n");
    }
}

/* The MPU-401 raises its interrupt before queueing the byte, so its
   level is taken from here rather than from the queue. */
static void
emu10k1_mpu0_irq_update(void *priv, int set)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    dev->mpu0_rx_irq = !!set;
    emu10k1_update_irqs(dev);
}

static void
emu10k1_mpu1_irq_update(void *priv, int set)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    dev->mpu1_rx_irq = !!set;
    emu10k1_update_irqs(dev);
}

static int
emu10k1_mpu0_irq_pending(void *priv)
{
    const emu10k1_t *dev = (emu10k1_t *) priv;

    return dev->io_regs[0x08] & 0x80;
}

static int
emu10k1_mpu1_irq_pending(void *priv)
{
    const emu10k1_t *dev = (emu10k1_t *) priv;

    return dev->io_regs[0x0b] & 0x08;
}

static void
emu10k1_io_trap(uint16_t size, uint16_t addr, uint8_t write, uint8_t val, void *priv)
{
    emu10k1_io_trap_t *trap = (emu10k1_io_trap_t *) priv;

#ifdef ENABLE_EMU10K1_LOG
    if (write)
        emu10k1_log("EMU10K1: io_trap(%04X, %02X)\n", addr, val);
    else
        emu10k1_log("EMU10K1: io_trap(%04X)\n", addr);
#endif

    /* Set trap event data in HCFG. */
    trap->dev->io_regs[0x16] = (trap->dev->io_regs[0x16] & ~0xc0) | (write ? 0x80 : 0x00) | ((size > 1) ? 0x40 : 0x00) | 0x20;
    trap->dev->io_regs[0x17] = trap->flag | (addr & 0x1f); /* irrelevant address bits (such as OPL[4:3]) are still passed through */

    nmi_raise();
}

static void
emu10k1_remap_traps(emu10k1_t *dev)
{
    io_trap_remap(dev->io_traps[TRAP_DMA1].trap, dev->io_regs[0x0f] & 0x08, 0x00, 16);
    io_trap_remap(dev->io_traps[TRAP_DMA2].trap, dev->io_regs[0x0f] & 0x04, 0xc0, 32);
    io_trap_remap(dev->io_traps[TRAP_PIC1].trap, dev->io_regs[0x0f] & 0x02, 0x20, 2);
    io_trap_remap(dev->io_traps[TRAP_PIC2].trap, dev->io_regs[0x0f] & 0x01, 0xa0, 2);
    io_trap_remap(dev->io_traps[TRAP_SB].trap, dev->io_regs[0x0e] & 0x80, 0x220 + ((dev->io_regs[0x0f] & 0xc0) >> 1), 16);
    io_trap_remap(dev->io_traps[TRAP_OPL].trap, dev->io_regs[0x0e] & 0x40, 0x388, 4);
    io_trap_remap(dev->io_traps[TRAP_MPU].trap, dev->io_regs[0x0e] & 0x20, 0x300 | (dev->io_regs[0x0f] & 0x30), 2);
}

static inline uint32_t
emu10k1_mmutranslate(emu10k1_t *dev, emu8k_voice_t *voice, uint32_t page)
{
    /* Check TLB entries. */
    uint32_t pte;
    for (int i = 0; i < (sizeof(voice->map) / sizeof(voice->map[0])); i++) {
        pte = voice->map[i];
        if ((pte & dev->pagemask) == page)
            goto found_page;
    }

    /* Perform page walk. The page table is indexed directly by page number, and the
       TLB entry is tagged with it: the low bits of the table entry are not checked,
       which matters for drivers that leave them clear (Creative's later WDM drivers). */
    pte = mem_readl_phys(dev->indirect_regs[0x40] + ((page & dev->pagemask) << 2));
    pte = (pte & ~dev->pagemask) | (page & dev->pagemask);
    voice->map[voice->tlb_pos] = pte;
    voice->tlb_pos             = (voice->tlb_pos + 1) & ((sizeof(voice->map) / sizeof(voice->map[0])) - 1);

found_page:
    /* EMU10K1 is notorious for its "31-bit" DMA, where pte[31:13] = addr[30:12].
       Later chips take the address as is with HCFG_EXPANDEDMEM set; on the
       EMU10K1, that bit can be set but has no effect. */
    return (pte >> !((dev->type != EMU10K1) && (dev->io_regs[0x16] & 0x04))) & 0xfffff000;
}

static uint32_t
emu10k1_mem_readl(emu8k_t *emu8k, emu8k_voice_t *voice, uint32_t addr)
{
    emu10k1_t *dev = (emu10k1_t *) emu8k;

    return mem_readl_phys(emu10k1_mmutranslate(dev, voice, addr >> 12) | (addr & 0x00000fff));
}

static uint8_t
emu10k1_readb(uint16_t addr, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    addr &= 0x1f;
    uint8_t ret = 0;
    int     reg;
#ifdef ENABLE_EMU10K1_LOG
    reg = -1;
#endif

    switch (addr) {
        case 0x04 ... 0x07: /* DATA */
            reg = AS_U16(dev->io_regs[0x02]);
            switch (reg) {
                case 0x70 ... 0x73: /* A_MUDATA1 ... A_MUCMD2 */
                    if ((dev->type != EMU10K1) && !(addr & 3))
                        ret = mpu401_read(reg, &dev->mpu[(reg & 2) >> 1]);
                    break;

                default:
                    goto readb_fallback;
            }
            break;

        case 0x08: /* IPR */
            /* If no interrupt flags are read, update interrupts beforehand. This
               helps synchronize our threaded MPU-401 input on the ALSA driver. */
            if (!AS_U32(dev->io_regs[0x08]))
                emu10k1_update_irqs(dev);
            goto io_reg;

        case 0x18: /* MUDATA */
        case 0x19: /* MUSTAT */
            if (dev->type == EMU10K1)
                ret = mpu401_read(addr, &dev->mpu[0]);
            else
                goto io_reg;
            break;

        case 0x1e: /* AC97ADDRESS */
            if (dev->codec)
                ret = 0x80; /* AC97ADDRESS_READY */
            goto io_reg;

        case 0x10: /* 16/32-bit registers */
        case 0x1c ... 0x1d:
readb_fallback:
            emu10k1_log_push();
            ret = emu10k1_readw(addr & ~0x01, priv) >> ((addr & 1) << 3);
            emu10k1_log_pop();
            break;

        default:
io_reg:
            ret |= dev->io_regs[addr];
            break;
    }

#ifdef ENABLE_EMU10K1_LOG
    if (emu10k1_do_log == 1) {
        if (reg > -1)
            emu10k1_log("EMU10K1: read_i(%d, %03X) = %02X\n", dev->emu8k.cur_voice, reg, ret);
        else
            emu10k1_log("EMU10K1: read(%02X) = %02X\n", addr, ret);
    }
#endif
    return ret;
}

static uint16_t
emu10k1_readw(uint16_t addr, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    addr &= 0x1f;
    uint16_t ret;
    int      reg;
#ifdef ENABLE_EMU10K1_LOG
    reg = -1;
#endif

    switch (addr) {
        case 0x04: /* DATA */
        case 0x06:
            reg = AS_U16(dev->io_regs[0x02]);
            switch (reg) {
                case 0x00 ... 0x07: /* CPF ... DSL */
                    ret = emu8k_inw(0x600 | (addr & 2), &dev->emu8k);
                    break;

                case 0x08: /* CCCA */
                    ret = emu8k_inw(0xa00 | (addr & 2), &dev->emu8k);
                    break;

                case 0x10 ... 0x17: /* ENVVOL ... LFO2VAL */
                    dev->emu8k.cur_reg = 4 | ((reg & 7) >> 1);
                    ret                = (addr & 2) ? 0 : emu8k_inw(0xa00 | ((reg & 1) << 1), &dev->emu8k);
                    break;

                case 0x18 ... 0x1e: /* IP ... TEMPENV */
                    ret = (addr & 2) ? 0 : emu8k_inw(0xe00, &dev->emu8k);
                    break;

                case 0x1f: /* undocumented, plain storage on the low 16 bits */
                    ret = (addr & 2) ? 0 : dev->emu8k.voice[dev->emu8k.cur_voice].reg_1f;
                    break;

                case 0x70 ... 0x73: /* 8-bit registers */
                    goto readw_fallback8;

                default: /* 32-bit registers */
                    goto readw_fallback32;
            }
            break;

        case 0x1c: /* AC97DATA */
            /* Codec functions discard the MSB and LSB of AC97ADDRESS. */
            ret = dev->codec ? ac97_codec_readw(dev->codec, dev->io_regs[0x1e]) : 0xffff;
            break;

        case 0x10: /* 32-bit registers */
        case 0x12:
readw_fallback32:
            emu10k1_log_push();
            ret = emu10k1_readl(addr & ~0x03, priv) >> ((addr & 2) << 3);
            emu10k1_log_pop();
            break;

        default: /* 8-bit registers or unaligned operation */
readw_fallback8:
            emu10k1_log_push();
            ret = emu10k1_readb(addr, priv);
            ret |= emu10k1_readb(addr + 1, priv) << 8;
            emu10k1_log_pop();
            break;
    }

#ifdef ENABLE_EMU10K1_LOG
    if (emu10k1_do_log == 1) {
        if (reg > -1)
            emu10k1_log("EMU10K1: read_i(%d, %03X) = %04X\n", dev->emu8k.cur_voice, reg, ret);
        else
            emu10k1_log("EMU10K1: read(%02X) = %04X\n", addr, ret);
    }
#endif
    return ret;
}

static uint32_t
emu10k1_readl(uint16_t addr, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    addr &= 0x1f;
    uint32_t ret;
    int      reg;
#ifdef ENABLE_EMU10K1_LOG
    reg = -1;
#endif

    switch (addr) {
        case 0x04: /* DATA */
            reg = AS_U16(dev->io_regs[0x02]);
            switch (reg) {
                case 0x09: /* CCR */
                    ret = dev->emu8k.voice[dev->emu8k.cur_voice].ccr;
                    break;

                case 0x0a ... 0x0b:                                        /* CLP ... FXRT */
                    ret = dev->emu8k.voice[dev->emu8k.cur_voice].clp_fxrt; /* two registers share one 32-bit word */
                    break;

                case 0x0c ... 0x0d: /* MAPA ... MAPB */
                    ret = dev->emu8k.voice[dev->emu8k.cur_voice].map[reg & 0x01];
                    break;

                case 0x20 ... 0x2f: /* CD */
                    ret = AS_U32(dev->emu8k.voice[dev->emu8k.cur_voice].cd[(reg & 0x0f) << 2]);
                    break;

                case 0x7d: /* A_SENDAMOUNTS */
                    if (dev->type == EMU10K1)
                        goto indirect_reg;
                    ret = dev->emu8k.voice[dev->emu8k.cur_voice].sendamounts;
                    break;

                case 0x00 ... 0x08: /* 8/16-bit registers */
                case 0x10 ... 0x1f:
                case 0x70 ... 0x73:
                    goto readl_fallback;

                default:
indirect_reg:
                    ret = dev->indirect_regs[reg];
                    break;
            }
            break;

        case 0x10: /* WC */
            /* [5:0] is the channel being processed. The chip goes through all
               64 channels once per sample period, while we service them all in
               one go on each poll, so derive the channel from how far into the
               current sample period we are. */
            ret = (dev->emu8k.wc << 6) & 0x03ffffc0;
            if (dev->timer_latch) {
                uint64_t remaining = (uint64_t) timer_get_remaining_u64(&dev->poll_timer);
                if (remaining < dev->timer_latch)
                    ret |= 63 - (uint32_t) ((remaining * 64) / dev->timer_latch);
            }
            break;

        case 0x18: /* MUDATA and MUSTAT, not TIMER */
            ret = emu10k1_readw(addr, priv);
            break;

        default: /* 8/16-bit registers or unaligned operation */
readl_fallback:
            emu10k1_log_push();
            ret = emu10k1_readw(addr, priv);
            ret |= emu10k1_readw(addr + 2, priv) << 16;
            emu10k1_log_pop();
            break;
    }

#ifdef ENABLE_EMU10K1_LOG
    if (emu10k1_do_log == 1) {
        if (reg > -1)
            emu10k1_log("EMU10K1: read_i(%d, %03X) = %08X\n", dev->emu8k.cur_voice, reg, ret);
        else
            emu10k1_log("EMU10K1: read(%02X) = %08X\n", addr, ret);
    }
#endif
    return ret;
}

static uint8_t
emu10k1_gameport_off_read(UNUSED(uint16_t addr), UNUSED(void *priv))
{
    return 0xf0;
}

/* Map the game port function's I/O BAR. With HCFG_JOYENABLE clear, the port
   still decodes but reads F0h at every offset and ignores writes. */
static void
emu10k1_remap_gameport(emu10k1_t *dev)
{
    uint16_t base    = (dev->pci_game_regs[0x04] & 0x01) ? ((dev->pci_game_regs[0x10] & 0xf8) | (dev->pci_game_regs[0x11] << 8)) : 0;
    int      enabled = dev->io_regs[0x15] & 0x02; /* HCFG_JOYENABLE */

    if (dev->gameport_off_base)
        io_removehandler(dev->gameport_off_base, 8, emu10k1_gameport_off_read, NULL, NULL, NULL, NULL, NULL, dev);
    dev->gameport_off_base = enabled ? 0 : base;
    if (dev->gameport_off_base)
        io_sethandler(dev->gameport_off_base, 8, emu10k1_gameport_off_read, NULL, NULL, NULL, NULL, NULL, dev);

    gameport_set_decode(dev->gameport, enabled, enabled);
    gameport_remap(dev->gameport, base);
}

/* Write one half of a channel register the EMU8000 handles in 16-bit halves. */
static void
emu10k1_write_voice16(emu10k1_t *dev, int reg, int high, uint16_t val)
{
    switch (reg) {
        case 0x00 ... 0x07: /* CPF ... DSL */
            emu8k_outw(0x600 | (high << 1), val, &dev->emu8k);
            break;

        case 0x08: /* CCCA */
            emu8k_outw(0xa00 | (high << 1), val, &dev->emu8k);
            break;

        case 0x10 ... 0x17: /* ENVVOL ... LFO2VAL */
            dev->emu8k.cur_reg = 4 | ((reg & 7) >> 1);
            if (!high)
                emu8k_outw(0xa00 | ((reg & 1) << 1), val, &dev->emu8k);
            break;

        case 0x18 ... 0x1e: /* IP ... TEMPENV */
            if (!high)
                emu8k_outw(0xe00, val, &dev->emu8k);
            break;

        case 0x1f: /* undocumented, plain storage on the low 16 bits */
            if (!high)
                dev->emu8k.voice[dev->emu8k.cur_voice].reg_1f = val;
            break;

        default:
            break;
    }
}

/* One byte lane of a write to the I/O registers, as part of a whole register write. */
static void
emu10k1_writeb_io(uint16_t addr, uint8_t val, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    addr &= 0x1f;
#ifdef ENABLE_EMU10K1_LOG
    if ((emu10k1_do_log == 1) && (addr >= 0x08))
        emu10k1_log("EMU10K1: write(%02X, %02X)\n", addr, val);
#endif
    int reg;

    switch (addr) {
        case 0x00: /* PTR_CHANNELNUM */
            val &= dev->emu8k.nvoices - 1;
            dev->emu8k.cur_voice = val;
            break;

        case 0x02: /* PTR_ADDRESS[7:0] */
            dev->emu8k.cur_reg = val & 7;
            break;

        case 0x03: /* PTR_ADDRESS[10:8] */
            val &= (dev->type == EMU10K1) ? 0x07 : 0x0f;
            break;

        case 0x04 ... 0x07: /* DATA */
            reg = AS_U16(dev->io_regs[0x02]);
            emu10k1_log("EMU10K1: write_i(%d, %03X, %02X)\n", dev->emu8k.cur_voice, reg, val);
            switch (reg) {
                case 0x70 ... 0x73: /* A_MUDATA1 ... A_MUCMD2 */
                    if ((dev->type != EMU10K1) && !(addr & 3)) {
                        mpu401_write(reg, val, &dev->mpu[(reg & 2) >> 1]);

                        /* We have no transmit buffer, so raise the transmit buffer empty interrupt after every data write. */
                        if (!(reg & 1) && (dev->io_regs[!(reg & 2) ? 0x0c : 0x0e] & 0x02)) { /* INTE_MIDITXENABLE : IPR_MIDITRANSBUFEMPTY */
                            if (!(reg & 2))
                                dev->io_regs[0x09] |= 0x01; /* IPR_MIDITRANSBUFEMPTY */
                            else
                                dev->io_regs[0x0b] |= 0x10; /* IPR_A_MIDITRANSBUFEMPTY2 */
                            emu10k1_update_irqs(dev);
                        }
                    }
                    break;

                default:
                    /* The card ignores byte enables on DATA: a partial write
                       writes the whole register, with the bytes not written
                       taken from whatever is on the bus, which varies by host
                       and from one write to the next. Make them zero. */
                    emu10k1_log_push();
                    emu10k1_writel(0x04, (uint32_t) val << ((addr & 3) << 3), priv);
                    emu10k1_log_pop();
                    break;
            }
            return;

        case 0x08: /* IPR[7:0] */
            dev->io_regs[addr] &= ~(val & 0xc0);
            /* Clear pending interrupt flags for a channel when it's written back. */
            if (val & 0x40) {
                val &= 0x3f;
                AS_U64(dev->indirect_regs[0x5a]) &= ~(1ULL << val);
                AS_U64(dev->indirect_regs[0x68]) &= ~(1ULL << val);
            }
            emu10k1_update_irqs(dev);
            return;

        case 0x09 ... 0x0b: /* IPR[31:8] */
            dev->io_regs[addr] &= ~val;
            emu10k1_update_irqs(dev);
            return;

        case 0x0c: /* INTE[7:0] */
            dev->io_regs[addr] = val;
            emu10k1_update_irqs(dev);
            return;

        case 0x0d: /* INTE[15:8] */
            /* All of INTE is writable on the EMU10K1. */
            dev->io_regs[addr] = (dev->type == EMU10K1) ? val : (val & 0x3f);
            emu10k1_update_irqs(dev);
            return;

        case 0x0e: /* INTE[23:16] */
            dev->io_regs[addr] = (dev->type == EMU10K1) ? val : (val & 0xfb);
            emu10k1_update_irqs(dev);
            emu10k1_remap_traps(dev);
            return;

        case 0x0f: /* INTE[31:24] */
            dev->io_regs[addr] = val;
            emu10k1_remap_traps(dev);
            return;

        case 0x15: /* HCFG[15:8] */
            val = (val & 0x9f) | (dev->io_regs[addr] & ~0x9f); /* GPINPUT0/1 are inputs */
            if ((val ^ dev->io_regs[addr]) & 0x02) {         /* HCFG_JOYENABLE */
                dev->io_regs[addr] = val;
                emu10k1_remap_gameport(dev);
                return;
            }
            break;

        case 0x16:            /* HCFG[23:16] */
            if (val & 0x20) { /* clear LEGACYINT */
                dev->io_regs[addr] &= ~0x20;
                nmi = 0;
            }
            /* The EMU10K1 has a 3-bit codec format and a bit 18 that does nothing,
               and no BAUDRATE or PUSHBUTTONENABLE. */
            reg = (dev->type == EMU10K1) ? 0x07 : 0x1d;
            val = (val & reg) | (dev->io_regs[addr] & ~reg);
            break;

        case 0x17: /* HCFG[31:24] */
            if (dev->type == EMU10K1) /* legacy capture information, read-only */
                return;
            val &= 0xfd;
            break;

        case 0x18: /* MUDATA / A_GPOUTPUT */
        case 0x19: /* MUCMD / A_GPINPUT */
            if (dev->type == EMU10K1) {
                mpu401_write(addr, val, &dev->mpu[0]);

                /* We have no transmit buffer, so raise the transmit buffer empty interrupt after every data write. */
                if (!(addr & 1) && (dev->io_regs[0x0c] & 0x02)) { /* IPR_MIDITRANSBUFEMPTY gated by INTE_MIDITXENABLE */
                    dev->io_regs[0x09] |= 0x01;
                    emu10k1_update_irqs(dev);
                }
                return;
            } else if (addr & 1) {
                return;
            }
            break;

        case 0x1b: /* TIMER[9:8] */
            val &= 0x03;
            fallthrough;

        case 0x1a: /* TIMER[7:0] */
            dev->io_regs[addr]  = val;
            dev->timer_interval = AS_U16(dev->io_regs[0x1a]);
            if (dev->timer_interval == 0) /* wrap-around */
                dev->timer_interval = 1024;
            dev->timer_count = 0;
            return;

        case 0x1e: /* AC97ADDRESS */
            val &= 0x7f;
            break;


        case 0x14: /* HCFG[7:0] */
            dev->emu8k.emu10k1_cache_locked = !!(val & 0x08); /* HCFG_LOCKSOUNDCACHE */
            if (dev->io_regs[addr] & ~val & 0x08) { /* cleared: fetch what voices passed meanwhile */
                for (int i = 0; i < dev->emu8k.nvoices; i++)
                    emu10k1_cache_service(&dev->emu8k, i);
            }
            break;

        default:
            return;
    }

    dev->io_regs[addr] = val;
}

/* Reads honor byte enables, but writes mostly don't: a partial write writes the whole
   register, with the bytes not written taken from whatever is on the bus, which varies
   by host and from one write to the next. Those bytes are made zero here. As measured
   on an SB0220:
   - PTR: the channel is written with byte 0, the address only with bytes 2 and 3 together.
   - DATA, INTE and HCFG (32-bit), TIMER and AC97DATA (16-bit): the whole register.
   - IPR: not measured, but with write 1 to clear, zero bytes change nothing either way.
   - TIMER only responds at 0x1A: a doubleword access at 0x18 neither reads nor writes it.
   - A doubleword write at 0x1C writes AC97DATA to the address before the write. */
static void
emu10k1_writeb(uint16_t addr, uint8_t val, void *priv)
{
    addr &= 0x1f;
    switch (addr) {
        case 0x02 ... 0x03: /* PTR_ADDRESS */
            return;

        case 0x0c ... 0x0f: /* INTE */
        case 0x14 ... 0x17: /* HCFG */
            emu10k1_writel(addr & ~0x03, (uint32_t) val << ((addr & 3) << 3), priv);
            return;

        case 0x1a ... 0x1b: /* TIMER */
        case 0x1c ... 0x1d: /* AC97DATA */
            emu10k1_writew(addr & ~0x01, (uint16_t) (val << ((addr & 1) << 3)), priv);
            return;

        default:
            emu10k1_writeb_io(addr, val, priv);
            return;
    }
}

static void
emu10k1_writew(uint16_t addr, uint16_t val, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    addr &= 0x1f;
#ifdef ENABLE_EMU10K1_LOG
    if ((emu10k1_do_log == 1) && (addr != 0x00) && (addr != 0x02) && (addr != 0x04) && (addr != 0x06))
        emu10k1_log("EMU10K1: write(%02X, %04X)\n", addr, val);
#endif
    int reg;

    switch (addr) {
        case 0x04: /* DATA */
        case 0x06:
            reg = AS_U16(dev->io_regs[0x02]);
            switch (reg) {
                case 0x70 ... 0x73: /* 8-bit registers */
                    goto writew_fallback;

                default: /* the whole register is written, see emu10k1_writeb */
                    emu10k1_log_push();
                    emu10k1_writel(0x04, (uint32_t) val << ((addr & 2) << 3), priv);
                    emu10k1_log_pop();
                    break;
            }
            return;

        case 0x1c: /* AC97DATA */
            /* Codec functions discard the MSB and LSB of AC97ADDRESS. */
            if (dev->codec) {
                ac97_codec_writew(dev->codec, dev->io_regs[0x1e], val);

                /* Update volumes. */
                ac97_codec_getattn(dev->codec, 0x02, &dev->master_vol_l, &dev->master_vol_r);
                ac97_codec_getattn(dev->codec, 0x18, &dev->pcm_vol_l, &dev->pcm_vol_r);
                ac97_codec_getattn(dev->codec, 0x12, &dev->cd_vol_l, &dev->cd_vol_r);
                emu10k1_update_slots(dev);
            }
            break;

        case 0x0c: /* INTE */
        case 0x0e:
        case 0x14: /* HCFG */
        case 0x16:
            emu10k1_log_push();
            emu10k1_writel(addr & ~0x03, (uint32_t) val << ((addr & 2) << 3), priv);
            emu10k1_log_pop();
            break;

        default: /* 8/16-bit registers or unaligned operation */
writew_fallback:
            emu10k1_log_push();
            if (addr & 1) { /* unaligned: two separate bytes */
                emu10k1_writeb(addr, val, priv);
                emu10k1_writeb(addr + 1, val >> 8, priv);
            } else {
                emu10k1_writeb_io(addr, val, priv);
                emu10k1_writeb_io(addr + 1, val >> 8, priv);
            }
            emu10k1_log_pop();
            break;
    }
}

static void
emu10k1_writel(uint16_t addr, uint32_t val, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    addr &= 0x1f;
#ifdef ENABLE_EMU10K1_LOG
    if ((emu10k1_do_log == 1) && (addr != 0x00) && (addr != 0x04))
        emu10k1_log("EMU10K1: write(%02X, %08X)\n", addr, val);
#endif
    int reg;
    int i;

    switch (addr) {
        case 0x04:
            reg = AS_U16(dev->io_regs[0x02]);
            emu10k1_log("EMU10K1: write_i(%d, %03X, %08X)\n", dev->emu8k.cur_voice, reg, val);
            switch (reg) {
                case 0x09: /* CCR */
                    dev->emu8k.voice[dev->emu8k.cur_voice].ccr = (val & 0xfe3f0000) | (dev->emu8k.voice[dev->emu8k.cur_voice].ccr & ~0xfe3f0000);
                    emu10k1_cache_service(&dev->emu8k, dev->emu8k.cur_voice); /* fetches the CCIS frames right away */
                    return;

                case 0x0a: /* CLP */
                    dev->emu8k.voice[dev->emu8k.cur_voice].clp_lw_address = val; /* lower bits, upper bits are FXRT */
                    return;

                case 0x0b:      /* FXRT */
                    val >>= 16; /* upper bits are used, lower bits are shared with CLP */
                    dev->emu8k.voice[dev->emu8k.cur_voice].fxrt = val;
                    for (i = 0; i < 4; i++)
                        dev->emu8k.voice[dev->emu8k.cur_voice].fx_send_bus[i] = (val >> (i << 2)) & 0xf;
                    return;

                case 0x0c ... 0x0d: /* MAPA ... MAPB */
                    dev->emu8k.voice[dev->emu8k.cur_voice].map[reg & 0x01] = val;
                    return;

                case 0x00 ... 0x08: /* registers the EMU8000 handles in 16-bit halves */
                case 0x10 ... 0x1f:
                    emu10k1_write_voice16(dev, reg, 0, val);
                    emu10k1_write_voice16(dev, reg, 1, val >> 16);
                    return;

                case 0x20 ... 0x2f: /* CD */
                    AS_U32(dev->emu8k.voice[dev->emu8k.cur_voice].cd[(reg & 0x0f) << 2]) = val;
                    return;

                case 0x40 ... 0x41: /* PTB ... TCB */
                case 0x45 ... 0x47: /* MICBA ... FXBA */
                    val &= 0xfffff000;
                    break;

                case 0x42: /* ADCCR */
                    val &= (dev->type == EMU10K1) ? 0x0000001f : 0x0000003f;
                    break;

                case 0x44: /* TCBS */
                    /* External TRAM size in 16-bit words: 8K << TCBS, as measured. */
                    val &= 0x00000007;
                    dev->dsp.etram_mask = (8192 << val) - 1;
                    break;

                case 0x48: /* A_HWM */
                    if (dev->type == EMU10K1)
                        return;
                    break;

                case 0x49 ... 0x4b: /* MICBS ... FXBS */
                    val &= 0x0000001f;
                    if (!dev->indirect_regs[reg] && val) {
                        dev->indirect_regs[reg + 0x1a] = 0; /* buffer position is reset when transitioning from 0 to non-0 */
                        if (reg == 0x49) {
                            dev->micbuf_half_looped = 0;
                            memset(&dev->mic_src, 0, sizeof(dev->mic_src));
                        } else if (reg == 0x4a) {
                            dev->adcbuf_half_looped = 0;
                            memset(&dev->adc_src, 0, sizeof(dev->adc_src));
                        } else
                            dev->fxbuf_half_looped = 0;
                    }
                    break;

                case 0x52: /* DBG / A_SPSC */
                    if (dev->type != EMU10K1)
                        return;

                    /* Only ZC, SINGLE_STEP and the step address are writable; ZC is kept but
                       does not reset DBAC. The saturation and condition code fields are status,
                       with the saturation flag cleared by writing 1 to it. */
                    val = (val & 0x800081ff) | (dev->indirect_regs[0x52] & 0x03ff3e00 & ~(val & 0x02000000));
                    break;

                case 0x53: /* REG53 / A_DBG */
                    if (dev->type == EMU10K1)
                        return;

                    /* Reset DBAC if requested. */
                    if (val & 0x40000000)
                        dev->dsp.regs[0x5b] = 0;
                    val &= 0x2ffe03ff;
                    break;

                case 0x54 ... 0x56: /* SPCS0 ... SPCS2 */
                    break;

                case 0x58 ... 0x59: /* CLIEL ... CLIEH */
                case 0x66 ... 0x67: /* HLIEL ... HLIEH */
                    /* The EMU10K1 has no half loop interrupt: HLIE and HLIP read 0 and ignore writes. */
                    if ((reg >= 0x66) && (dev->type == EMU10K1))
                        return;

                    /* Clear any pending interrupts that are being disabled. */
                    dev->indirect_regs[reg + 2] &= val;
                    emu10k1_update_irqs(dev);
                    break;

                case 0x5a ... 0x5b: /* CLIPL ... CLIPH */
                case 0x68 ... 0x69: /* HLIPL ... HLIPH */
                    if ((reg >= 0x68) && (dev->type == EMU10K1))
                        return;
                    dev->indirect_regs[reg] &= ~val;
                    emu10k1_update_irqs(dev);
                    return;

                case 0x5e: /* SPBYPASS */
                    val &= (dev->type == EMU10K1) ? 0x00000003 : 0x00000f0f;
                    break;

                case 0x5f: /* AC97SLOT / A_PCB */
                    if (dev->type != EMU10K1)
                        return;
                    dev->indirect_regs[reg] = val & 0x0000003f;
                    emu10k1_update_slots(dev);
                    return;

                case 0x6a ... 0x6f: /* A_SPRI ... A_TDOF */
                case 0x74 ... 0x75: /* A_FXWC1 ... A_FXWC2 */
                case 0x77 ... 0x7b: /* A_SRT3 ... A_TTDD */
                    if (dev->type == EMU10K1)
                        return;
                    break;

                case 0x76: /* A_SPDIF_SAMPLERATE */
                    if (dev->type == EMU10K1)
                        return;
                    val &= 0xf003eee1;
                    break;

                case 0x7c: /* A_FXRT2 */
                case 0x7e: /* A_FXRT1 */
                    if (dev->type == EMU10K1)
                        return;
                    val &= 0xbf3f3f3f; /* whatever "high bit is used for filtering" means */
                    for (i = 0; i < 4; i++)
                        dev->emu8k.voice[dev->emu8k.cur_voice].fx_send_bus[((reg & 2) << 1) | i] = (val >> (i << 3)) & 0x3f;
                    break;

                case 0x7d: /* A_SENDAMOUNTS */
                    if (dev->type == EMU10K1)
                        return;
                    dev->emu8k.voice[dev->emu8k.cur_voice].sendamounts = val;
                    break;

                case 0x100 ... 0x1ff: /* FXGPREG / A_TANKMEMCTLREG */
                    if (dev->type != EMU10K1)
                        val &= 0x0000001f;
                    break;

                case 0x2a0 ... 0x2ff: /* A_TANKMEMDATAREG */
                    if (dev->type == EMU10K1)
                        return;
                    fallthrough;

                case 0x200 ... 0x29f: /* TANKMEMDATAREG */
                    val &= 0x000fffff;
                    break;

                case 0x3a0 ... 0x3ff: /* A_TANKMEMADDRREG */
                    if (dev->type == EMU10K1)
                        return;
                    fallthrough;

                case 0x300 ... 0x39f: /* TANKMEMADDRREG */
                    val &= 0x00ffffff;
                    break;

                case 0x400 ... 0x5ff: /* MICROCODE / A_FXGPREG */
                    if (dev->type == EMU10K1)
                        val &= (reg & 1) ? 0x00ffffff : 0x000fffff;
                    break;

                case 0x600 ... 0x7ff: /* overlapped MICROCODE / A_MICROCODE */
                    if (dev->type == EMU10K1)
                        val &= (reg & 1) ? 0x00ffffff : 0x000fffff;
                    else
                        val &= 0x0fffffff;
                    break;

                case 0x800 ... 0x9ff: /* A_MICROCODE */
                    if (dev->type == EMU10K1)
                        return;
                    val &= 0x0fffffff;
                    break;

                case 0x70 ... 0x73: /* 8/16-bit registers */
                    goto writel_fallback;

                case 0x43:          /* FXWC */
                case 0x5c ... 0x5d: /* SOLEL ... SOLEH */
                    break;

                default:
                    return;
            }

            dev->indirect_regs[reg] = val;
            if ((reg >= 0x400) && (reg <= 0x7ff)) /* microcode */
                emu10k1_dsp_code_changed(dev, (reg - 0x400) >> 1);
            return;

        case 0x00: /* PTR */
        case 0x08: /* IPR */
        case 0x0c: /* INTE */
        case 0x14: /* HCFG */
            emu10k1_log_push();
            for (i = 0; i < 4; i++)
                emu10k1_writeb_io(addr + i, val >> (i << 3), priv);
            emu10k1_log_pop();
            break;

        case 0x18: /* MUDATA and MUCMD, not TIMER */
            emu10k1_log_push();
            emu10k1_writew(addr, val, priv);
            emu10k1_log_pop();
            break;

        default: /* 8/16-bit registers or unaligned operation */
writel_fallback:
            emu10k1_log_push();
            emu10k1_writew(addr, val, priv);
            emu10k1_writew(addr + 2, val >> 16, priv);
            emu10k1_log_pop();
            break;
    }
}

static void
emu10k1_remap(emu10k1_t *dev)
{
    if (dev->io_base)
        io_removehandler(dev->io_base, 32, emu10k1_readb, emu10k1_readw, emu10k1_readl, emu10k1_writeb, emu10k1_writew, emu10k1_writel, dev);

    dev->io_base = (dev->pci_regs[0x04] & 0x01) ? ((dev->pci_regs[0x10] & 0xe0) | (dev->pci_regs[0x11] << 8)) : 0;
    emu10k1_log("EMU10K1: remap(%04X)\n", dev->io_base);

    if (dev->io_base)
        io_sethandler(dev->io_base, 32, emu10k1_readb, emu10k1_readw, emu10k1_readl, emu10k1_writeb, emu10k1_writew, emu10k1_writel, dev);
}

static uint8_t
emu10k1_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    const emu10k1_t *dev = (emu10k1_t *) priv;
    uint8_t          ret;

    switch (func) {
        case 0:
            ret = dev->pci_regs[addr];
            break;

        case 1:
            ret = dev->pci_game_regs[addr];
            break;

        default:
            return 0xff;
    }

    emu10k1_log("EMU10K1: pci_read(%d, %02X) = %02X\n", func, addr, ret);
    return ret;
}

static void
emu10k1_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    emu10k1_log("EMU10K1: pci_write(%d, %02X, %02X)\n", func, addr, val);

    switch (func) {
        case 0:
            switch (addr) {
                case 0x04:
                    dev->pci_regs[addr] = val & 0x05;
                    emu10k1_remap(dev);
                    return;

                case 0x05:
                    val &= 0x05;
                    break;

                case 0x10:
                    dev->pci_regs[addr] = (val & 0xe0) | (dev->pci_regs[addr] & ~0xe0);
                    emu10k1_remap(dev);
                    return;

                case 0x11:
                    dev->pci_regs[addr] = val;
                    emu10k1_remap(dev);
                    return;

                case 0x0c:
                case 0x0d:
                case 0x3c:
                    break;

                default:
                    return;
            }

            dev->pci_regs[addr] = val;
            break;

        case 1:
            switch (addr) {
                case 0x04:
                    dev->pci_game_regs[addr] = val & 0x05;
remap_gameport:
                    emu10k1_remap_gameport(dev);
                    return;

                case 0x05:
                    val &= 0x01;
                    break;

                case 0x10:
                    dev->pci_game_regs[addr] = (val & 0xf8) | (dev->pci_game_regs[addr] & ~0xf8);
                    goto remap_gameport;

                case 0x11:
                    dev->pci_game_regs[addr] = val;
                    goto remap_gameport;

                case 0x0c:
                case 0x0d:
                    break;

                default:
                    return;
            }

            dev->pci_game_regs[addr] = val;
            break;
    }
}

static void
emu10k1_poll(void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    /* Schedule next run. */
    timer_advance_u64(&dev->poll_timer, dev->timer_latch);

    /* Run EMU8000 update routine. */
    uint32_t prev_wc = dev->emu8k.wc;
    emu8k_update(&dev->emu8k);

    /* Process interrupts, starting with those coming from the DSP executor. */
    uint32_t ipr  = dev->temp_ipr;
    uint32_t inte = AS_U32(dev->io_regs[0x0c]);

    /* Process channel loop interrupts. */
    ipr |= dev->emu8k.lip << 6; /* IPR_CHANNELLOOP = 0x00000040 */

    /* Check sample timer. */
    dev->timer_count += dev->emu8k.wc - prev_wc;
    if (dev->timer_count >= dev->timer_interval) {
        ipr |= (inte & 0x00000004) ? 0x00000200 : 0; /* INTE_INTERVALTIMERENB -> IPR_INTERVALTIMER */
        dev->timer_count -= dev->timer_interval;
    }

    /* Process DSP interrupt. */
    if (UNLIKELY(dev->dsp.interrupt)) {
        dev->dsp.interrupt = 0;
        ipr |= (inte & 0x00001000) ? 0x00800000 : 0; /* INTE_FXDSPENABLE -> IPR_FXDSP */
    }

    /* Update interrupts if any were raised. */
    if (ipr) {
        AS_U32(dev->io_regs[0x08]) |= ipr;
        emu10k1_update_irqs(dev);
    }
}

static void
emu10k1_filter_cd_audio(int channel, double *buffer, void *priv)
{
    const emu10k1_t *dev = (emu10k1_t *) priv;
    double           c;
    double           volume = channel ? dev->cd_vol_r : dev->cd_vol_l;

    c       = ((*buffer) * volume) / 65536.0;
    *buffer = c;
}

/* Line In into the output: the AC97 codec's Line In volume (10h, muted at
   reset), then the master, at CD audio's scale when the master is at 0 dB.
   It is the codec's analog mixer, so HCFG_AUDIOENABLE doesn't mute it. */
static void
emu10k1_line_gain(void *priv, double *l, double *r)
{
    const emu10k1_t *dev = (emu10k1_t *) priv;
    int              vol_l;
    int              vol_r;

    if (!dev->codec) {
        *l = *r = 0.0;
        return;
    }

    ac97_codec_getattn(dev->codec, 0x10, &vol_l, &vol_r);

    *l = (((double) vol_l / 65536.0) * dev->master_vol_l) / 32767.0;
    *r = (((double) vol_r / 65536.0) * dev->master_vol_r) / 32767.0;
}

static void
emu10k1_get_buffer(int32_t *buffer, uint16_t len, void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    /* Run EMU8000 update routine. */
    emu8k_update(&dev->emu8k);

    /* Apply HCFG_AUDIOENABLE mute. */
    if (dev->io_regs[0x14] & 0x01) {
        /* Fill buffer. */
        for (int c = 0; c < len * 2; c += 2) {
            buffer[c] += (((dev->emu8k.buffer[c] * dev->pcm_vol_l) >> 15) * dev->master_vol_l) >> 15;
            buffer[c + 1] += (((dev->emu8k.buffer[c + 1] * dev->pcm_vol_r) >> 15) * dev->master_vol_r) >> 15;
        }
    }

    dev->emu8k.pos = 0;
}

static void
emu10k1_speed_changed(void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    dev->timer_latch = (uint64_t) ((double) TIMER_USEC * (1000000.0 / dev->emu8k.freq));
}

static void
emu10k1_reset(void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;
    int        i;

    /* Reset PCI configuration registers. */
    memset(dev->pci_regs, 0, sizeof(dev->pci_regs));
    dev->pci_regs[0x00]                  = 0x02;
    dev->pci_regs[0x01]                  = 0x11;
    AS_U16(dev->pci_regs[0x02]) = dev->type;
    dev->pci_regs[0x06]                  = 0x90;
    dev->pci_regs[0x07]                  = 0x02;
    dev->pci_regs[0x08]                  = emu10k1_models[dev->model].rev[0];
    dev->pci_regs[0x0a]                  = 0x01;
    dev->pci_regs[0x0b]                  = 0x04;
    dev->pci_regs[0x0d]                  = 0x20;
    dev->pci_regs[0x0e]                  = 0x80;
    dev->pci_regs[0x10]                  = 0x01;
    dev->pci_regs[0x2c]                  = 0x02;
    dev->pci_regs[0x2d]                  = 0x11;
    AS_U16(dev->pci_regs[0x2e]) = emu10k1_models[dev->model].id;
    dev->pci_regs[0x34]                  = 0xdc;
    dev->pci_regs[0x3d]                  = 0x01;
    dev->pci_regs[0x3e]                  = 0x02;
    dev->pci_regs[0x3f]                  = 0x14;
    dev->pci_regs[0xdc]                  = 0x01;
    dev->pci_regs[0xde]                  = 0x22;
    dev->pci_regs[0xdf]                  = 0x06;

    memset(dev->pci_game_regs, 0, sizeof(dev->pci_game_regs));
    dev->pci_game_regs[0x00] = 0x02;
    dev->pci_game_regs[0x01] = 0x11;
    dev->pci_game_regs[0x02] = (dev->type == EMU10K1) ? 0x02 : 0x03;
    dev->pci_game_regs[0x03] = 0x70;
    dev->pci_game_regs[0x06] = 0x90;
    dev->pci_game_regs[0x07] = 0x02;
    dev->pci_game_regs[0x08] = emu10k1_models[dev->model].rev[1];
    dev->pci_game_regs[0x0a] = 0x80;
    dev->pci_game_regs[0x0b] = 0x09;
    dev->pci_game_regs[0x0d] = 0x20;
    dev->pci_game_regs[0x0e] = 0x80;
    dev->pci_game_regs[0x10] = 0x01;
    dev->pci_game_regs[0x2c] = 0x02;
    dev->pci_game_regs[0x2d] = 0x11;
    dev->pci_game_regs[0x2e] = (dev->type == EMU10K1) ? 0x20 : 0x40;
    dev->pci_game_regs[0x34] = 0xdc;
    dev->pci_game_regs[0xdc] = 0x01;
    dev->pci_game_regs[0xde] = 0x22;
    dev->pci_game_regs[0xdf] = 0x06;

    /* Reset I/O space registers. */
    memset(dev->io_regs, 0, sizeof(dev->io_regs));
    dev->io_regs[0x02]  = 0xff; /* PTR_ADDRESS maxed out */
    dev->io_regs[0x03]  = 0x07;
    dev->io_regs[0x14]  = 0x0e; /* HCFG_MUTEBUTTONENABLE | HCFG_LOCKTANKCACHE | HCFG_LOCKSOUNDCACHE */
    dev->emu8k.emu10k1_cache_locked = 1;
    dev->timer_interval = 1024;
    dev->timer_count    = 0;

    /* Default state of voice-specific registers is unclear. */

    /* Reset indirect and DSP registers. */
    memset(dev->indirect_regs, 0, sizeof(dev->indirect_regs));
    emu10k1_update_slots(dev);
    dev->indirect_regs[0x50]  = 0xffffffff; /* CDCS */
    dev->indirect_regs[0x51]  = 0xffffffff; /* GPSCS */
    dev->indirect_regs[0x52]  = 0x00069400; /* DBG_STEP=0x0a | DBG_SINGLE_STEP | SATURATION_ADDR=0x06 */
    dev->indirect_regs[0x11c] = 0xfffe0000; /* default GPRs */
    dev->indirect_regs[0x11d] = 0xfffc0000;
    dev->indirect_regs[0x126] = 0xfffff000;
    dev->indirect_regs[0x127] = 0xfffff000;
    dev->indirect_regs[0x128] = 0x70000000;
    dev->indirect_regs[0x129] = 0x00000007;
    dev->indirect_regs[0x12a] = 0x0000f800;
    dev->indirect_regs[0x12b] = 0x0000e000;
    dev->indirect_regs[0x12c] = 0x00000020;
    dev->indirect_regs[0x12d] = 0x0000001b;
    dev->indirect_regs[0x12e] = 0x02001000;
    dev->indirect_regs[0x12f] = 0x04001000;
    dev->indirect_regs[0x130] = 0x00000800;
    dev->indirect_regs[0x131] = 0x00000019;
    dev->indirect_regs[0x133] = 0x7fffffff;
    dev->indirect_regs[0x134] = 0x7fffffff;
    dev->indirect_regs[0x13d] = 0x7fffffff;
    dev->indirect_regs[0x13e] = 0x7fffffff;
    dev->indirect_regs[0x143] = 0x7fffffff;
    dev->indirect_regs[0x144] = 0x7fffffff;
    dev->indirect_regs[0x148] = 0x7fffffff;
    dev->indirect_regs[0x149] = 0x7fffffff;
    dev->indirect_regs[0x14a] = 0x7fffffff;
    dev->indirect_regs[0x14b] = 0x7fffffff;
    dev->indirect_regs[0x152] = 0x7fffffff;
    dev->indirect_regs[0x153] = 0x7fffffff;
    dev->indirect_regs[0x18c] = 0x40000000;
    dev->indirect_regs[0x18d] = 0x40000000;
    dev->indirect_regs[0x18e] = 0x82a36037;
    dev->indirect_regs[0x18f] = 0x82a36037;
    dev->indirect_regs[0x190] = 0x3d67a012;
    dev->indirect_regs[0x191] = 0x3d67a012;
    dev->indirect_regs[0x192] = 0x7d5c9fc9;
    dev->indirect_regs[0x193] = 0x7d5c9fc9;
    dev->indirect_regs[0x194] = 0xc2985fee;
    dev->indirect_regs[0x195] = 0xc2985fee;
    dev->indirect_regs[0x196] = 0x08000000;
    dev->indirect_regs[0x197] = 0x08000000;
    dev->indirect_regs[0x198] = 0xf4a6bd88;
    dev->indirect_regs[0x199] = 0xf4a6bd88;
    dev->indirect_regs[0x19a] = 0x0448a161;
    dev->indirect_regs[0x19b] = 0x0448a161;
    dev->indirect_regs[0x19c] = 0x0b594278;
    dev->indirect_regs[0x19d] = 0x0b594278;
    dev->indirect_regs[0x19e] = 0xfbb75e9f;
    dev->indirect_regs[0x19f] = 0xfbb75e9f;
    if (dev->type == EMU10K1) {
        /* Default DSP program: ACC3 C_00000000, C_00000000, C_00000000, C_00000000 */
        for (i = 0x400; i < 0x800; i += 2) {
            dev->indirect_regs[i]     = 0x00010040;
            dev->indirect_regs[i | 1] = 0x00610040;
        }
    }
    dev->dsp.etram_mask = (8192 << 0) - 1;
    for (int pc = 0; pc < 0x200; pc++)
        emu10k1_dsp_code_changed(dev, pc);

    /* Reset I/O mappings. */
    emu10k1_remap(dev);
    emu10k1_remap_traps(dev);
    emu10k1_remap_gameport(dev);

    /* Invalidate any existing TLB. */
    for (i = 0; i < dev->emu8k.nvoices; i++) {
        dev->emu8k.voice[i].tlb_pos = 0;
        memset(dev->emu8k.voice[i].map, 0, sizeof(dev->emu8k.voice[0].map));
    }
}

/* The host's input (the microphone) and the line in, as sound.c hands them
   over (interleaved stereo at the capture rate). Kept within a quarter
   second of the ADC. */
static void
emu10k1_put_buffer(int16_t *host, int16_t *line, int len, void *priv)
{
    emu10k1_t *dev      = (emu10k1_t *) priv;
    int        cap_rate = sound_backend_input_get_rate();

    dev->in_rate = (cap_rate > 0) ? cap_rate : SOUND_FREQ;

    for (int c = 0; c < len; c++) {
        uint32_t i = dev->in_wr % EMU10K1_IN_RING;

        dev->in_ring[i * 4]     = host[c * 2];
        dev->in_ring[i * 4 + 1] = host[c * 2 + 1];
        dev->in_ring[i * 4 + 2] = line[c * 2];
        dev->in_ring[i * 4 + 3] = line[c * 2 + 1];
        dev->in_wr++;
    }

    uint32_t keep = (uint32_t) (dev->in_rate / 4);
    if (keep > (EMU10K1_IN_RING / 2))
        keep = EMU10K1_IN_RING / 2;
    if ((dev->in_wr - dev->in_rd) > keep) {
        dev->in_rd   = dev->in_wr - (keep / 2);
        dev->in_frac = 0.0;
    }
}

static void *
emu10k1_init(const device_t *info)
{
    emu10k1_t *dev = malloc(sizeof(emu10k1_t));
    memset(dev, 0, sizeof(emu10k1_t));

    /* Set the chip type and parameters. */
    int id = info->local;
    if (!(id & 0xffff)) /* config-specified ID */
        id |= device_get_config_int("model") & 0xffff;
    int i;
    for (i = 0; i < (sizeof(emu10k1_models) / sizeof(emu10k1_models[0])); i++) {
        if (emu10k1_models[i].id == id) {
            dev->type  = emu10k1_models[i].id >> 16;
            dev->model = i;
            break;
        }
    }
    if (i >= (sizeof(emu10k1_models) / sizeof(emu10k1_models[0]))) {
        fatal("EMU10K1: Unknown type 0x%05X selected\n", id);
        return NULL;
    }
    emu10k1_log("EMU10K1: init(%01X, %04X)\n", dev->type, emu10k1_models[dev->model].id & 0xffff);

    dev->pagemask = (dev->type == EMU10K1) ? 8191 : 4095;
    memcpy(&dev->dsp.regs[(dev->type == EMU10K1) ? 0x40 : 0xc0], dsp_constants, sizeof(dsp_constants));
    memcpy(&dev->dsp.regs[(dev->type == EMU10K1) ? 0x60 : 0xe0], dsp_constants, sizeof(dsp_constants)); /* undocumented shadow (unknown on non-EMU10K1) */
    dev->dsp.pipe_r[0] = dev->dsp.pipe_r[1] = EMU10K1_DSP_WO_NONE;
    dev->dsp.wake_dsp_thread = thread_create_event();
    dev->dsp.thread = thread_create(emu10k1_dsp_thread, dev);

    /* Initialize EMU8000 synth. */
    dev->emu8k.emu10k1_fxbuses = (dev->type == EMU10K1) ? 16 : 64;
    dev->emu8k.emu10k1_fxsends = (dev->type == EMU10K1) ? 4 : 8; /* before the rate tables, which depend on it */
    emu8k_init_standalone(&dev->emu8k, 64, FREQ_48000);
    dev->emu8k.readl           = emu10k1_mem_readl;
    dev->emu8k.clie            = (uint64_t *) &dev->indirect_regs[0x58];
    dev->emu8k.clip            = (uint64_t *) &dev->indirect_regs[0x5a];
    dev->emu8k.hlie            = (uint64_t *) &dev->indirect_regs[0x66];
    dev->emu8k.hlip            = (uint64_t *) &dev->indirect_regs[0x68];
    dev->emu8k.sole            = (uint64_t *) &dev->indirect_regs[0x5c];

    if (emu10k1_models[dev->model].codec) {
        /* Initialize AC97 codec. */
        ac97_codec       = &dev->codec;
        ac97_codec_count = 1;
        ac97_codec_id    = 0;
        device_add(emu10k1_models[dev->model].codec);
        dev->codec_mic_adc = ac97_codec_readw(dev->codec, 0x00) & 0x0001; /* ID0: dedicated mic PCM in */
    } else {
        /* No volume control in non-AC97 mode. */
        dev->master_vol_l = dev->master_vol_r = 32768;
        dev->pcm_vol_l = dev->pcm_vol_r = 32768;
        dev->cd_vol_l = dev->cd_vol_r = 32768;
    }

    /* Initialize playback timer. */
    timer_add(&dev->poll_timer, emu10k1_poll, dev, 0);
    emu10k1_speed_changed(dev);
    timer_advance_u64(&dev->poll_timer, dev->timer_latch);

    /* Initialize the sound source, which clocks the voices and DSP, and the CD audio filter. */
    dev->src         = sound_source_add_stream(I_NORMAL, emu10k1_get_buffer, dev); /* 48 kHz */
    dev->emu8k.clock = sound_source_get_pos_ptr(dev->src);
    sound_set_cd_audio_filter(emu10k1_filter_cd_audio, dev);

    /* Initialize audio input. The AC97 ADC runs all the time. */
    dev->in_rate        = SOUND_FREQ;
    dev->in_gain_reg[0] = dev->in_gain_reg[1] = 0x8000; /* muted, the record gain registers' default */
    sound_in_add_split_handler(emu10k1_put_buffer, dev);
    sound_in_start_input();
    if (dev->codec)
        dev->line_mon = sound_line_monitor_add(emu10k1_line_gain, dev);

    /* Initialize MPU-401. */
    mpu401_init(&dev->mpu[0], 0, 0, M_UART, device_get_config_int("receive_input"));
    mpu401_irq_attach(&dev->mpu[0], emu10k1_mpu0_irq_update, emu10k1_mpu0_irq_pending, dev);
    if (dev->type != EMU10K1) {
        mpu401_init(&dev->mpu[1], 0, 0, M_UART, 0);
        mpu401_irq_attach(&dev->mpu[1], emu10k1_mpu1_irq_update, emu10k1_mpu1_irq_pending, dev);
    }

    /* Initialize game port. */
    dev->gameport = gameport_add(&gameport_pnp_device);

    /* Initialize I/O traps. */
    for (i = 0; i < (sizeof(dev->io_traps) / sizeof(dev->io_traps[0])); i++) {
        dev->io_traps[i].trap = io_trap_add(emu10k1_io_trap, &dev->io_traps[i]);
        dev->io_traps[i].dev  = dev;
    }
    dev->io_traps[TRAP_DMA1].flag = 0xa0;
    dev->io_traps[TRAP_DMA2].flag = 0xe0;
    dev->io_traps[TRAP_PIC1].flag = 0x80;
    dev->io_traps[TRAP_PIC2].flag = 0xc0;
    dev->io_traps[TRAP_SB].flag   = 0x40;
    dev->io_traps[TRAP_OPL].flag  = 0x60;
    /* TRAP_MPU flag is 0x00 */

    /* Add PCI card. */
    pci_add_card(PCI_ADD_NORMAL, emu10k1_pci_read, emu10k1_pci_write, dev, &dev->pci_slot);

    /* Perform initial reset. */
    emu10k1_reset(dev);

#ifdef EMU10K1_SAMPLE_DUMP
    wav_header.fmt.sample_rate = dev->emu8k.freq;
    wav_header.fmt.channels    = dev->emu8k.emu10k1_fxbuses;
    wav_header.fmt.byte_rate   = (wav_header.fmt.sample_rate * wav_header.fmt.bits_sample * wav_header.fmt.channels) / 8;
    wav_header.fmt.block_align = (wav_header.fmt.bits_sample * wav_header.fmt.channels) / 8;

    for (i = 0; i < (sizeof(sample_dump_f) / sizeof(sample_dump_f[0])); i++) {
        sample_dump_f[i] = fopen(sample_dump_fn[i], "wb");
        if (!sample_dump_f[i])
            continue;

#    ifdef _WIN32
        /* Enable NTFS compression on dump files. This works despite the file being open. */
        HANDLE *hf = CreateFileA(sample_dump_fn[i], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (hf) {
            SHORT method = COMPRESSION_FORMAT_DEFAULT;
            DWORD ret;
            DeviceIoControl(hf, FSCTL_SET_COMPRESSION, &method, sizeof(method), NULL, 0, &ret, NULL);
            CloseHandle(hf);
        }
#    endif

        /* Write initial WAVE header. */
        fwrite(&wav_header, sizeof(wav_header), 1, sample_dump_f[i]);
    }
#endif

    return dev;
}

static void
emu10k1_close(void *priv)
{
    emu10k1_t *dev = (emu10k1_t *) priv;

    emu10k1_log("EMU10K1: close()\n");

    sound_in_stop_input();
    sound_in_remove_split_handler(emu10k1_put_buffer, dev);
    sound_line_monitor_remove(dev->line_mon);
    sound_source_remove(dev->src);

#ifdef EMU10K1_SAMPLE_DUMP
    for (int i = 0; i < (sizeof(sample_dump_f) / sizeof(sample_dump_f[0])); i++) {
        if (!sample_dump_f[i])
            continue;

        /* Retroactively fill data sizes in the WAVE header. */
        uint64_t pos         = ftello64(sample_dump_f[i]);
        wav_header.riff.size = MIN(pos - 8, (uint32_t) -1);
        wav_header.data.size = MIN(pos - sizeof(wav_header), (uint32_t) -1);
        fseek(sample_dump_f[i], 0, SEEK_SET);
        fwrite(&wav_header, sizeof(wav_header), 1, sample_dump_f[i]);

        fclose(sample_dump_f[i]);
        sample_dump_f[i] = NULL;
    }
#endif

    dev->dsp.stop = 1;
    atomic_store(&dev->dsp.go, 1);
    thread_set_event(dev->dsp.wake_dsp_thread);
    thread_wait(dev->dsp.thread);
    thread_destroy_event(dev->dsp.wake_dsp_thread);

    free(dev);
}

static const device_config_t sb_live_config[] = {
    { .name           = "model",
     .description    = "Model",
     .type           = CONFIG_SELECTION,
     .default_string = "",
     .default_int    = SB_LIVE_CT4670,
     .file_filter    = "",
     .spinner        = { 0 },
     .selection      = {
          { .description = "CT4620 (Creative CT1297)",
                 .value       = SB_LIVE_CT4620 },
          { .description = "CT4670 (Creative CT1297)",
                 .value       = SB_LIVE_CT4670 },
          { .description = "CT4760 (SigmaTel STAC9721)",
                 .value       = SB_LIVE_CT4760 },
          { .description = "CT4780 (Crystal CS4297A)",
                 .value       = SB_LIVE_CT4780 },
          { .description = "SB0060 (SigmaTel STAC9708)",
                 .value       = SB_LIVE_SB0060 },
          { .description = "SB0150 PCI 512 (Creative CT1297)",
                 .value       = SB_LIVE_SB0150 },
          { .description = "SB0220 (SigmaTel STAC9708)",
                 .value       = SB_LIVE_SB0220 },
          { .description = "SB0220 (SigmaTel STAC9758)",
                 .value       = SB_LIVE_SB0220_6CH },
          { .description = "" } } },
    { .name = "receive_input", .description = "Receive input (MPU-401)", .type = CONFIG_BINARY, .default_string = "", .default_int = 1 },
    { .name = "", .description = "", .type = CONFIG_END }
};

const device_t sb_live_device = {
    .name          = "Sound Blaster Live!",
    .internal_name = "sb_live",
    .flags         = DEVICE_PCI | DEVICE_AUDIO_IN,
    .local         = EMU10K1 << 16,
    .init          = emu10k1_init,
    .close         = emu10k1_close,
    .reset         = emu10k1_reset,
    .available     = NULL,
    .speed_changed = emu10k1_speed_changed,
    .force_redraw  = NULL,
    .config        = sb_live_config
};
