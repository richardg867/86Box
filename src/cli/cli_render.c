/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ANSI rendering module for the command line interface.
 *
 *
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2021-2026 RichardG.
 */
#include <math.h>
#define PNG_DEBUG 0

#include <png.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#ifdef _WIN32
#    include <fcntl.h>
#    include <windows.h>
#else
#    include <unistd.h>
#endif
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/cli.h>
#include <86box/fifo8.h>
#include <86box/path.h>
#include <86box/plat.h>
#include <86box/plat_dynld.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/video.h>

#define APPEND_SGR()              \
    if (!sgr_started) {           \
        sgr_started = 1;          \
        p += sprintf(p, "\033["); \
    } else {                      \
        p += sprintf(p, ";");     \
    }

#ifdef _WIN32
#    define LIBSIXELDLLAPI __stdcall
#else
#    define LIBSIXELDLLAPI
#endif

#ifdef _WIN32
#    define PATH_LIBSIXEL_DLL     "libsixel.1.dll"
#    define PATH_LIBSIXEL_DLL_ALT "libsixel.dll"
#elif defined(__APPLE__)
#    define PATH_LIBSIXEL_DLL     "libsixel.1.dylib"
#    define PATH_LIBSIXEL_DLL_ALT "libsixel.dylib"
#else
#    define PATH_LIBSIXEL_DLL     "libsixel.so.1"
#    define PATH_LIBSIXEL_DLL_ALT "libsixel.so"
#endif

enum {
    CLI_RENDER_BLANK = 0x00,
    CLI_RENDER_GFX   = 0x01,
    CLI_RENDER_CGA   = 0x10,
    CLI_RENDER_MDA   = 0x11,
};

#define CLI_RENDER_PALETTE_MS 100 /* minimum time between palette updates */

typedef struct {
    uint16_t framebuffer[CLI_RENDER_FB_SIZE]; /* characters and attributes last sent by the video card */
    uint16_t rendered[CLI_RENDER_FB_SIZE];    /* characters and attributes currently on the terminal */
    uint8_t  invalidate, do_blink;
    int      columns;
    uint32_t palette[16], palette_time; /* colors currently on the terminal */
} cli_render_line_t;

typedef struct _cli_render_png_ {
    uint8_t                  buffer[3072];
    uint16_t                 size;
    struct _cli_render_png_ *next;
} cli_render_png_t;

#define SIXEL_COLOR_AVAILABLE (1 << 31)
#define SIXEL_COLOR_RENDER    (1 << 30)
#define SIXEL_COLOR_SET       (1 << 29)
typedef struct {
    uint8_t sixmap[CLI_RENDER_GFXBUF_W];
    union {
        uint32_t rgb;
        uint8_t  r_g_b_f[4];
    };
} cli_render_sixel_t;

/* Lookup table for converting CGA colors to the ANSI palette. */
const uint8_t cga_ansi_palette[] = {
    0, 4, 2, 6, 1, 5, 3, 7,      /* regular */
    8, 12, 10, 14, 9, 13, 11, 15 /* bright */
};

/* Lookup table for converting code page 437 to UTF-8. */
static const char *cp437[] = {
    /* 00 */ " ", "\xE2\x98\xBA", "\xE2\x98\xBB", "\xE2\x99\xA5", "\xE2\x99\xA6", "\xE2\x99\xA3", "\xE2\x99\xA0", "\xE2\x80\xA2", "\xE2\x97\x98", "\xE2\x97\x8B", "\xE2\x97\x99", "\xE2\x99\x82", "\xE2\x99\x80", "\xE2\x99\xAA", "\xE2\x99\xAB", "\xE2\x98\xBC",
    /* 10 */ "\xE2\x96\xBA", "\xE2\x97\x84", "\xE2\x86\x95", "\xE2\x80\xBC", "\xC2\xB6", "\xC2\xA7", "\xE2\x96\xAC", "\xE2\x86\xA8", "\xE2\x86\x91", "\xE2\x86\x93", "\xE2\x86\x92", "\xE2\x86\x90", "\xE2\x88\x9F", "\xE2\x86\x94", "\xE2\x96\xB2", "\xE2\x96\xBC",
    /* 20 */ " ", "!", "\"", "#", "$", "%", "&", "'", "(", ")", "*", "+", ",", "-", ".", "/",
    /* 30 */ "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", ":", ";", "<", "=", ">", "?",
    /* 40 */ "@", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O",
    /* 50 */ "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "[", "\\", "]", "^", "_",
    /* 60 */ "`", "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o",
    /* 70 */ "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "{", "\xC2\xA6", "}", "~", "\xE2\x8C\x82",
    /* 80 */ "\xC3\x87", "\xC3\xBC", "\xC3\xA9", "\xC3\xA2", "\xC3\xA4", "\xC3\xA0", "\xC3\xA5", "\xC3\xA7", "\xC3\xAA", "\xC3\xAB", "\xC3\xA8", "\xC3\xAF", "\xC3\xAE", "\xC3\xAC", "\xC3\x84", "\xC3\x85",
    /* 90 */ "\xC3\x89", "\xC3\xA6", "\xC3\x86", "\xC3\xB4", "\xC3\xB6", "\xC3\xB2", "\xC3\xBB", "\xC3\xB9", "\xC3\xBF", "\xC3\x96", "\xC3\x9C", "\xC2\xA2", "\xC2\xA3", "\xC2\xA5", "\xE2\x82\xA7", "\xC6\x92",
    /* A0 */ "\xC3\xA1", "\xC3\xAD", "\xC3\xB3", "\xC3\xBA", "\xC3\xB1", "\xC3\x91", "\xC2\xAA", "\xC2\xBA", "\xC2\xBF", "\xE2\x8C\x90", "\xC2\xAC", "\xC2\xBD", "\xC2\xBC", "\xC2\xA1", "\xC2\xAB", "\xC2\xBB",
    /* B0 */ "\xE2\x96\x91", "\xE2\x96\x92", "\xE2\x96\x93", "\xE2\x94\x82", "\xE2\x94\xA4", "\xE2\x95\xA1", "\xE2\x95\xA2", "\xE2\x95\x96", "\xE2\x95\x95", "\xE2\x95\xA3", "\xE2\x95\x91", "\xE2\x95\x97", "\xE2\x95\x9D", "\xE2\x95\x9C", "\xE2\x95\x9B", "\xE2\x94\x90",
    /* C0 */ "\xE2\x94\x94", "\xE2\x94\xB4", "\xE2\x94\xAC", "\xE2\x94\x9C", "\xE2\x94\x80", "\xE2\x94\xBC", "\xE2\x95\x9E", "\xE2\x95\x9F", "\xE2\x95\x9A", "\xE2\x95\x94", "\xE2\x95\xA9", "\xE2\x95\xA6", "\xE2\x95\xA0", "\xE2\x95\x90", "\xE2\x95\xAC", "\xE2\x95\xA7",
    /* D0 */ "\xE2\x95\xA8", "\xE2\x95\xA4", "\xE2\x95\xA5", "\xE2\x95\x99", "\xE2\x95\x98", "\xE2\x95\x92", "\xE2\x95\x93", "\xE2\x95\xAB", "\xE2\x95\xAA", "\xE2\x94\x98", "\xE2\x94\x8C", "\xE2\x96\x88", "\xE2\x96\x84", "\xE2\x96\x8C", "\xE2\x96\x90", "\xE2\x96\x80",
    /* E0 */ "\xCE\xB1", "\xC3\x9F", "\xCE\x93", "\xCF\x80", "\xCE\xA3", "\xCF\x83", "\xC2\xB5", "\xCF\x84", "\xCE\xA6", "\xCE\x98", "\xCE\xA9", "\xCE\xB4", "\xE2\x88\x9E", "\xCF\x86", "\xCE\xB5", "\xE2\x88\xA9",
    /* F0 */ "\xE2\x89\xA1", "\xC2\xB1", "\xE2\x89\xA5", "\xE2\x89\xA4", "\xE2\x8C\xA0", "\xE2\x8C\xA1", "\xC3\xB7", "\xE2\x89\x88", "\xC2\xB0", "\xE2\x88\x99", "\xC2\xB7", "\xE2\x88\x9A", "\xE2\x81\xBF", "\xC2\xB2", "\xE2\x96\xA0", "\xC2\xA0"
};

/* Fallback ASCII-only code page 437 character set for non-UTF-8 terminals. The first
   character is the DEC charset ID, and the second character is the character itself.
   Charset B is assumed to be ISO 8859-1 (98% identical to DEC MCS), not plain ASCII. */
static const char *cp437_fallback[] = {
    /* 00 */ "B ", "Bo", "Bo", "Bo", "0`", "B^", "B^", "0~", "0~", "0f", "0f", "BM", "BF", "B8", "B8", "Bo",
    /* 10 */ "B>", "B<", ">|", "B!", "B\xB6", "B\xA7", "B-", ">|", ">|", ">~", ">}", ">{", "BL", ">M", ">D", ">E",
    /* 20 */ "B ", "B!", "B\"", "B#", "B$", "B%", "B&", "B'", "B(", "B)", "B*", "B+", "B,", "B-", "B.", "B/",
    /* 30 */ "B0", "B1", "B2", "B3", "B4", "B5", "B6", "B7", "B8", "B9", "B:", "B;", "B<", "B=", "B>", "B?",
    /* 40 */ "B@", "BA", "BB", "BC", "BD", "BE", "BF", "BG", "BH", "BI", "BJ", "BK", "BL", "BM", "BN", "BO",
    /* 50 */ "BP", "BQ", "BR", "BS", "BT", "BU", "BV", "BW", "BX", "BY", "BZ", "B[", "B\\", "B]", "B^", "B_",
    /* 60 */ "B`", "Ba", "Bb", "Bc", "Bd", "Be", "Bf", "Bg", "Bh", "Bi", "Bj", "Bk", "Bl", "Bm", "Bn", "Bo",
    /* 70 */ "Bp", "Bq", "Br", "Bs", "Bt", "Bu", "Bv", "Bw", "Bx", "By", "Bz", "B{", "B|", "B}", "B~", ">D",
    /* 80 */ "B\xC7", "B\xFC", "B\xE9", "B\xE2", "B\xE4", "B\xE0", "B\xE5", "B\xE7", "B\xEA", "B\xEB", "B\xE8", "B\xEF", "B\xEE", "B\xEC", "B\xC4", "B\xC5",
    /* 90 */ "B\xC9", "B\xE6", "B\xC6", "B\xF4", "B\xF6", "B\xF2", "B\xFB", "B\xF9", "B\xFF", "B\xD6", "B\xDC", "B\xA2", "0}", "B\xA5", "BP", ">v",
    /* A0 */ "B\xE1", "B\xED", "B\xF3", "B\xFA", "B\xF1", "B\xD1", "B\xAA", "0\xBA", "B\xBF", ">5", ">`", "B\xBD", "B\xBC", "B\xA1", "B\xAB", "B\xBB",
    /* B0 */ "0a", "0a", "0a", "0x", "0u", "0u", "0u", "0k", "0k", "0u", "0x", "0k", "0j", "0j", "0j", "0k",
    /* C0 */ "0m", "0v", "0w", "0t", "0q", "0n", "0t", "0t", "0m", "0l", "0v", "0w", "0t", "0q", "0n", "0v",
    /* D0 */ "0v", "0w", "0w", "0m", "0m", "0l", "0l", "0n", "0n", "0j", "0l", "0a", "0s", "0a", "0a", "0o",
    /* E0 */ ">a", ">b", ">G", "0{", ">S", ">s", "Bu", ">t", ">F", ">J", ">W", ">d", ">B", ">f", ">e", ">\\",
    /* F0 */ ">O", "0g", "0z", "0y", ">$", ">%", ">C", ">I", "0f", "0~", "0~", ">V", "Bn", "B\xB2", ">O", "B "
};

/* Lookup table for encoding images as base64. */
static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* libsixel dynamic loading imports. */
static void *(LIBSIXELDLLAPI *sixel_dither_get)(int builtin_dither);
static int(LIBSIXELDLLAPI *sixel_output_new)(void **output,
                                             int (*fn_write)(char *data, int size, void *priv),
                                             void *priv, void *allocator);
static void(LIBSIXELDLLAPI *sixel_output_destroy)(void *output);
static int(LIBSIXELDLLAPI *sixel_encode)(unsigned char *pixels, int width, int height,
                                         int depth, void *dither, void *context);

static dllimp_t libsixel_imports[] = {
    // clang-format off
    { "sixel_dither_get",     &sixel_dither_get     },
    { "sixel_output_new",     &sixel_output_new     },
    { "sixel_output_destroy", &sixel_output_destroy },
    { "sixel_encode",         &sixel_encode         },
    { NULL,                   NULL                  }
    // clang-format on
};
static void *libsixel_handle = NULL,
            *libsixel_dither = NULL, *libsixel_output = NULL;

static char    infobox[256];
static uint8_t palette_4bit[16], palette_8bit[16], sixel_color_mask[3];
static int     cursor_x = -1, cursor_y = -1, cursor_visible = -1, cursor_moved = 1; /* visible: -1 = unknown */
static uint32_t            clear_color, clear_time;
static uint32_t            colors_8bit[256], palette_24bit[16];
static double              sixel_color_factor[3];
static time_t              gfx_last = 0;
static int                 png_size = 0, sixel_color_regs = -1;
static cli_render_png_t   *png_first, *png_current;
static cli_render_sixel_t *sixel_colors;
static cli_render_line_t  *lines[CLI_RENDER_MAX_LINES];
static struct {
    thread_t *thread;
    event_t  *wake_render_thread, *render_complete;
    ATOMIC_INT render_pending;

    uint8_t mode, block, invalidate_all;

    const uint8_t *fb;
    uint8_t        prev_mode, y, rowcount, prev_rowcount,
        do_render, do_blink, con;
    uint16_t ca;
    uint32_t fb_base, fb_mask, fb_step;
    int      xlimit, xinc;

    uint8_t   *blit_fb;
    png_bytep *blit_lines;
    int        blit_sx, blit_sy;

    Fifo8   sideband;
    wchar_t title[200];

    char *infobox;
    int   infobox_sx, infobox_sy;
} render_data = { .prev_mode = -1, .y = CLI_RENDER_MAX_LINES + 1, .blit_sx = -1, .blit_sy = -1 };

#define ENABLE_CLI_RENDER_LOG 1
#ifdef ENABLE_CLI_RENDER_LOG
int cli_render_do_log = ENABLE_CLI_RENDER_LOG;

static void
cli_render_log(const char *fmt, ...)
{
    va_list ap;

    if (cli_render_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define cli_render_log(fmt, ...)
#endif

/* The render thread can also be woken up by title and side-band output, so it
   must be told when there is a rendering request to be completed. Otherwise,
   it would signal completion of a request while that is still being filled or
   rendered, allowing the next one (such as the next text line) to overwrite it. */
static void
cli_render_submit(void)
{
    ATOMIC_STORE(render_data.render_pending, 1);
    thread_set_event(render_data.wake_render_thread);
}

void
cli_render_blank(monitor_t *monitor)
{
    if (render_data.block || (monitor != cli_render_monitor))
        return;
    thread_wait_event(render_data.render_complete, -1);
    thread_reset_event(render_data.render_complete);

    render_data.mode = CLI_RENDER_BLANK;

    cli_render_submit();
}

void
cli_render_gfx(monitor_t *monitor, const char *str)
{
    if (render_data.block || (monitor != cli_render_monitor))
        return;

    /* Perform an image render if this terminal supports graphics. */
    if (cli_term.gfx_level) {
        /* Initialize stuff if this mode was just switched into. */
        if (!ATOMIC_LOAD(cli_blit)) {
            /* Tell video.c to start blitting to the image rendering buffer. */
            ATOMIC_STORE(cli_blit, 1);

            /* Render on the first opportunity. */
            gfx_last = 0;
        }

        /* Render image if we have valid data. */
        if (ATOMIC_LOAD(cli_blit) == 2) {
            /* Don't wait for an image that is still being rendered. */
            if (thread_wait_event(render_data.render_complete, (render_data.mode == CLI_RENDER_GFX) ? 0 : -1))
                return;
            thread_reset_event(render_data.render_complete);

            render_data.mode = CLI_RENDER_GFX;

            cli_render_submit();
        }

        return;
    }

    /* Render infobox otherwise. */
    cli_render_gfx_box(monitor, str);
}

void
cli_render_gfx_blit(bitmap_t *bitmap, int x, int y, int w, int h)
{
    /* Don't overflow the image rendering buffer. */
    if (w >= CLI_RENDER_GFXBUF_W)
        w = CLI_RENDER_GFXBUF_W;
    if (h >= CLI_RENDER_GFXBUF_H)
        h = CLI_RENDER_GFXBUF_H;

    /* Allocate image rendering buffer and line pointer array if required. */
    if (!render_data.blit_fb)
        render_data.blit_fb = malloc(CLI_RENDER_GFXBUF_W * CLI_RENDER_GFXBUF_H * 3);
    if (!render_data.blit_lines)
        render_data.blit_lines = malloc(sizeof(png_bytep) * CLI_RENDER_GFXBUF_H);

    /* Blit lines to the image rendering buffer. */
    uint8_t  *p = render_data.blit_fb;
    uint32_t *q, temp;
    for (int dy = 0; dy < h; dy++) {
        /* Update line pointer array. */
        render_data.blit_lines[dy] = p;

        /* Blit line. */
        q = &bitmap->line[y++][x];
        for (int dx = 0; dx < w; dx++) {
            temp = *q++;
            *p++ = (temp >> 16) & 0xff;
            *p++ = (temp >> 8) & 0xff;
            *p++ = temp & 0xff;
        }
    }

    /* Set image render parameters. */
    render_data.blit_sx = w;
    render_data.blit_sy = h;

    /* Tell the main thread we have valid image data. */
    ATOMIC_STORE(cli_blit, 2);
}

void
cli_render_gfx_box(monitor_t *monitor, const char *str)
{
    if (render_data.block || (monitor != cli_render_monitor))
        return;
    thread_wait_event(render_data.render_complete, -1);
    thread_reset_event(render_data.render_complete);

    render_data.mode = CLI_RENDER_BLANK;

    render_data.infobox_sx = cli_term.size_x;
    render_data.infobox_sy = cli_term.size_y;
    strncpy(infobox, str, sizeof(infobox));
    infobox[sizeof(infobox) - 1] = '\0';
    render_data.infobox          = infobox;

    cli_render_submit();
}

void
cli_render_cga(monitor_t *monitor, uint8_t y, uint8_t rowcount,
               int xlimit, int xinc,
               const uint8_t *fb, uint32_t fb_base, uint32_t fb_mask, uint8_t fb_step,
               uint8_t do_render, uint8_t do_blink,
               uint32_t ca, uint8_t con)
{
    if (render_data.block || (monitor != cli_render_monitor))
        return;
    thread_wait_event(render_data.render_complete, -1);
    thread_reset_event(render_data.render_complete);

    render_data.mode      = CLI_RENDER_CGA;
    render_data.rowcount  = rowcount;
    render_data.xlimit    = xlimit;
    render_data.xinc      = xinc;
    render_data.fb        = fb;
    render_data.fb_base   = fb_base;
    render_data.fb_mask   = fb_mask;
    render_data.fb_step   = fb_step;
    render_data.do_render = do_render;
    render_data.do_blink  = do_blink;
    render_data.ca        = ca;
    render_data.con       = con;
    render_data.y         = y;

    cli_render_submit();
}

void
cli_render_mda(monitor_t *monitor, uint8_t y, uint8_t rowcount, int xlimit,
               const uint8_t *fb, uint16_t fb_base, uint32_t fb_mask,
               uint8_t do_render, uint8_t do_blink,
               uint16_t ca, uint8_t con)
{
    if (render_data.block || (monitor != cli_render_monitor) || (xlimit <= 0))
        return;
    thread_wait_event(render_data.render_complete, -1);
    thread_reset_event(render_data.render_complete);

    render_data.mode      = CLI_RENDER_MDA;
    render_data.rowcount  = rowcount;
    render_data.xlimit    = xlimit;
    render_data.xinc      = 1;
    render_data.fb        = fb;
    render_data.fb_base   = fb_base;
    render_data.fb_mask   = fb_mask;
    render_data.fb_step   = 1;
    render_data.do_render = do_render;
    render_data.do_blink  = do_blink;
    render_data.ca        = ca;
    render_data.con       = con;
    render_data.y         = y;

    cli_render_submit();
}

void
cli_render_write(char *s)
{
    fifo8_push_all(&render_data.sideband, (uint8_t *) s, strlen(s));
    thread_set_event(render_data.wake_render_thread);
}

void
cli_render_write_title(wchar_t *s)
{
    /* Copy title. */
    int len                = wcslen(s);
    len                    = MIN(len, sizeof_w(render_data.title) - 1);
    render_data.title[len] = '\0'; /* avoid potential race conditions leading to unbounded strings */
    wcsncpy(render_data.title, s, len);

    thread_set_event(render_data.wake_render_thread);
}

void
cli_render_monitorenter(void)
{
    if (render_data.block != 2) {
        thread_wait_event(render_data.render_complete, -1);
        thread_reset_event(render_data.render_complete);

        /* Block any further rendering. */
        render_data.block = 1;
    }

    /* Set up terminal. */
    fprintf(CLI_RENDER_OUTPUT,
            "\033[0m"        /* reset formatting */
            "\033[1H"        /* move cursor to top left corner */
            "\033[2J\033[3J" /* clear screen */
            "\033[%d q"      /* set cursor style to default (from query response, or default 0 which some terminals accept) */
            "\033[?25h"      /* show cursor */
            "\033>"          /* switch to Normal Keypad */
            "\033[<u"        /* disable kitty keyboard protocol */
            "\033[>4m"       /* reset xterm modifyOtherKeys */
            "\033[?1036l"    /* disable xterm metaSendsEscape */
            "\033[?1039l"    /* disable xterm altSendsEscape */
            "\033[?80l"      /* enable sixel scrolling */
            "\033[?1049l",   /* switch to Main Screen Buffer (do it last to prevent consequences of it not being supported) */
            cli_term.decrqss_cursor);

    if (render_data.block != 2) {
        cli_render_submit();
        thread_wait_event(render_data.render_complete, -1); /* avoid race conditions */
    }
}

void
cli_render_monitorexit(void)
{
    /* Clear kitty keyboard protocol flags as we'll be querying them again. */
    cli_term.kitty_input = 0;

    /* Set up terminal. */
    fprintf(CLI_RENDER_OUTPUT,
            "\033[?1049h" /* switch to Alternate Screen Buffer (do it first to prevent consequences of it not being supported) */
            "\033[?80h"   /* disable sixel scrolling */
            "\033[?1039h" /* enable xterm altSendsEscape (no-op on default config but we can't override this) */
            "\033[?1036h" /* enable xterm metaSendsEscape */
            "\033[>4;2m"  /* enable xterm modifyOtherKeys for all keys */
            "\033[>11u"   /* enable kitty keyboard protocol: disambiguate escape codes, report event types, report all keys as escape codes */
            "\033="       /* switch to Application Keypad */
            "%s"          /* query current cursor style and kitty keyboard protocol (all saved on response) if input is enabled */
            "\033[3 q"    /* set cursor style to blinking underline */
            "\033[%%%c",  /* set terminal encoding to UTF-8 or ISO-8859-1 */
            cli_term.can_input ? "\033P$q q\033\\\033[?u" : "", cli_term.can_utf8 ? 'G' : '@');
#ifdef _WIN32
    SetConsoleOutputCP(cli_term.can_utf8 ? 65001 : 1252);
#endif

    /* Clear and re-render the entire screen on the next rendering run. */
    render_data.invalidate_all = 1;

    /* If image rendering mode is currently active, then re-render on the first opportunity. */
    gfx_last = 0;

    /* Resume rendering. */
    render_data.block = 0;
}

static cli_render_line_t *
cli_render_getline(uint8_t y)
{
    /* Don't overflow the buffer. */
    if (y >= CLI_RENDER_MAX_LINES)
        return NULL;

    /* Allocate new structure if required. */
    cli_render_line_t *ret = lines[y];
    if (!ret) {
        ret = lines[y] = malloc(sizeof(cli_render_line_t));
        memset(ret, 0, sizeof(cli_render_line_t));
        ret->invalidate = 1;
    }

    return ret;
}

int
cli_render_setcolor_none(char *p, uint8_t index, uint8_t is_background)
{
    /* No color support. Most we can do is increase the intensity on a bright foreground.
       Use 75 (not sub/superscript) as a dummy SGR on background set operations to prevent a
       blank SGR string (;;) from resetting the foreground, due to the way APPEND_SGR works. */
    return sprintf(p, "%d", is_background ? 75 : ((index & 8) ? 1 : 22));
}

static int
cli_render_setcolor_3bit(char *p, uint8_t index, uint8_t is_background)
{
    /* Set an approximated color from the 8-color palette. */
    return sprintf(p, "%d", (is_background ? 40 : 30) + (palette_4bit[index] & 7));
}

static int
cli_render_setcolor_4bit(char *p, uint8_t index, uint8_t is_background)
{
    /* Set an approximated color from the 16-color palette. */
    uint8_t approx   = palette_4bit[index],
            pre_attr = 0, sgr = (is_background ? 40 : 30) + (approx & 7);

    if (approx & 8) {
        if (is_background) {
            pre_attr = sgr;
            sgr += 60; /* bright background: use non-standard SGR (pre_attr sets approximate 3-bit color as a backup) */
        } else {
            pre_attr = 1; /* bright foreground: increase intensity */
        }
    } else if (!is_background) {
        pre_attr = 22; /* regular foreground: decrease intensity */
    }

    if (pre_attr)
        return sprintf(p, "%d;%d", pre_attr, sgr);
    else
        return sprintf(p, "%d", sgr);
}

static int
cli_render_setcolor_8bit(char *p, uint8_t index, uint8_t is_background)
{
    /* Set an approximated color from the 256-color palette. */
    uint8_t approx = palette_8bit[index];
    if (approx < 8) /* save a little bit of bandwidth by using standard SGRs on 8-color palette colors */
        return sprintf(p, "%d", (is_background ? 40 : 30) + approx);
    else
        return sprintf(p, "%d;5;%d", is_background ? 48 : 38, approx);
}

static int
cli_render_setcolor_24bit(char *p, uint8_t index, uint8_t is_background)
{
    /* Set a full RGB color. */
    uint32_t color = palette_24bit[index];
    return sprintf(p, "%d;2;%d;%d;%d",
                   is_background ? 48 : 38,
                   (color >> 16) & 0xff,
                   (color >> 8) & 0xff,
                   color & 0xff);
}

void
cli_render_setcolorlevel(void)
{
    /* Set color functions and establish libsixel dithering level. */
    int libsixel_dither_level;
    switch (cli_term.color_level) {
        case TERM_COLOR_3BIT:
            cli_term.setcolor     = cli_render_setcolor_3bit;
            libsixel_dither_level = 0x2; /* SIXEL_BUILTIN_XTERM16 */
            break;

        case TERM_COLOR_4BIT:
            cli_term.setcolor     = cli_render_setcolor_4bit;
            libsixel_dither_level = 0x2; /* SIXEL_BUILTIN_XTERM16 */
            break;

        case TERM_COLOR_8BIT:
            cli_term.setcolor     = cli_render_setcolor_8bit;
            libsixel_dither_level = 0x3; /* SIXEL_BUILTIN_XTERM256 */
            break;

        case TERM_COLOR_24BIT:
            cli_term.setcolor     = cli_render_setcolor_24bit;
            libsixel_dither_level = 0x3; /* SIXEL_BUILTIN_XTERM256 */
            break;

        default:
            cli_term.setcolor     = cli_render_setcolor_none;
            libsixel_dither_level = 0x0; /* SIXEL_BUILTIN_MONO_DARK */
            break;
    }

    /* Partial line updates must not mix color levels. */
    render_data.invalidate_all = 1;

    /* Get libsixel dither object. */
    if (sixel_dither_get) {
        /* Limit level to what is supported by the color register count. */
        int libsixel_dither_level_max;
        if (cli_term.sixel_color_regs >= 256)
            libsixel_dither_level_max = 0x3; /* SIXEL_BUILTIN_XTERM256 */
        else if (cli_term.sixel_color_regs >= 16)
            libsixel_dither_level_max = 0x2; /* SIXEL_BUILTIN_XTERM16 */
        else
            libsixel_dither_level_max = 0x0; /* SIXEL_BUILTIN_MONO_DARK */

        /* Get dither object for the level. */
        libsixel_dither = sixel_dither_get(MIN(libsixel_dither_level, libsixel_dither_level_max));
    }
}

void
cli_render_findclosest(uint32_t color, uint8_t *best_4bit, uint8_t *best_8bit)
{
    uint8_t  exact, rdif, gdif, bdif;
    uint32_t palette_color;
    double   candidate, best = INFINITY;

    /* Look through 16- and 256-color palettes for the closest color to the desired one. */
    for (int i = 0; i < 256; i++) {
        /* Get palette color. */
        palette_color = colors_8bit[i];

        /* Measure color distance. */
        exact = palette_color == color;
        if (exact) {
            /* Force best candidate if this is an exact match. */
            candidate = -INFINITY;
        } else {
            /* Controversial formula, but good enough? */
            rdif      = ((palette_color >> 16) & 0xff) - ((color >> 16) & 0xff);
            gdif      = ((palette_color >> 8) & 0xff) - ((color >> 8) & 0xff);
            bdif      = (palette_color & 0xff) - (color & 0xff);
            candidate = sqrt((rdif * rdif) + (gdif * gdif) + (bdif * bdif));
        }

        /* Check if this is the best candidate so far. */
        if (candidate < best) {
            /* Mark this as the best candidate for each applicable palette. */
            best = candidate;
            if (i < 16)
                *best_4bit = i;
            *best_8bit = i;

            /* Stop if we've found an exact match. */
            if (exact)
                break;
        }
    }
}

void
cli_render_setpal(monitor_t *monitor, uint8_t index, uint32_t color)
{
    /* The palette of a display which isn't being shown doesn't matter. */
    if (monitor && (monitor != cli_render_monitor))
        return;

    /* Don't re-calculate if the color hasn't changed. */
    color &= 0xffffff;
    if (palette_24bit[index] == color)
        return;

    /* Look for the closest match. */
    cli_render_findclosest(color, &palette_4bit[index], &palette_8bit[index]);
    palette_24bit[index] = color;

    cli_render_log("CLI Render: setpal(%d, %06X) = %d/%d\n",
                   index, color, palette_4bit[index], palette_8bit[index]);
}

void
cli_render_setpal_rgbi(monitor_t *monitor, uint8_t index, uint8_t rgbi)
{
    /* Set a color from the standard CGA palette. */
    uint32_t color = (rgbi & 8) ? 0x555555 : 0x000000;
    if (rgbi & 1)
        color |= 0x0000aa;
    if (rgbi & 2)
        color |= ((rgbi & 15) == 6) ? 0x005500 : 0x00aa00; /* account for brown */
    if (rgbi & 4)
        color |= 0xaa0000;
    cli_render_setpal(monitor, index, color);
}

void
cli_render_resetpal(void)
{
    /* Load standard CGA palette. */
    for (int i = 0; i < 16; i++)
        cli_render_setpal_rgbi(NULL, cga_ansi_palette[i], i);
}

static char *
cli_render_clearbg(char *p)
{
    /* Use the black color for this terminal if applicable. */
    sprintf(p, "\033[0;");
    p += 4; /* get rid of gcc warning */
    int i = 0;
    if ((render_data.prev_mode < CLI_RENDER_CGA) || !(i = cli_term.setcolor(p, 0, 1)))
        *--p = '\0';
    p += i;
    p += sprintf(p, "m");
    return p;
}

static uint32_t
cli_render_getcolor(uint8_t index)
{
    /* Get the color as seen by the terminal, to ignore changes it can't display. */
    switch (cli_term.color_level) {
        case TERM_COLOR_3BIT:
            return palette_4bit[index] & 7;

        case TERM_COLOR_4BIT:
            return palette_4bit[index];

        case TERM_COLOR_8BIT:
            return palette_8bit[index];

        case TERM_COLOR_24BIT:
            return palette_24bit[index];

        default:
            return 0;
    }
}

static void
cli_render_updateline(int y)
{
    char  buf[CLI_RENDER_ANSIBUF_SIZE];
    char *p = buf;

    /* Don't render lines which are empty or beyond the terminal's limit. */
    cli_render_line_t *line = lines[y];
    if (!line || !line->columns || (y >= cli_term.size_y))
        return;
    int columns = MIN(line->columns, cli_term.size_x);
    int full    = line->invalidate;

    /* Look for palette changes, which affect existing characters using those colors. These are
       rate limited to not flood the terminal on palette fades. If characters are rendered with
       new colors before then, invalidate those colors so that they are looked at again later. */
    uint8_t  mda              = render_data.prev_mode == CLI_RENDER_MDA;
    uint32_t now              = plat_get_ticks();
    int      update_palette   = full || ((now - line->palette_time) >= CLI_RENDER_PALETTE_MS);
    uint16_t changed_colors   = 0;
    uint16_t postponed_colors = 0;
    for (int i = 0; !mda && (i < 16); i++) {
        uint32_t color = cli_render_getcolor(i);
        if (color == line->palette[i])
            continue;
        if (update_palette) {
            line->palette[i] = color;
            changed_colors |= 1 << i;
        } else {
            postponed_colors |= 1 << i;
        }
    }
    if (changed_colors)
        line->palette_time = now;
    line->invalidate = 0;

    /* Start with a fresh state. Formatting is always reset between lines. */
    uint8_t sgr_started      = 0;
    uint8_t sgr_blackout     = -1;
    uint8_t prev_sgr_fg      = 0;
    uint8_t prev_sgr_bg      = 0;
    uint8_t prev_sgr_ul      = 0;
    uint8_t prev_sgr_int     = 0;
    uint8_t prev_sgr_reverse = 0;
    uint8_t prev_sgr_blink   = 0;
    int     prev_attr        = -1;
    char    in_charset       = 'B';
    int     cx               = -1;

    for (int x = 0; x < columns; x++) {
        /* Skip characters which are already on the terminal with the right colors. */
        uint16_t chr_attr = line->framebuffer[x];
        if (!full && (chr_attr == line->rendered[x])) {
            if (!changed_colors)
                continue;
            uint16_t colors = 1 << cga_ansi_palette[(chr_attr >> 12) & (line->do_blink ? 7 : 15)];
            if ((chr_attr & 0xff) && ((chr_attr & 0xff) != 0x20) && ((chr_attr & 0xff) != 0xff))
                colors |= 1 << cga_ansi_palette[(chr_attr >> 8) & 15]; /* not a blank character */
            if (!(colors & changed_colors))
                continue;
        }
        line->rendered[x] = chr_attr;

        /* Output what we have so far if the buffer is almost full. */
        if ((p - buf) > (sizeof(buf) - 256)) {
            fwrite(buf, 1, p - buf, CLI_RENDER_OUTPUT);
            p = buf;
        }

        /* Move to this character if required. */
        if (cx < 0) {
            if (x == 0)
                p += sprintf(p, "\033[%dH", y + 1);
            else
                p += sprintf(p, "\033[%d;%dH", y + 1, x + 1);
            if (mda)
                p = cli_render_clearbg(p);
        } else if (cx != x) {
            char move[16];
            int  move_len = (x == (cx + 1)) ? sprintf(move, "\033[C") : sprintf(move, "\033[%dC", x - cx);

            /* Print the unchanged characters in between again if that takes up no more
               bandwidth than moving over them, and requires no formatting changes. */
            char gap[32];
            int  gap_len = 0;
            for (int i = cx; i < x; i++) {
                uint8_t     chr = (mda && !(line->framebuffer[i] & 0x7700)) ? 0 : (line->framebuffer[i] & 0xff);
                const char *str = cli_term.can_utf8 ? cp437[chr] : &cp437_fallback[chr][1];
                gap_len += strlen(str);
                if ((gap_len > move_len) || ((line->framebuffer[i] >> 8) != prev_attr) || (!cli_term.can_utf8 && (cp437_fallback[chr][0] != in_charset))) {
                    gap_len = 0;
                    break;
                }
                strcpy(&gap[gap_len - strlen(str)], str);
            }
            p += sprintf(p, "%s", gap_len ? gap : move);
        }
        cx = x + 1;

        /* Set formatting if it's different from the last character's. */
        uint8_t chr  = chr_attr & 0xff;
        uint8_t attr = chr_attr >> 8;
        if (!mda && (attr != prev_attr)) {
            /* If blinking is enabled, use the top bit for that instead of bright background. */
            uint8_t sgr_fg    = cga_ansi_palette[attr & 15];
            uint8_t sgr_bg    = cga_ansi_palette[(attr >> 4) & (line->do_blink ? 7 : 15)];
            uint8_t sgr_blink = line->do_blink && (attr & 0x80);

            /* Set foreground color. */
            if ((prev_attr < 0) || (sgr_fg != prev_sgr_fg)) {
                APPEND_SGR();
                p += cli_term.setcolor(p, sgr_fg, 0);
                prev_sgr_fg = sgr_fg;
            }

            /* Set background color. */
            if ((prev_attr < 0) || (sgr_bg != prev_sgr_bg)) {
                APPEND_SGR();
                p += cli_term.setcolor(p, sgr_bg, 1);
                prev_sgr_bg = sgr_bg;
            }

            /* Set blink. */
            if (sgr_blink != prev_sgr_blink) {
                APPEND_SGR();
                p += sprintf(p, sgr_blink ? ((cli_term.ctl_level & TERM_CTL_RAPIDBLINK) ? "6" : "5") : "25");
                prev_sgr_blink = sgr_blink;
            }
        } else if (mda) {
            uint8_t attr77 = attr & 0x77;
            if (!attr77) {
                /* Create a blank space by discarding all attributes then printing a space. */
                if (!sgr_blackout) {
                    APPEND_SGR();
                    p += sprintf(p, "0;");
                    p += cli_term.setcolor(p, 0, 1);
                    prev_sgr_ul = prev_sgr_int = prev_sgr_blink = prev_sgr_reverse = 0;
                }
                sgr_blackout = 1;
                chr          = 0;
            } else {
                sgr_blackout = 0;

                /* Set reverse. */
                uint8_t sgr_reverse = (attr77 == 0x70);
                if (sgr_reverse != prev_sgr_reverse) {
                    APPEND_SGR();
                    p += sprintf(p, sgr_reverse ? "7" : "27");
                    prev_sgr_reverse = sgr_reverse;
                }

                /* Set underline. Cannot co-exist with reverse. */
                uint8_t sgr_ul = ((attr & 0x07) == 1) && !sgr_reverse;
                if (sgr_ul != prev_sgr_ul) {
                    APPEND_SGR();
                    p += sprintf(p, sgr_ul ? "4" : "24");
                    prev_sgr_ul = sgr_ul;
                }

                /* Set blink, if enabled. */
                uint8_t sgr_blink = (attr & 0x80) && line->do_blink;
                if (sgr_blink != prev_sgr_blink) {
                    APPEND_SGR();
                    p += sprintf(p, sgr_blink ? ((cli_term.ctl_level & TERM_CTL_RAPIDBLINK) ? "6" : "5") : "25");
                    prev_sgr_blink = sgr_blink;
                }

                /* Set intense. Cannot co-exist with both reverse and blink simultaneously. */
                uint8_t sgr_int = (attr & 0x08) && !(sgr_reverse && sgr_blink);
                if (sgr_int != prev_sgr_int) {
                    APPEND_SGR();
                    p += sprintf(p, sgr_int ? "1" : "22");
                    prev_sgr_int = sgr_int;
                }
            }
        }
        prev_attr = attr;

        /* Finish any SGRs we may have started. */
        if (sgr_started) {
            sgr_started = 0;
            *p++        = 'm';
        }

        /* Add character. */
        if (cli_term.can_utf8) {
            p += sprintf(p, "%s", cp437[chr]);
        } else {
            /* Switch charsets if required. */
            if (in_charset != cp437_fallback[chr][0]) {
                in_charset = cp437_fallback[chr][0];
                p += sprintf(p, "\033(%s", cp437_fallback[chr]);
            } else {
                p += sprintf(p, "%s", &cp437_fallback[chr][1]);
            }
        }
    }

    /* Stop if nothing was rendered. */
    if (cx < 0)
        return;
    for (int i = 0; i < 16; i++) {
        if (postponed_colors & (1 << i))
            line->palette[i] = 0xffffffff;
    }

    /* Go back to the ASCII charset if we switched out of it. */
    if (in_charset != 'B')
        p += sprintf(p, "\033(B");

    /* Clear any leftovers from a wider line. */
    if (full && (columns < cli_term.size_x)) {
        p = cli_render_clearbg(p);
        p += sprintf(p, "\033[K");
    }

    /* Reset formatting and output rendered line. */
    p += sprintf(p, "\033[0m");
    fwrite(buf, 1, p - buf, CLI_RENDER_OUTPUT);

    /* The cursor must be moved back to its place. */
    cursor_moved = 1;
}

static void
cli_render_updatecursor(void)
{
    /* The cursor is hidden if it's disabled or beyond the terminal's limit. */
    int visible = (cursor_x >= 0) && (cursor_y >= 0) && (cursor_x < cli_term.size_x) && (cursor_y < cli_term.size_y);
    if (visible && (cursor_moved || (cursor_visible != 1)))
        fprintf(CLI_RENDER_OUTPUT, "\033[%d;%dH", cursor_y + 1, cursor_x + 1);
    if (visible != cursor_visible)
        fputs(visible ? "\033[?25h" : "\033[?25l", CLI_RENDER_OUTPUT);
    cursor_moved   = 0;
    cursor_visible = visible;
}

static void
cli_render_updateinfobox(const char *text)
{
    if (!text[0])
        return;

    int         w         = strlen(text);
    const char *box_start = cli_term.can_utf8 ? "" : "\033(0";
    const char *box_end   = cli_term.can_utf8 ? "" : "\033(B";

    /* Render top line. */
    fprintf(CLI_RENDER_OUTPUT, "\033[0m\033[1H\033[30;47m%s%s", box_start, cli_term.can_utf8 ? cp437[0xc9] : "\x6C");
    for (int i = 0; i < w; i++)
        fputs(cli_term.can_utf8 ? cp437[0xcd] : "\x71", CLI_RENDER_OUTPUT);
    fprintf(CLI_RENDER_OUTPUT, "%s%s", cli_term.can_utf8 ? cp437[0xbb] : "\x6B", box_end);

    /* Render middle line. */
    const char *side = cli_term.can_utf8 ? cp437[0xba] : "\x78";
    fprintf(CLI_RENDER_OUTPUT, "\033[2H%s%s%s%s%s%s%s", box_start, side, box_end, text, box_start, side, box_end);

    /* Render bottom line. */
    fprintf(CLI_RENDER_OUTPUT, "\033[3H%s%s", box_start, cli_term.can_utf8 ? cp437[0xc8] : "\x6D");
    for (int i = 0; i < w; i++)
        fputs(cli_term.can_utf8 ? cp437[0xcd] : "\x71", CLI_RENDER_OUTPUT);
    fprintf(CLI_RENDER_OUTPUT, "%s%s\033[0m", cli_term.can_utf8 ? cp437[0xbc] : "\x6A", box_end);
}

static void
cli_render_clearscreen(int forget)
{
    char buf[256];
    strcpy(cli_render_clearbg(buf), "\033[2J\033[0m");
    fputs(buf, CLI_RENDER_OUTPUT);

    clear_color = cli_render_getcolor(0);
    clear_time  = plat_get_ticks();

    for (int i = 0; i < CLI_RENDER_MAX_LINES; i++) {
        if (lines[i]) {
            lines[i]->invalidate = 1;
            if (forget)
                lines[i]->columns = 0;
        }
    }
}

void
cli_render_updatescreen(void)
{
    /* Invalidate all lines. */
    render_data.invalidate_all = 1;
}

void
cli_render_process_base64(uint8_t *buf, int len)
{
    char     output_buf[257];
    char    *p     = output_buf;
    char    *limit = output_buf + (sizeof(output_buf) - 1);
    uint32_t tri;
    while (len > 0) {
        tri = buf[0] << 16;
        if (len >= 2) {
            tri |= buf[1] << 8;
            if (len >= 3)
                tri |= buf[2];
        }
        *p++ = base64[tri >> 18];
        *p++ = base64[(tri >> 12) & 0x3f];
        *p++ = (len == 1) ? '=' : base64[(tri >> 6) & 0x3f],
        *p++ = (len <= 2) ? '=' : base64[tri & 0x3f];
        if (p == limit) {
            *p = '\0';
            fputs(output_buf, CLI_RENDER_OUTPUT);
            p = output_buf;
        }
        len -= 3;
        buf += 3;
    }
    *p = '\0';
    fputs(output_buf, CLI_RENDER_OUTPUT);
}

static void
cli_render_process_pngwrite(png_structp png_ptr, png_bytep data, size_t length)
{
    png_size += length;

    /* Append data to current buffer if there's room. */
    int chunk_len = sizeof(png_current->buffer) - png_current->size;
    if (chunk_len) {
        if (length < chunk_len)
            chunk_len = length;
        memcpy(png_current->buffer + png_current->size, data, chunk_len);
        png_current->size += chunk_len;
        data += chunk_len;
        length -= chunk_len;
    }

    /* Output any remaining data to new buffer(s). */
    while (length > 0) {
        png_current->next = malloc(sizeof(cli_render_png_t));
        png_current       = png_current->next;
        png_current->next = NULL;

        chunk_len = MIN(length, sizeof(png_current->buffer));
        memcpy(png_current->buffer, data, chunk_len);
        png_current->size = chunk_len;
        data += chunk_len;
        length -= chunk_len;
    }
}

static void
cli_render_process_pngflush(png_structp png_ptr)
{
}

static int
cli_render_process_sixelwrite(char *data, int size, void *priv)
{
    fwrite(data, size, 1, priv);
    return 0;
}

static void
cli_render_process_sixel(uint8_t *fb, int sx, int sy)
{
    uint8_t *p = fb;
    int      i, j, x;

    /* Render using libsixel instead if available. */
    if (libsixel_dither) {
        j = sixel_encode(fb, sx, sy, 24, libsixel_dither, libsixel_output);
        if (UNLIKELY(j))
            cli_render_log("CLI Render: libsixel encode failed (%04X)\n", j);
        return;
    }

    /* Initialize sixel rendering palette first use of sixel rendering,
       or reinitialize it if the amount of color registers has changed. */
    if (UNLIKELY(cli_term.sixel_color_regs != sixel_color_regs)) {
        sixel_color_regs = cli_term.sixel_color_regs;

        /* Calculate color mask. This limits incoming colors to the palette size. */
        memset(sixel_color_mask, 0, sizeof(sixel_color_mask));
        for (i = sixel_color_regs - 1, j = 0; i; i >>= 1) {
            sixel_color_mask[j] = 0x80 | (sixel_color_mask[j] >> 1);
            if (sixel_color_regs >= 64) /* force grayscale mode if <= 2 bits per component */
                j = (j + 1) % 3;
        }

        /* Calculate factors used to convert masked 0-255 values into sixel's 0-100 scale. */
        for (i = 0; (i < 3) && sixel_color_mask[i]; i++)
            sixel_color_factor[i] = 2.55 / (255.0 / sixel_color_mask[i]);

        /* Initialize palette array. */
        if (sixel_colors)
            free(sixel_colors);
        sixel_colors = (cli_render_sixel_t *) calloc(sixel_color_regs, sizeof(cli_render_sixel_t));
    }

    /* Reset color state while clearing the color palette. */
    for (j = 0; j < sixel_color_regs; j++)
        sixel_colors[j].rgb = SIXEL_COLOR_AVAILABLE;

    /* Start sixel output. */
    fputs("\033P7;0q", CLI_RENDER_OUTPUT);

    /* Render each sixel row, which corresponds to 6 pixel rows. */
    for (int y = 0; (y < sy) && (y < (CLI_RENDER_GFXBUF_H - 6)); y += 6) {
        /* Go through columns on this sixel row, building the sixmap for each color. */
        for (i = 1; i < (1 << 6); i <<= 1) {
            for (x = 0; x < sx; x++) {
                /* Convert color to sixel scale. */
                uint32_t color;
                if (sixel_color_mask[1]) {
                    /* Component bit priority: green -> red -> blue */
                    color = (*p++ & sixel_color_mask[1]) / sixel_color_factor[1];
                    color |= (uint8_t) ((*p++ & sixel_color_mask[0]) / sixel_color_factor[0]) << 8;
                    color |= (uint8_t) ((*p++ & sixel_color_mask[2]) / sixel_color_factor[2]) << 16;
                } else {
                    /* Apply conversion in grayscale mode. */
                    if (video_graytype) {
                        if (video_graytype == 1)
                            color = ((54 * (uint32_t) p[2]) + (183 * (uint32_t) p[1]) + (18 * (uint32_t) p[0])) / 255;
                        else
                            color = ((uint32_t) p[2] + (uint32_t) p[1] + (uint32_t) p[0]) / 3;
                    } else
                        color = ((76 * (uint32_t) p[2]) + (150 * (uint32_t) p[1]) + (29 * (uint32_t) p[0])) / 255;
                    color = (uint8_t) ((color & sixel_color_mask[0]) / sixel_color_factor[0]);
                    color = color | (color << 8) | (color << 16);
                    p += 3;
                }

                /* Check palette. */
                cli_render_sixel_t *color_entry = &sixel_colors[0];
                for (j = 0; j < sixel_color_regs; j++) {
                    color_entry = &sixel_colors[j];
                    if (color_entry->rgb & SIXEL_COLOR_AVAILABLE) {
                        /* Palette end reached, assign new color. */
                        color_entry->rgb = color;
                        break;
                    } else if ((color_entry->rgb & 0x00ffffff) == color) {
                        /* Color found in palette. */
                        break;
                    }
                }

                /* Set bit in sixmap, and mark this color for rendering. */
                color_entry->sixmap[x] |= i;
                color_entry->rgb |= SIXEL_COLOR_RENDER;
            }
        }

        /* Render the sixmap for each color. */
        for (j = 0; j < sixel_color_regs; j++) {
            /* Don't render colors not marked for rendering. */
            cli_render_sixel_t *color_entry = &sixel_colors[j];
            if (!(color_entry->rgb & SIXEL_COLOR_RENDER)) {
                /* Stop if the palette has ended. */
                if (color_entry->rgb & SIXEL_COLOR_AVAILABLE)
                    break;
                else
                    continue;
            }

            /* Activate color register. */
            fprintf(CLI_RENDER_OUTPUT, "#%d", j);
            if (UNLIKELY(!(color_entry->rgb & SIXEL_COLOR_SET))) {
                /* Set color register if it wasn't already set. */
                color_entry->rgb |= SIXEL_COLOR_SET;
                fprintf(CLI_RENDER_OUTPUT, ";2;%d;%d;%d",
                        color_entry->r_g_b_f[0],
                        color_entry->r_g_b_f[1],
                        color_entry->r_g_b_f[2]);
            }

            /* Output sixels with RLE compression. */
            i            = 0;
            char prev_ch = -1;
            for (x = 0; x < sx; x++) {
                char ch = color_entry->sixmap[x];
                if (ch != prev_ch) {
                    if (i < 4) {
                        while (i--)
                            fputc(63 + prev_ch, CLI_RENDER_OUTPUT);
                    } else {
                        fprintf(CLI_RENDER_OUTPUT, "!%d%c", i, 63 + prev_ch);
                    }
                    i       = 0;
                    prev_ch = ch;
                }
                i++;
            }
            if (i < 4) {
                while (i--)
                    fputc(63 + prev_ch, CLI_RENDER_OUTPUT);
            } else {
                fprintf(CLI_RENDER_OUTPUT, "!%d%c", i, 63 + prev_ch);
            }

            /* Rewind this sixel row. */
            fputc('$', CLI_RENDER_OUTPUT);

            /* Reset color state for the next sixel row. */
            color_entry->rgb &= ~SIXEL_COLOR_RENDER;
            memset(color_entry->sixmap, 0, sizeof(color_entry->sixmap));
        }

        /* Move on to the next sixel row. */
        fputc('-', CLI_RENDER_OUTPUT);
    }

    /* Finish sixel output. */
    fputs("\033\\", CLI_RENDER_OUTPUT);
}

void
cli_render_process_screenshot(char *path, uint32_t *buf, int start_x, int start_y, int w, int h, int row_len)
{
    if (cli_term.gfx_level & (TERM_GFX_PNG | TERM_GFX_PNG_KITTY)) {
        /* Pass the screenshot PNG file through to the terminal. */
        FILE *f = fopen(path, "rb");
        if (f) {
            int     read;
            uint8_t buf[3072];

            /* Render PNG. */
            if (cli_term.gfx_level & TERM_GFX_PNG) {
                /* Output header. */
                fputs("\033]1337;File=name=", CLI_RENDER_OUTPUT);
                char *p = strrchr(path, '/'); /* workaround for nasty scope issues with qt path_get_basename */
#ifdef _WIN32
                char *p2 = strrchr(path, '\\');
                if (p2 && (p2 > p))
                    p = p2;
#endif
                if (p)
                    p++;
                else
                    p = path;
                cli_render_process_base64((uint8_t *) p, strlen(p));
                fseek(f, 0, SEEK_END);
                fprintf(CLI_RENDER_OUTPUT, ";size=%ld:", ftell(f));
                fseek(f, 0, SEEK_SET);

                /* Output image. */
                while ((read = fread(&buf, 1, sizeof(buf), f)))
                    cli_render_process_base64(buf, read);

                /* Output terminator. */
                fputc('\a', CLI_RENDER_OUTPUT);
            } else if (cli_term.gfx_level & TERM_GFX_PNG_KITTY) {
                /* Output image in chunks of up to 4096
                   base64-encoded bytes (3072 real bytes). */
                int i = 1;
                while ((read = fread(&buf, 1, sizeof(buf), f))) {
                    /* Output header. */
                    fputs("\033_G", CLI_RENDER_OUTPUT);
                    if (i) {
                        i = 0;
                        fputs("a=T,f=100,q=1,", CLI_RENDER_OUTPUT);
                    }
                    fprintf(CLI_RENDER_OUTPUT, "m=%d;", !feof(f));

                    /* Output chunk data as base64. */
                    cli_render_process_base64(buf, read);

                    /* Output terminator. */
                    fputs("\033\\", CLI_RENDER_OUTPUT);
                }

                fputc('\n', CLI_RENDER_OUTPUT);
            }

            /* Finish and flush output. */
            fflush(CLI_RENDER_OUTPUT);

            fclose(f);
        }
    } else if (cli_term.gfx_level & TERM_GFX_SIXEL) {
        /* Prepare a blit bitmap with the screenshot's screen data. */
        bitmap_t bitmap = { .w = w, .h = h, .dat = buf };
        for (int dy = 0; dy < h; dy++)
            bitmap.line[dy] = &buf[((start_y + dy) * row_len) + start_x];

        /* Run blit process on the bitmap. */
        cli_render_gfx_blit(&bitmap, 0, 0, w, h);

        /* Render the bitmap as sixels. */
        cli_render_process_sixel(render_data.blit_fb, w, h);
    }
}

static void
cli_render_process(void *priv)
{
    char buf[CLI_RENDER_ANSIBUF_SIZE];
    char infobox_text[sizeof(infobox) + 32] = { 0 };
    int  pending                            = 1;

    while (1) {
        /* Flush any output from the previous run. */
        fflush(CLI_RENDER_OUTPUT);

        /* Signal completion only if there was a rendering request. */
        if (pending) {
            ATOMIC_STORE(render_data.render_pending, 0);
            thread_set_event(render_data.render_complete);
        }

        thread_wait_event(render_data.wake_render_thread, -1);
        thread_reset_event(render_data.wake_render_thread);
        pending = ATOMIC_LOAD(render_data.render_pending);

        /* Output any requested title change. */
        if (render_data.title[0]) {
            char *p = buf;
            p += sprintf(p, "\033]0;");
            for (int i = 0; render_data.title[i]; i++) {
                if (cli_term.can_utf8 && (render_data.title[i] >= 0x80)) {
                    /* Encode UTF-8. */
                    int shift;
                    if (render_data.title[i] < 0x800)
                        shift = 1;
                    else if (render_data.title[i] < 0x10000)
                        shift = 2;
                    else if (render_data.title[i] < 0x200000)
                        shift = 3;
                    else
                        continue;
                    *p++ = ~(0x7f >> shift) | ((render_data.title[i] >> (shift * 6)) & (0x3f >> shift));
                    while (shift > 0) {
                        shift--;
                        *p++ = 0x80 | ((render_data.title[i] >> (shift * 6)) & 0x3f);
                    }
                } else if ((render_data.title[i] >= 0x20) && (render_data.title[i] <= 0x7e)) {
                    *p++ = render_data.title[i];
                }
            }
            *p++ = '\a';
            *p   = '\0';
            fputs(buf, CLI_RENDER_OUTPUT);
            render_data.title[0] = '\0';
        }

        /* Don't render anything if rendering is blocked. */
        if (render_data.block)
            continue;

        /* Output any requested side-band messages. */
        while (fifo8_num_used(&render_data.sideband))
            fputc(fifo8_pop(&render_data.sideband), CLI_RENDER_OUTPUT);

        /* Trigger invalidation on a mode transition. */
        int mode_changed = pending && (render_data.mode != render_data.prev_mode);
        if (mode_changed) {
            if (render_data.prev_mode == CLI_RENDER_BLANK)
                render_data.infobox = NULL; /* invalidate infobox when exiting BLANK */
            else if (render_data.prev_mode == CLI_RENDER_GFX)
                ATOMIC_STORE(cli_blit, 0); /* stop blitting when exiting GFX */
            render_data.prev_mode      = render_data.mode;
            render_data.invalidate_all = 1;
            infobox_text[0]            = '\0';
            cursor_x = cursor_y = -1;
        }

        /* Invalidate and redraw everything if requested. */
        if (render_data.invalidate_all) {
            render_data.invalidate_all = 0;

            fputs("\033[3J", CLI_RENDER_OUTPUT);
            cli_render_clearscreen(mode_changed);
            cursor_visible = -1;

            if (render_data.prev_mode == CLI_RENDER_BLANK) {
                cli_render_updateinfobox(infobox_text);
            } else if (render_data.prev_mode >= CLI_RENDER_CGA) {
                for (int i = 0; i < CLI_RENDER_MAX_LINES; i++)
                    cli_render_updateline(i);
            }
            cli_render_updatecursor();
        }

        /* The rendering data is only valid if there is a request. */
        if (!pending)
            continue;

        /* Render according to the current mode. */
        switch (render_data.mode) {
            case CLI_RENDER_BLANK:
                /* Render infobox if it has changed. */
                buf[0] = '\0';
                if (render_data.infobox)
                    snprintf(buf, sizeof(infobox_text), render_data.infobox, render_data.infobox_sx, render_data.infobox_sy);
                if (strcmp(buf, infobox_text)) {
                    strcpy(infobox_text, buf);
                    cli_render_clearscreen(1);
                    cli_render_updateinfobox(infobox_text);
                }
                break;

            case CLI_RENDER_CGA:
            case CLI_RENDER_MDA:
                /* The text line count changes along with the character height. Clear the screen
                   and forget about its contents, so that no lines beyond the new limits are left
                   behind, and all lines within them are re-rendered as they come in. This is only
                   done at the top, as the character height may change halfway through the screen. */
                if ((render_data.y == 0) && (render_data.rowcount != render_data.prev_rowcount)) {
                    render_data.prev_rowcount = render_data.rowcount;
                    cli_render_clearscreen(1);
                }

                /* Clear the screen if the black color has changed, as that is also used outside the text. */
                if ((render_data.y == 0) && (render_data.mode == CLI_RENDER_CGA) && (cli_render_getcolor(0) != clear_color) && ((plat_get_ticks() - clear_time) >= CLI_RENDER_PALETTE_MS))
                    cli_render_clearscreen(0);

                /* Get line structure. */
                cli_render_line_t *line = cli_render_getline(render_data.y);
                if (!line)
                    break;

                /* Changing the blink mode affects characters which have not changed. */
                if (render_data.do_blink != line->do_blink) {
                    line->do_blink   = render_data.do_blink;
                    line->invalidate = 1;
                }

                /* Hide cursor if it's disabled. */
                if (!render_data.con)
                    cursor_x = cursor_y = -1;

                /* Copy framebuffer while looking for the cursor position. */
                uint32_t fb_base = render_data.fb_base;
                int      columns = 0;
                for (int i = 0; (i < render_data.xlimit) && (columns < CLI_RENDER_FB_SIZE); i += render_data.xinc) {
                    if (render_data.do_render)
                        line->framebuffer[columns] = AS_U16(render_data.fb[(fb_base << 1) & render_data.fb_mask]);
                    else
                        line->framebuffer[columns] = 0;

                    /* If the cursor is on this location, set it as the new cursor position. */
                    if ((fb_base == render_data.ca) && render_data.con && ((cursor_x != columns) || (cursor_y != render_data.y))) {
                        cursor_x     = columns;
                        cursor_y     = render_data.y;
                        cursor_moved = 1;
                    }

                    columns++;
                    fb_base += render_data.fb_step;
                }

                /* Render the entire line if the text column count has changed. */
                if (columns != line->columns) {
                    line->columns    = columns;
                    line->invalidate = 1;
                }

                cli_render_updateline(render_data.y);
                cli_render_updatecursor();
                break;

            case CLI_RENDER_GFX:
                /* Make sure we have a framebuffer, and it's time to render. */
                if (!render_data.blit_fb || !render_data.blit_lines || !(time(NULL) - gfx_last)) /* render at ~1 fps minus rendering time */
                    break;

                /* Reset formatting and move cursor to top left corner. */
                sprintf(cli_render_clearbg(buf), "\033[1H");
                fputs(buf, CLI_RENDER_OUTPUT);

                if (cli_term.gfx_level & (TERM_GFX_PNG | TERM_GFX_PNG_KITTY)) {
                    /* Initialize PNG data. */
                    png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
                    png_size            = 0;
                    png_first = png_current = malloc(sizeof(cli_render_png_t));
                    png_first->size         = 0;
                    png_first->next         = NULL;

                    /* Set write function. */
                    png_set_write_fn(png_ptr, NULL, cli_render_process_pngwrite, cli_render_process_pngflush);

                    /* Output PNG to data buffer. */
                    png_infop info_ptr = png_create_info_struct(png_ptr);
                    png_set_IHDR(png_ptr, info_ptr, render_data.blit_sx, render_data.blit_sy,
                                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                                 PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
                    png_write_info(png_ptr, info_ptr);
                    png_write_image(png_ptr, render_data.blit_lines);
                    png_write_end(png_ptr, NULL);

                    /* Output PNG from data buffer according to the terminal's capabilities. */
                    if (cli_term.gfx_level & TERM_GFX_PNG) {
                        /* Output header. */
                        fprintf(CLI_RENDER_OUTPUT, "\033]1337;File=name=aS5wbmc=;size=%d:", png_size); /* i.png */

                        /* Output image. */
                        while (png_first) {
                            /* Output chunk data as base64. */
                            cli_render_process_base64(png_first->buffer, png_first->size);

                            /* Move on to the next chunk. */
                            png_current = png_first;
                            png_first   = png_first->next;
                            free(png_current);
                        }

                        /* Output terminator. */
                        fputc('\a', CLI_RENDER_OUTPUT);
                    } else if (cli_term.gfx_level & TERM_GFX_PNG_KITTY) {
                        /* Output image in chunks of up to 4096
                           base64-encoded bytes (3072 real bytes). */
                        int first = 1;
                        while (png_first) {
                            /* Output header. */
                            fputs("\033_G", CLI_RENDER_OUTPUT);
                            if (first) {
                                first = 0;
                                fputs("a=T,f=100,q=1,", CLI_RENDER_OUTPUT);
                            }
                            fprintf(CLI_RENDER_OUTPUT, "m=%d;", !!png_first->next);

                            /* Output chunk data as base64. */
                            cli_render_process_base64(png_first->buffer, png_first->size);

                            /* Output terminator. */
                            fputs("\033\\", CLI_RENDER_OUTPUT);

                            /* Move on to the next chunk. */
                            png_current = png_first;
                            png_first   = png_first->next;
                            free(png_current);
                        }
                    }
                } else if (cli_term.gfx_level & TERM_GFX_SIXEL) {
                    cli_render_process_sixel(render_data.blit_fb, render_data.blit_sx, render_data.blit_sy);
                }

                /* Update render time to keep track of framerate. */
                gfx_last = time(NULL);
                break;

            default:
                break;
        }
    }
}

void
cli_render_init(void)
{
    /* Try loading libsixel. */
    libsixel_handle = dynld_module(PATH_LIBSIXEL_DLL, libsixel_imports);
    if (!libsixel_handle)
        libsixel_handle = dynld_module(PATH_LIBSIXEL_DLL_ALT, libsixel_imports);
    if (libsixel_handle && sixel_output_new && sixel_encode) {
        /* Create output object. */
        sixel_output_new(&libsixel_output, cli_render_process_sixelwrite, CLI_RENDER_OUTPUT, NULL);
        if (!libsixel_output)
            goto no_libsixel;

        cli_render_log("CLI Render: libsixel loaded successfully\n");
    } else {
no_libsixel:
        sixel_dither_get = NULL; /* disable partially-loaded libsixel */

        cli_render_log("CLI Render: libsixel not loaded\n");
    }

    /* Perform initial terminal setup. */
    cli_render_monitorexit();

    /* Load RGB color values for the 256-color palette.
       Algorithm based on Linux's vt.c */
    int i;
    for (i = 0; i < 16; i++) { /* 16-color ANSI */
        colors_8bit[i] = (i & 8) ? 0x555555 : 0x000000;
        if (i & 1)
            colors_8bit[i] |= 0xaa0000;
        if (i & 2)
            colors_8bit[i] |= 0x00aa00; /* no CGA brown here */
        if (i & 4)
            colors_8bit[i] |= 0x0000aa;
    }
    for (; i < 232; i++) { /* color cube */
        colors_8bit[i] = ((uint8_t) ((i - 16) / 36 * 85 / 2) << 16) | ((uint8_t) ((i - 16) / 6 % 6 * 85 / 2) << 8) | ((uint8_t) ((i - 16) % 6 * 85 / 2));
    }
    for (; i < 256; i++) { /* grayscale ramp */
        colors_8bit[i] = (uint8_t) (i * 10 - 2312);
        colors_8bit[i] = (colors_8bit[i] << 8) | (colors_8bit[i] << 16);
    }

    /* Load standard CGA palette. */
    for (i = 0; i < 16; i++)
        palette_24bit[i] = 0xffffffff; /* force processing */
    cli_render_resetpal();

    /* Start rendering thread. */
    fifo8_create(&render_data.sideband, 0x1000);
    render_data.wake_render_thread = thread_create_event();
    render_data.render_complete    = thread_create_event();
    render_data.thread             = thread_create(cli_render_process, NULL);
}

void
cli_render_close(void)
{
    /* Wait for the rendering thread to finish. */
    thread_wait_event(render_data.render_complete, -1);
    thread_set_event(render_data.render_complete); /* to avoid deadlocks just in case */

    /* Restore terminal state. */
    render_data.block = 2;
    cli_render_monitorenter();

    /* Clean up. There shouldn't be any race conditions with
       the blit thread, as this is called after video_close. */
    if (render_data.blit_lines)
        free(render_data.blit_lines);
    if (render_data.blit_fb)
        free(render_data.blit_fb);
    if (sixel_colors)
        free(sixel_colors);
    if (libsixel_handle) {
        if (libsixel_output)
            sixel_output_destroy(libsixel_output);
        dynld_close(libsixel_handle);
    }

    /* Reset terminal and switch back to xterm's Main Screen Buffer. */
    fputs("\033[0m\033[999H\033[?25h\033[?1049l", CLI_RENDER_OUTPUT);
}
