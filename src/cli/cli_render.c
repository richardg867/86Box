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
#    include <errno.h>
#    include <fcntl.h>
#    include <poll.h>
#    include <unistd.h>
#endif
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/cli.h>
#include <86box/cp437.h>
#include <86box/fifo8.h>
#include <86box/path.h>
#include <86box/plat.h>
#include <86box/plat_dynld.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/video.h>

/* Append a string literal. */
#define APPEND(s)                   \
    do {                            \
        memcpy(p, s, sizeof(s) - 1); \
        p += sizeof(s) - 1;         \
    } while (0)

#define APPEND_SGR()     \
    if (!sgr_started) {  \
        sgr_started = 1; \
        APPEND("\033["); \
    } else {             \
        *p++ = ';';      \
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

#define CLI_RENDER_FRAME_MS   16   /* minimum time between text updates */
#define CLI_RENDER_POLL_MS    100  /* maximum time to look for postponed updates and terminal resizes */
#define CLI_RENDER_PALETTE_MS 100  /* minimum time between palette updates */
#define CLI_RENDER_GFX_MS     1000 /* minimum time between images */
#define CLI_RENDER_QUIT_MS    500  /* maximum time to wait for a stalled terminal on exit */

typedef struct {
    uint16_t framebuffer[CLI_RENDER_FB_SIZE]; /* characters and attributes last sent by the video card */
    int      columns;                         /* 0 if this line is not in use */
    uint8_t  do_blink, update;
} cli_render_shared_line_t;

typedef struct {
    uint16_t framebuffer[CLI_RENDER_FB_SIZE]; /* characters and attributes to be rendered */
    uint16_t rendered[CLI_RENDER_FB_SIZE];    /* characters and attributes currently on the terminal */
    uint8_t  invalidate, do_blink, drawn;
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

/* Unicode code points for the code page 437 characters which are also control codes. */
static const uint16_t cp437_control[] = {
    /* 00 */ 0x0020, 0x263a, 0x263b, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022, 0x25d8, 0x25cb, 0x25d9, 0x2642, 0x2640, 0x266a, 0x266b, 0x263c,
    /* 10 */ 0x25ba, 0x25c4, 0x2195, 0x203c, 0x00b6, 0x00a7, 0x25ac, 0x21a8, 0x2191, 0x2193, 0x2192, 0x2190, 0x221f, 0x2194, 0x25b2, 0x25bc
};

/* Lookup table for converting code page 437 to UTF-8, filled in on initialization. */
static char    cp437[256][4];
static uint8_t cp437_len[256];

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

/* State shared with other threads. The emulation thread leaves the latest contents of the
   screen here and never waits for the terminal, while the rendering thread runs at its own
   pace and catches up with those contents. All fields below the lock are protected by it. */
static struct {
    thread_t   *thread;
    event_t    *wake, *parked;
    ATOMIC_UINT palette[16];

    mutex_t *lock;
    uint8_t  block, quit, invalidate;

    uint8_t                  mode, rowcount;
    int                      cursor_x, cursor_y;
    cli_render_shared_line_t lines[CLI_RENDER_MAX_LINES];
    char                     infobox[256];

    Fifo8   sideband;
    wchar_t title[200];
} shared = { .cursor_x = -1, .cursor_y = -1 };

/* Image buffers. The blit thread only writes to the back buffer while an image is
   requested through cli_blit; the rendering thread swaps them once that is done. */
typedef struct {
    uint8_t   *fb;
    png_bytep *lines;
    int        w, h;
} cli_render_image_t;
static cli_render_image_t images[2], *image_front = &images[0], *image_back = &images[1];

/* State private to the rendering thread, or to those blocking it. */
static FILE               *render_output;
#ifdef _WIN32
static HANDLE              render_thread;
#else
static int                 render_fd = -1;
static char               *render_buf;
static size_t              render_buf_len;
#endif
static uint8_t             render_mode = CLI_RENDER_BLANK;
static uint8_t             palette_4bit[16], palette_8bit[16], sixel_color_mask[3];
static int                 cursor_x = -1, cursor_y = -1, cursor_visible = -1, cursor_moved = 1; /* visible: -1 = unknown */
static uint32_t            clear_color, clear_time;
static uint32_t            colors_8bit[256], palette_24bit[16];
static uint32_t            terminal_colors[16]; /* palette as seen by the terminal */
static char                sgr_colors[2][16][24]; /* SGR strings for foreground and background colors */
static uint8_t             sgr_colors_len[2][16];
static int (*sgr_colors_func)(char *p, uint8_t index, uint8_t is_background);

/* Formatting currently active on the terminal. This is kept between lines, and
   always reset at the end of each update. */
static struct {
    uint8_t active; /* set if there's anything to reset */
    uint8_t do_blink, fg, bg, ul, intense, reverse, blink, blackout;
    char    charset;
    int     attr; /* last attribute, or -1 if colors must be set again */
} sgr = { .charset = 'B', .attr = -1 };
static double              sixel_color_factor[3];
static int                 png_size = 0, sixel_color_regs = -1;
static cli_render_png_t   *png_first, *png_current;
static cli_render_sixel_t *sixel_colors;
static cli_render_line_t   lines[CLI_RENDER_MAX_LINES];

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

static void
cli_render_flush(void)
{
    fflush(render_output);

#ifndef _WIN32
    /* Write the buffered output to the terminal. */
    static int  wait = 0; /* kept across calls, so that we only wait once on exit */
    const char *p    = render_buf;
    size_t      len  = render_buf_len;
    while (len) {
        ssize_t written = write(render_fd, p, len);
        if (written > 0) {
            p += written;
            len -= written;
            wait = 0;
        } else if ((written < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK))) {
            /* The terminal is not keeping up. Wait for it, unless we're exiting. */
            thread_wait_mutex(shared.lock);
            int quit = shared.quit;
            thread_release_mutex(shared.lock);
            if (quit && (wait >= CLI_RENDER_QUIT_MS))
                break;

            struct pollfd pfd = { .fd = render_fd, .events = POLLOUT };
            if ((poll(&pfd, 1, 50) != 0) && !(pfd.revents & POLLOUT))
                plat_delay_ms(50);
            if (quit)
                wait += 50;
        } else if ((written == 0) || (errno != EINTR)) {
            /* The terminal is gone. */
            break;
        }
    }

    /* Start over with an empty buffer. */
    fseek(render_output, 0, SEEK_SET);
    render_buf_len = 0;
#endif
}

static void
cli_render_forgetlines(void)
{
    /* The lock must be held. */
    for (int i = 0; i < CLI_RENDER_MAX_LINES; i++) {
        if (shared.lines[i].columns) {
            shared.lines[i].columns = 0;
            shared.lines[i].update  = 1;
        }
    }
}

static int
cli_render_setmode(uint8_t mode)
{
    /* The lock must be held. */
    if (shared.mode == mode)
        return 0;

    shared.mode       = mode;
    shared.infobox[0] = '\0';
    shared.cursor_x = shared.cursor_y = -1;
    cli_render_forgetlines();
    return 1;
}

void
cli_render_blank(monitor_t *monitor)
{
    if (monitor != cli_render_monitor)
        return;

    thread_wait_mutex(shared.lock);
    int changed = cli_render_setmode(CLI_RENDER_BLANK);
    thread_release_mutex(shared.lock);

    if (changed)
        thread_set_event(shared.wake);
}

void
cli_render_gfx(monitor_t *monitor, const char *str)
{
    if (monitor != cli_render_monitor)
        return;

    /* Render infobox if this terminal does not support graphics. */
    if (!cli_term.gfx_level) {
        cli_render_gfx_box(monitor, str);
        return;
    }

    /* Request the first image right away, as this display may not change again.
       The rendering thread will request any further images. */
    thread_wait_mutex(shared.lock);
    int changed = cli_render_setmode(CLI_RENDER_GFX);
    if (changed && (ATOMIC_LOAD(cli_blit) == CLI_BLIT_OFF))
        ATOMIC_STORE(cli_blit, CLI_BLIT_REQUEST);
    thread_release_mutex(shared.lock);

    if (changed)
        thread_set_event(shared.wake);
}

static void
cli_render_copyimage(cli_render_image_t *image, bitmap_t *bitmap, int x, int y, int w, int h)
{
    /* Don't overflow the image rendering buffer. */
    if (w >= CLI_RENDER_GFXBUF_W)
        w = CLI_RENDER_GFXBUF_W;
    if (h >= CLI_RENDER_GFXBUF_H)
        h = CLI_RENDER_GFXBUF_H;

    /* Allocate image rendering buffer and line pointer array if required. */
    if (!image->fb)
        image->fb = malloc(CLI_RENDER_GFXBUF_W * CLI_RENDER_GFXBUF_H * 3);
    if (!image->lines)
        image->lines = malloc(sizeof(png_bytep) * CLI_RENDER_GFXBUF_H);

    /* Blit lines to the image rendering buffer. */
    uint8_t  *p = image->fb;
    uint32_t *q, temp;
    for (int dy = 0; dy < h; dy++) {
        /* Update line pointer array. */
        image->lines[dy] = p;

        /* Blit line. */
        q = &bitmap->line[y++][x];
        for (int dx = 0; dx < w; dx++) {
            temp = *q++;
            *p++ = (temp >> 16) & 0xff;
            *p++ = (temp >> 8) & 0xff;
            *p++ = temp & 0xff;
        }
    }

    image->w = w;
    image->h = h;
}

void
cli_render_gfx_blit(bitmap_t *bitmap, int x, int y, int w, int h)
{
    cli_render_copyimage(image_back, bitmap, x, y, w, h);

    /* Hand the image over to the rendering thread. */
    thread_wait_mutex(shared.lock);
    ATOMIC_STORE(cli_blit, CLI_BLIT_READY);
    thread_release_mutex(shared.lock);
    thread_set_event(shared.wake);
}

void
cli_render_gfx_box(monitor_t *monitor, const char *str)
{
    if (monitor != cli_render_monitor)
        return;

    thread_wait_mutex(shared.lock);
    int changed = cli_render_setmode(CLI_RENDER_BLANK);
    if (strncmp(shared.infobox, str, sizeof(shared.infobox) - 1)) {
        strncpy(shared.infobox, str, sizeof(shared.infobox) - 1);
        changed = 1;
    }
    thread_release_mutex(shared.lock);

    if (changed)
        thread_set_event(shared.wake);
}

static void
cli_render_text(uint8_t mode, uint8_t y, uint8_t rowcount,
                int xlimit, int xinc,
                const uint8_t *fb, uint32_t fb_base, uint32_t fb_mask, uint8_t fb_step,
                uint8_t do_render, uint8_t do_blink,
                uint32_t ca, uint8_t con)
{
    thread_wait_mutex(shared.lock);
    int changed = cli_render_setmode(mode);

    /* The text line count changes along with the character height. Forget about the existing
       lines, so that none beyond the new limits are left behind. This is only done at the
       top, as the character height may change halfway through the screen. */
    if ((y == 0) && (rowcount != shared.rowcount)) {
        shared.rowcount = rowcount;
        cli_render_forgetlines();
        changed = 1;
    }

    if (y < CLI_RENDER_MAX_LINES) {
        cli_render_shared_line_t *line = &shared.lines[y];

        /* The cursor stays where it is if it's enabled and not on this line. */
        int new_cx = con ? shared.cursor_x : -1;
        int new_cy = con ? shared.cursor_y : -1;

        /* Copy characters and attributes while looking for the cursor position. */
        int columns = 0;
        int update  = 0;
        for (int i = 0; (i < xlimit) && (columns < CLI_RENDER_FB_SIZE); i += xinc) {
            uint16_t chr_attr = do_render ? AS_U16(fb[(fb_base << 1) & fb_mask]) : 0;
            if (chr_attr != line->framebuffer[columns]) {
                line->framebuffer[columns] = chr_attr;
                update                     = 1;
            }

            if (con && (fb_base == ca)) {
                new_cx = columns;
                new_cy = y;
            }

            columns++;
            fb_base += fb_step;
        }

        if (update || (columns != line->columns) || (do_blink != line->do_blink)) {
            line->columns  = columns;
            line->do_blink = do_blink;
            line->update   = 1;
            changed        = 1;
        }

        if ((new_cx != shared.cursor_x) || (new_cy != shared.cursor_y)) {
            shared.cursor_x = new_cx;
            shared.cursor_y = new_cy;
            changed         = 1;
        }
    }

    thread_release_mutex(shared.lock);

    if (changed)
        thread_set_event(shared.wake);
}

void
cli_render_cga(monitor_t *monitor, uint8_t y, uint8_t rowcount,
               int xlimit, int xinc,
               const uint8_t *fb, uint32_t fb_base, uint32_t fb_mask, uint8_t fb_step,
               uint8_t do_render, uint8_t do_blink,
               uint32_t ca, uint8_t con)
{
    if (monitor != cli_render_monitor)
        return;

    cli_render_text(CLI_RENDER_CGA, y, rowcount, xlimit, xinc, fb, fb_base, fb_mask, fb_step,
                    do_render, do_blink, ca, con);
}

void
cli_render_mda(monitor_t *monitor, uint8_t y, uint8_t rowcount, int xlimit,
               const uint8_t *fb, uint16_t fb_base, uint32_t fb_mask,
               uint8_t do_render, uint8_t do_blink,
               uint16_t ca, uint8_t con)
{
    if ((monitor != cli_render_monitor) || (xlimit <= 0))
        return;

    cli_render_text(CLI_RENDER_MDA, y, rowcount, xlimit, 1, fb, fb_base, fb_mask, 1,
                    do_render, do_blink, ca, con);
}

void
cli_render_write(char *s)
{
    uint32_t len = strlen(s);

    thread_wait_mutex(shared.lock);
    if (len <= fifo8_num_free(&shared.sideband))
        fifo8_push_all(&shared.sideband, (uint8_t *) s, len);
    thread_release_mutex(shared.lock);

    thread_set_event(shared.wake);
}

void
cli_render_write_title(wchar_t *s)
{
    int len = wcslen(s);
    len     = MIN(len, sizeof_w(shared.title) - 1);

    thread_wait_mutex(shared.lock);
    wcsncpy(shared.title, s, len);
    shared.title[len] = '\0';
    thread_release_mutex(shared.lock);

    thread_set_event(shared.wake);
}

static void
cli_render_restoreterm(void)
{
    /* Set up terminal. */
    fprintf(render_output,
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
    cli_render_flush();
}

void
cli_render_monitorenter(void)
{
    /* Block any further rendering, and wait for the rendering thread to stop using the terminal. */
    thread_wait_mutex(shared.lock);
    thread_reset_event(shared.parked);
    shared.block = 1;
    thread_release_mutex(shared.lock);
    thread_set_event(shared.wake);
    thread_wait_event(shared.parked, -1);

    cli_render_restoreterm();
}

void
cli_render_monitorexit(void)
{
    /* Clear kitty keyboard protocol flags as we'll be querying them again. */
    cli_term.kitty_input = 0;

    /* Set up terminal. */
    fprintf(render_output,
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
    cli_render_flush();

    /* Resume rendering, starting with the entire screen. */
    thread_wait_mutex(shared.lock);
    shared.block      = 0;
    shared.invalidate = 1;
    thread_release_mutex(shared.lock);
    thread_set_event(shared.wake);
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
    cli_render_updatescreen();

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

    /* The rendering thread will look for the closest match. */
    color &= 0xffffff;
    if (ATOMIC_LOAD(shared.palette[index]) == color)
        return;
    ATOMIC_STORE(shared.palette[index], color);
    thread_set_event(shared.wake);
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

static int
cli_render_updatepalette(void)
{
    int changed = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t color = ATOMIC_LOAD(shared.palette[i]);
        if (color == palette_24bit[i])
            continue;

        /* Look for the closest match. */
        palette_24bit[i] = color;
        changed          = 1;
        cli_render_findclosest(color, &palette_4bit[i], &palette_8bit[i]);
        cli_render_log("CLI Render: Palette %d %06X = %d/%d\n", i, color, palette_4bit[i], palette_8bit[i]);
    }

    /* The color level may be changed by the input thread at any time. */
    int (*func)(char *p, uint8_t index, uint8_t is_background) = cli_term.setcolor;
    int new_func = sgr_colors_func != func;
    if (!changed && !new_func)
        return 0;
    sgr_colors_func = func;

    /* Generate SGR strings for all colors. */
    for (int i = 0; i < 16; i++) {
        terminal_colors[i]   = cli_render_getcolor(i);
        sgr_colors_len[0][i] = sgr_colors_func(sgr_colors[0][i], i, 0);
        sgr_colors_len[1][i] = sgr_colors_func(sgr_colors[1][i], i, 1);
    }

    /* Everything must be rendered again if the color level has changed. */
    return new_func;
}

static char *
cli_render_appendcolor(char *p, uint8_t index, uint8_t is_background)
{
    memcpy(p, sgr_colors[is_background][index], sizeof(sgr_colors[0][0]));
    return p + sgr_colors_len[is_background][index];
}

static char *
cli_render_appendnumber(char *p, unsigned int number)
{
    if (number >= 100)
        *p++ = '0' + ((number / 100) % 10);
    if (number >= 10)
        *p++ = '0' + ((number / 10) % 10);
    *p++ = '0' + (number % 10);
    return p;
}

static char *
cli_render_clearbg(char *p)
{
    /* Use the black color for this terminal if applicable. */
    APPEND("\033[0");
    if (render_mode >= CLI_RENDER_CGA) {
        *p++ = ';';
        p    = cli_render_appendcolor(p, 0, 1);
    }
    *p++ = 'm';
    *p   = '\0';
    return p;
}

static char *
cli_render_clearsgr(char *p)
{
    /* Same as clearbg, but keep track of the formatting being reset. */
    sgr.active = 1;
    sgr.attr   = -1;
    sgr.ul = sgr.intense = sgr.reverse = sgr.blink = sgr.blackout = 0;
    return cli_render_clearbg(p);
}

static int
cli_render_isblank(const cli_render_line_t *line, int x)
{
    /* Check if this character has nothing other than a black background. */
    uint8_t chr  = line->framebuffer[x] & 0xff;
    uint8_t attr = line->framebuffer[x] >> 8;
    int     none = !chr || (chr == 0x20) || (chr == 0xff);
    if (render_mode == CLI_RENDER_MDA)
        return !(attr & 0x77) || (none && ((attr & 0x77) != 0x70) && ((attr & 0x07) != 1));
    else
        return none && !cga_ansi_palette[(attr >> 4) & (line->do_blink ? 7 : 15)];
}

static void
cli_render_updateline(int y)
{
    char  buf[CLI_RENDER_ANSIBUF_SIZE];
    char *p = buf;

    /* Don't render lines which are empty or beyond the terminal's limit. */
    cli_render_line_t *line = &lines[y];
    if (y >= cli_term.size_y)
        return;
    if (!line->columns) {
        /* Clear this line if it's no longer in use. */
        if (line->drawn) {
            line->drawn = 0;
            p += sprintf(p, "\033[%dH", y + 1);
            p = cli_render_clearsgr(p);
            APPEND("\033[K");
            fwrite(buf, 1, p - buf, render_output);
            cursor_moved = 1;
        }
        line->invalidate = 1;
        return;
    }
    int     columns = MIN(line->columns, cli_term.size_x);
    int     full    = line->invalidate;
    uint8_t mda     = render_mode == CLI_RENDER_MDA;

    /* Stop here if there is nothing to do. */
    if (!full && !memcmp(line->framebuffer, line->rendered, columns * sizeof(line->framebuffer[0])) && (mda || !memcmp(line->palette, terminal_colors, sizeof(line->palette))))
        return;

    /* Look for palette changes, which affect existing characters using those colors. These are
       rate limited to not flood the terminal on palette fades. If characters are rendered with
       new colors before then, invalidate those colors so that they are looked at again later. */
    uint32_t now              = plat_get_ticks();
    int      update_palette   = full || ((now - line->palette_time) >= CLI_RENDER_PALETTE_MS);
    uint16_t changed_colors   = 0;
    uint16_t postponed_colors = 0;
    for (int i = 0; !mda && (i < 16); i++) {
        uint32_t color = terminal_colors[i];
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
    line->drawn      = 1;

    /* Set colors again if the attributes have a different meaning on this line. */
    if (line->do_blink != sgr.do_blink) {
        sgr.do_blink = line->do_blink;
        sgr.attr     = -1;
    }

    /* Determine where the blank characters at the end of this line start. */
    int blank = columns;
    while ((blank > 0) && cli_render_isblank(line, blank - 1))
        blank--;

    uint8_t sgr_started = 0;
    int     clear       = full && (columns < cli_term.size_x);
    int     cx          = -1;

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
        /* Output what we have so far if the buffer is almost full. */
        if ((p - buf) > (sizeof(buf) - 256)) {
            fwrite(buf, 1, p - buf, render_output);
            p = buf;
        }

        /* Move to this character if required. */
        if (cx < 0) {
            APPEND("\033[");
            p = cli_render_appendnumber(p, y + 1);
            if (x > 0) {
                *p++ = ';';
                p    = cli_render_appendnumber(p, x + 1);
            }
            *p++ = 'H';
            if (mda && (sgr.attr < 0))
                p = cli_render_clearsgr(p);
        } else if (cx != x) {
            int distance = x - cx;
            int move_len = (distance == 1) ? 3 : ((distance >= 100) ? 6 : ((distance >= 10) ? 5 : 4));

            /* Print the unchanged characters in between again if that takes up no more
               bandwidth than moving over them, and requires no formatting changes. */
            char *start = p;
            for (int i = cx; i < x; i++) {
                uint8_t chr     = (mda && !(line->framebuffer[i] & 0x7700)) ? 0 : (line->framebuffer[i] & 0xff);
                int     chr_len = cli_term.can_utf8 ? cp437_len[chr] : 1;
                if (((p - start + chr_len) > move_len) || ((line->framebuffer[i] >> 8) != sgr.attr) || (!cli_term.can_utf8 && (cp437_fallback[chr][0] != sgr.charset))) {
                    /* Move instead. */
                    p = start;
                    APPEND("\033[");
                    if (distance > 1)
                        p = cli_render_appendnumber(p, distance);
                    *p++ = 'C';
                    break;
                }
                memcpy(p, cli_term.can_utf8 ? cp437[chr] : &cp437_fallback[chr][1], chr_len);
                p += chr_len;
            }
        }
        cx = x + 1;

        /* Clear the rest of the line if it's blank, and that takes up less bandwidth than spaces. */
        if (x >= blank) {
            int has_black = (sgr.attr >= 0) && (mda || !sgr.bg) && !sgr.ul && !sgr.reverse && !sgr.blink;
            int spaces    = 0;
            for (int i = x; i < columns; i++)
                spaces += full || (line->framebuffer[i] != line->rendered[i]);
            if (clear || (spaces > (has_black ? 3 : 16))) {
                if (!has_black)
                    p = cli_render_clearsgr(p);
                APPEND("\033[K");
                memcpy(&line->rendered[x], &line->framebuffer[x], (columns - x) * sizeof(line->rendered[0]));
                clear = 0;
                break;
            }
        }

        line->rendered[x] = chr_attr;

        /* Set formatting if it's different from the last character's. */
        uint8_t chr  = chr_attr & 0xff;
        uint8_t attr = chr_attr >> 8;
        if (!mda && (attr != sgr.attr)) {
            /* If blinking is enabled, use the top bit for that instead of bright background. */
            uint8_t sgr_fg    = cga_ansi_palette[attr & 15];
            uint8_t sgr_bg    = cga_ansi_palette[(attr >> 4) & (line->do_blink ? 7 : 15)];
            uint8_t sgr_blink = line->do_blink && (attr & 0x80);

            /* Set foreground color. */
            if ((sgr.attr < 0) || (sgr_fg != sgr.fg)) {
                APPEND_SGR();
                p = cli_render_appendcolor(p, sgr_fg, 0);
                sgr.fg = sgr_fg;
            }

            /* Set background color. */
            if ((sgr.attr < 0) || (sgr_bg != sgr.bg)) {
                APPEND_SGR();
                p = cli_render_appendcolor(p, sgr_bg, 1);
                sgr.bg = sgr_bg;
            }

            /* Set blink. */
            if (sgr_blink != sgr.blink) {
                APPEND_SGR();
                if (!sgr_blink)
                    APPEND("25");
                else
                    *p++ = (cli_term.ctl_level & TERM_CTL_RAPIDBLINK) ? '6' : '5';
                sgr.blink = sgr_blink;
            }
        } else if (mda) {
            uint8_t attr77 = attr & 0x77;
            if (!attr77) {
                /* Create a blank space by discarding all attributes then printing a space. */
                if (!sgr.blackout && (sgr.ul || sgr.intense || sgr.reverse || sgr.blink)) {
                    APPEND_SGR();
                    APPEND("0;");
                    p      = cli_render_appendcolor(p, 0, 1);
                    sgr.ul = sgr.intense = sgr.reverse = sgr.blink = 0;
                }
                sgr.blackout = 1;
                chr          = 0;
            } else {
                sgr.blackout = 0;

                /* Set reverse. */
                uint8_t sgr_reverse = (attr77 == 0x70);
                if (sgr_reverse != sgr.reverse) {
                    APPEND_SGR();
                    if (sgr_reverse)
                        APPEND("7");
                    else
                        APPEND("27");
                    sgr.reverse = sgr_reverse;
                }

                /* Set underline. Cannot co-exist with reverse. */
                uint8_t sgr_ul = ((attr & 0x07) == 1) && !sgr_reverse;
                if (sgr_ul != sgr.ul) {
                    APPEND_SGR();
                    if (sgr_ul)
                        APPEND("4");
                    else
                        APPEND("24");
                    sgr.ul = sgr_ul;
                }

                /* Set blink, if enabled. */
                uint8_t sgr_blink = (attr & 0x80) && line->do_blink;
                if (sgr_blink != sgr.blink) {
                    APPEND_SGR();
                    if (!sgr_blink)
                        APPEND("25");
                    else
                        *p++ = (cli_term.ctl_level & TERM_CTL_RAPIDBLINK) ? '6' : '5';
                    sgr.blink = sgr_blink;
                }

                /* Set intense. Cannot co-exist with both reverse and blink simultaneously. */
                uint8_t sgr_int = (attr & 0x08) && !(sgr_reverse && sgr_blink);
                if (sgr_int != sgr.intense) {
                    APPEND_SGR();
                    if (sgr_int)
                        APPEND("1");
                    else
                        APPEND("22");
                    sgr.intense = sgr_int;
                }
            }
        }
        sgr.attr = attr;

        /* Finish any SGRs we may have started. */
        if (sgr_started) {
            sgr_started = 0;
            *p++        = 'm';
        }

        /* Add character. */
        if (cli_term.can_utf8) {
            memcpy(p, cp437[chr], sizeof(cp437[0]));
            p += cp437_len[chr];
        } else {
            /* Switch charsets if required. */
            if (sgr.charset != cp437_fallback[chr][0]) {
                sgr.charset = cp437_fallback[chr][0];
                APPEND("\033(");
                *p++ = sgr.charset;
            }
            *p++ = cp437_fallback[chr][1];
        }
    }

    /* Stop if nothing was rendered. */
    if (cx < 0)
        return;
    for (int i = 0; i < 16; i++) {
        if (postponed_colors & (1 << i))
            line->palette[i] = 0xffffffff;
    }

    /* Clear any leftovers from a wider line. */
    if (clear) {
        p = cli_render_clearsgr(p);
        APPEND("\033[K");
    }

    /* Output rendered line. */
    sgr.active = 1;
    fwrite(buf, 1, p - buf, render_output);

    /* The cursor must be moved back to its place. */
    cursor_moved = 1;
}

static void
cli_render_scrolltext(void)
{
    /* Look at the lines which can be scrolled. Those must have the same column count
       and blink mode, as their contents would have to be rendered again otherwise. */
    int rows    = 0;
    int columns = MIN(lines[0].columns, cli_term.size_x);
    int size    = columns * sizeof(lines[0].framebuffer[0]);
    int changed = 0;
    int line_changed[CLI_RENDER_MAX_LINES]; /* number of changed characters */
    while ((rows < CLI_RENDER_MAX_LINES) && (rows < cli_term.size_y)) {
        cli_render_line_t *line = &lines[rows];
        if (!line->columns || line->invalidate || (line->columns != lines[0].columns) || (line->do_blink != lines[0].do_blink))
            break;
        line_changed[rows] = 0;
        if (memcmp(line->framebuffer, line->rendered, size)) {
            for (int x = 0; x < columns; x++)
                line_changed[rows] += line->framebuffer[x] != line->rendered[x];
            changed++;
        }
        rows++;
    }

    /* Scrolling is not worth it if few lines have changed. */
    if ((changed < 3) || (cli_term.ctl_level & TERM_CTL_NOSCROLL))
        return;

    /* Find the distance and region which save the most characters from being rendered. A positive
       distance moves lines up; a negative one moves them down. The savings must make up for the
       bandwidth taken by scrolling itself. */
    int best_saved    = 32;
    int best_distance = 0;
    int best_top      = 0;
    int best_bottom   = 0;
    for (int distance = 1 - rows; distance < rows; distance++) {
        if (!distance)
            continue;

        int last  = rows - MAX(distance, 0);
        int first = MAX(-distance, 0);
        int start = first;
        int saved = 0;
        for (int y = first; y <= last; y++) {
            if ((y < last) && !memcmp(lines[y].framebuffer, lines[y + distance].rendered, size)) {
                saved += line_changed[y];
                continue;
            }

            /* Lines revealed by scrolling must be rendered in full. */
            int top    = (distance > 0) ? start : (start + distance);
            int bottom = (distance > 0) ? (y + distance) : y;
            if (y > start) {
                for (int i = (distance > 0) ? y : top; i < ((distance > 0) ? bottom : start); i++)
                    saved -= columns - line_changed[i];
                if (saved > best_saved) {
                    best_saved    = saved;
                    best_distance = distance;
                    best_top      = top;
                    best_bottom   = bottom;
                }
            }
            start = y + 1;
            saved = 0;
        }
    }
    if (!best_distance)
        return;

    /* Set region, move cursor to its bottom or top line, scroll, and reset region. */
    char  buf[256];
    char *p = buf;
    APPEND("\033[");
    p    = cli_render_appendnumber(p, best_top + 1);
    *p++ = ';';
    p    = cli_render_appendnumber(p, best_bottom);
    APPEND("r\033[");
    p    = cli_render_appendnumber(p, (best_distance > 0) ? best_bottom : (best_top + 1));
    *p++ = 'H';
    p    = cli_render_clearsgr(p);
    for (int i = 0; i < abs(best_distance); i++) {
        if (best_distance > 0)
            *p++ = '\n';
        else
            APPEND("\033M");
    }
    APPEND("\033[r");
    fwrite(buf, 1, p - buf, render_output);
    cursor_moved = 1;

    /* Move what is on the terminal accordingly. */
    int step = (best_distance > 0) ? 1 : -1;
    for (int y = (best_distance > 0) ? best_top : (best_bottom - 1); (y >= best_top) && (y < best_bottom); y += step) {
        int source = y + best_distance;
        if ((source >= best_top) && (source < best_bottom)) {
            memcpy(lines[y].rendered, lines[source].rendered, size);
            memcpy(lines[y].palette, lines[source].palette, sizeof(lines[y].palette));
            lines[y].palette_time = lines[source].palette_time;
        } else {
            /* This line was revealed by scrolling. */
            lines[y].invalidate = 1;
        }
    }
}

static void
cli_render_updatetext(void)
{
    cli_render_scrolltext();

    for (int i = 0; i < CLI_RENDER_MAX_LINES; i++)
        cli_render_updateline(i);

    /* Reset formatting, and go back to the ASCII charset if we switched out of it. */
    if (sgr.active) {
        fputs((sgr.charset != 'B') ? "\033(B\033[0m" : "\033[0m", render_output);
        sgr.active = sgr.fg = sgr.bg = sgr.ul = sgr.intense = sgr.reverse = sgr.blink = sgr.blackout = 0;
        sgr.charset = 'B';
        sgr.attr    = -1;
    }
}

static void
cli_render_updatecursor(void)
{
    /* The cursor is hidden if it's disabled or beyond the terminal's limit. */
    int visible = (cursor_x >= 0) && (cursor_y >= 0) && (cursor_x < cli_term.size_x) && (cursor_y < cli_term.size_y);
    if (visible && (cursor_moved || (cursor_visible != 1)))
        fprintf(render_output, "\033[%d;%dH", cursor_y + 1, cursor_x + 1);
    if (visible != cursor_visible)
        fputs(visible ? "\033[?25h" : "\033[?25l", render_output);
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
    fprintf(render_output, "\033[0m\033[1H\033[30;47m%s%s", box_start, cli_term.can_utf8 ? cp437[0xc9] : "\x6C");
    for (int i = 0; i < w; i++)
        fputs(cli_term.can_utf8 ? cp437[0xcd] : "\x71", render_output);
    fprintf(render_output, "%s%s", cli_term.can_utf8 ? cp437[0xbb] : "\x6B", box_end);

    /* Render middle line. */
    const char *side = cli_term.can_utf8 ? cp437[0xba] : "\x78";
    fprintf(render_output, "\033[2H%s%s%s%s%s%s%s", box_start, side, box_end, text, box_start, side, box_end);

    /* Render bottom line. */
    fprintf(render_output, "\033[3H%s%s", box_start, cli_term.can_utf8 ? cp437[0xc8] : "\x6D");
    for (int i = 0; i < w; i++)
        fputs(cli_term.can_utf8 ? cp437[0xcd] : "\x71", render_output);
    fprintf(render_output, "%s%s\033[0m", cli_term.can_utf8 ? cp437[0xbc] : "\x6A", box_end);
}

static void
cli_render_clearscreen(void)
{
    char buf[256];
    strcpy(cli_render_clearbg(buf), "\033[2J\033[0m");
    fputs(buf, render_output);

    clear_color = terminal_colors[0];
    clear_time  = plat_get_ticks();

    for (int i = 0; i < CLI_RENDER_MAX_LINES; i++) {
        lines[i].invalidate = 1;
        lines[i].drawn      = 0;
    }
}

void
cli_render_updatescreen(void)
{
    /* Clear and re-render the entire screen. */
    thread_wait_mutex(shared.lock);
    shared.invalidate = 1;
    thread_release_mutex(shared.lock);
    thread_set_event(shared.wake);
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
            fputs(output_buf, render_output);
            p = output_buf;
        }
        len -= 3;
        buf += 3;
    }
    *p = '\0';
    fputs(output_buf, render_output);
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
    fputs("\033P7;0q", render_output);

    /* Render each sixel row, which corresponds to 6 pixel rows. */
    for (int y = 0; (y < sy) && (y < (CLI_RENDER_GFXBUF_H - 6)); y += 6) {
        /* Go through columns on this sixel row, building the sixmap for each color. */
        for (i = 1; (i < (1 << 6)) && (p < &fb[sx * sy * 3]); i <<= 1) {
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
                            color = ((54 * (uint32_t) p[0]) + (183 * (uint32_t) p[1]) + (18 * (uint32_t) p[2])) / 255;
                        else
                            color = ((uint32_t) p[2] + (uint32_t) p[1] + (uint32_t) p[0]) / 3;
                    } else
                        color = ((76 * (uint32_t) p[0]) + (150 * (uint32_t) p[1]) + (29 * (uint32_t) p[2])) / 255;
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
            fprintf(render_output, "#%d", j);
            if (UNLIKELY(!(color_entry->rgb & SIXEL_COLOR_SET))) {
                /* Set color register if it wasn't already set. */
                color_entry->rgb |= SIXEL_COLOR_SET;
                fprintf(render_output, ";2;%d;%d;%d",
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
                            fputc(63 + prev_ch, render_output);
                    } else {
                        fprintf(render_output, "!%d%c", i, 63 + prev_ch);
                    }
                    i       = 0;
                    prev_ch = ch;
                }
                i++;
            }
            if (i < 4) {
                while (i--)
                    fputc(63 + prev_ch, render_output);
            } else {
                fprintf(render_output, "!%d%c", i, 63 + prev_ch);
            }

            /* Rewind this sixel row. */
            fputc('$', render_output);

            /* Reset color state for the next sixel row. */
            color_entry->rgb &= ~SIXEL_COLOR_RENDER;
            memset(color_entry->sixmap, 0, sizeof(color_entry->sixmap));
        }

        /* Move on to the next sixel row. */
        if ((y + 6) < sy)
            fputc('-', render_output);
    }

    /* Finish sixel output. */
    fputs("\033\\", render_output);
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
                fputs("\033]1337;File=name=", render_output);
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
                fprintf(render_output, ";size=%ld:", ftell(f));
                fseek(f, 0, SEEK_SET);

                /* Output image. */
                while ((read = fread(&buf, 1, sizeof(buf), f)))
                    cli_render_process_base64(buf, read);

                /* Output terminator. */
                fputc('\a', render_output);
            } else if (cli_term.gfx_level & TERM_GFX_PNG_KITTY) {
                /* Output image in chunks of up to 4096
                   base64-encoded bytes (3072 real bytes). */
                int i = 1;
                while ((read = fread(&buf, 1, sizeof(buf), f))) {
                    /* Output header. */
                    fputs("\033_G", render_output);
                    if (i) {
                        i = 0;
                        fputs("a=T,f=100,q=1,", render_output);
                    }
                    fprintf(render_output, "m=%d;", !feof(f));

                    /* Output chunk data as base64. */
                    cli_render_process_base64(buf, read);

                    /* Output terminator. */
                    fputs("\033\\", render_output);
                }

                fputc('\n', render_output);
            }

            /* Finish and flush output. */
            cli_render_flush();

            fclose(f);
        }
    } else if (cli_term.gfx_level & TERM_GFX_SIXEL) {
        /* Prepare a blit bitmap with the screenshot's screen data. */
        bitmap_t bitmap = { .w = w, .h = h, .dat = buf };
        for (int dy = 0; dy < h; dy++)
            bitmap.line[dy] = &buf[((start_y + dy) * row_len) + start_x];

        /* Render the bitmap as sixels. */
        cli_render_image_t image = { 0 };
        cli_render_copyimage(&image, &bitmap, 0, 0, w, h);
        cli_render_process_sixel(image.fb, image.w, image.h);
        cli_render_flush();
        free(image.lines);
        free(image.fb);
    }
}

static void
cli_render_process_image(void)
{
    char buf[256];

    /* Reset formatting and move cursor to top left corner. */
    sprintf(cli_render_clearbg(buf), "\033[1H");
    fputs(buf, render_output);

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
        png_set_IHDR(png_ptr, info_ptr, image_front->w, image_front->h,
                     8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                     PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
        png_write_info(png_ptr, info_ptr);
        png_write_image(png_ptr, image_front->lines);
        png_write_end(png_ptr, NULL);

        /* Output PNG from data buffer according to the terminal's capabilities. */
        if (cli_term.gfx_level & TERM_GFX_PNG) {
            /* Output header. */
            fprintf(render_output, "\033]1337;File=name=aS5wbmc=;size=%d:", png_size); /* i.png */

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
            fputc('\a', render_output);
        } else if (cli_term.gfx_level & TERM_GFX_PNG_KITTY) {
            /* Output image in chunks of up to 4096
               base64-encoded bytes (3072 real bytes). */
            int first = 1;
            while (png_first) {
                /* Output header. */
                fputs("\033_G", render_output);
                if (first) {
                    first = 0;
                    fputs("a=T,f=100,q=1,", render_output);
                }
                fprintf(render_output, "m=%d;", !!png_first->next);

                /* Output chunk data as base64. */
                cli_render_process_base64(png_first->buffer, png_first->size);

                /* Output terminator. */
                fputs("\033\\", render_output);

                /* Move on to the next chunk. */
                png_current = png_first;
                png_first   = png_first->next;
                free(png_current);
            }
        }
    } else if (cli_term.gfx_level & TERM_GFX_SIXEL) {
        cli_render_process_sixel(image_front->fb, image_front->w, image_front->h);
    }

    cursor_moved = 1;
}

static void
cli_render_process_title(const wchar_t *title)
{
    char  buf[1024];
    char *p = buf;
    p += sprintf(p, "\033]0;");
    for (int i = 0; title[i]; i++) {
        uint32_t ch = title[i];
        if (cli_term.can_utf8 && (ch >= 0x80)) {
            /* Encode UTF-8. */
            int shift;
            if (ch < 0x800)
                shift = 1;
            else if (ch < 0x10000)
                shift = 2;
            else if (ch < 0x200000)
                shift = 3;
            else
                continue;
            *p++ = ~(0x7f >> shift) | ((ch >> (shift * 6)) & (0x3f >> shift));
            while (shift > 0) {
                shift--;
                *p++ = 0x80 | ((ch >> (shift * 6)) & 0x3f);
            }
        } else if ((ch >= 0x20) && (ch <= 0x7e)) {
            *p++ = ch;
        }
    }
    *p++ = '\a';
    *p   = '\0';
    fputs(buf, render_output);
}

static void
cli_render_process(void *priv)
{
    char       infobox[sizeof(shared.infobox)] = { 0 };
    char       text[sizeof(shared.infobox) + 32];
    char       infobox_text[sizeof(text)] = { 0 };
    uint8_t    sideband[256];
    wchar_t    title[sizeof_w(shared.title)];
    cli_term_t term       = cli_term;
    int        have_image = 0;
    uint32_t   image_time = 0;

#ifdef _WIN32
    /* Get a real handle to this thread for cli_render_close. */
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &render_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
#endif

    while (1) {
        /* Wait for new contents, but not for long, as there may be postponed
           palette updates, images to be requested or a terminal resize. */
        int timeout = thread_wait_event(shared.wake, CLI_RENDER_POLL_MS);
        thread_reset_event(shared.wake);
        cli_term_checkresize();

        /* Take the latest contents. */
        thread_wait_mutex(shared.lock);
        if (shared.quit || shared.block) {
            int quit = shared.quit;
            thread_release_mutex(shared.lock);

            /* The terminal now belongs to whoever is waiting for this,
               so nothing else may be output until rendering resumes. */
            thread_set_event(shared.parked);
            if (quit) {
                /* Restore terminal state, then switch back to xterm's Main Screen Buffer. */
                cli_render_restoreterm();
                fputs("\033[0m\033[999H\033[?25h\033[?1049l", render_output);
                cli_render_flush();
                return;
            }
            continue;
        }

        wcscpy(title, shared.title);
        shared.title[0] = '\0';

        int invalidate    = shared.invalidate;
        shared.invalidate = 0;
        int sideband_len  = fifo8_pop_buf(&shared.sideband, sideband, MIN(sizeof(sideband), fifo8_num_used(&shared.sideband)));
        int sideband_left = fifo8_num_used(&shared.sideband);

        if (shared.mode != render_mode) {
            render_mode     = shared.mode;
            infobox_text[0] = '\0';
            invalidate      = 1;
        }
        strcpy(infobox, shared.infobox);

        if ((cursor_x != shared.cursor_x) || (cursor_y != shared.cursor_y)) {
            cursor_x     = shared.cursor_x;
            cursor_y     = shared.cursor_y;
            cursor_moved = 1;
        }

        for (int i = 0; i < CLI_RENDER_MAX_LINES; i++) {
            cli_render_shared_line_t *src = &shared.lines[i];
            if (!src->update)
                continue;
            src->update = 0;

            /* Render the entire line if the text column count or blink mode have changed. */
            cli_render_line_t *line = &lines[i];
            if ((src->columns != line->columns) || (src->do_blink != line->do_blink))
                line->invalidate = 1;
            line->columns  = src->columns;
            line->do_blink = src->do_blink;
            memcpy(line->framebuffer, src->framebuffer, src->columns * sizeof(line->framebuffer[0]));
        }

        int blit      = ATOMIC_LOAD(cli_blit);
        int new_image = 0;
        if (render_mode != CLI_RENDER_GFX) {
            if (blit != CLI_BLIT_OFF)
                ATOMIC_STORE(cli_blit, CLI_BLIT_OFF);
            have_image = 0;
        } else if (blit == CLI_BLIT_READY) {
            /* Take the new image. */
            cli_render_image_t *temp = image_front;
            image_front              = image_back;
            image_back               = temp;
            if (have_image && ((image_front->w != image_back->w) || (image_front->h != image_back->h)))
                invalidate = 1; /* don't leave parts of a larger image behind */
            have_image = new_image = 1;
            ATOMIC_STORE(cli_blit, CLI_BLIT_IDLE);
        } else if ((blit == CLI_BLIT_OFF) || ((blit == CLI_BLIT_IDLE) && ((plat_get_ticks() - image_time) >= CLI_RENDER_GFX_MS))) {
            ATOMIC_STORE(cli_blit, CLI_BLIT_REQUEST);
        }
        thread_release_mutex(shared.lock);

        /* Output any requested title change. */
        if (title[0])
            cli_render_process_title(title);

        /* Output any requested side-band messages, which may print something on the first line. */
        if (sideband_len) {
            fwrite(sideband, 1, sideband_len, render_output);
            lines[0].invalidate = 1;
            cursor_moved        = 1;
            if (sideband_left)
                thread_set_event(shared.wake);
        }

        /* Redraw everything if the terminal's size or capabilities have changed. */
        if ((term.size_x != cli_term.size_x) || (term.size_y != cli_term.size_y) || (term.can_utf8 != cli_term.can_utf8) || (term.color_level != cli_term.color_level) || (term.gfx_level != cli_term.gfx_level))
            invalidate = 1;
        term = cli_term;

        if (cli_render_updatepalette())
            invalidate = 1;

        if (invalidate) {
            fputs("\033[3J", render_output);
            cli_render_clearscreen();
            cursor_visible = -1;
        }

        /* Render according to the current mode. */
        if (render_mode == CLI_RENDER_GFX) {
            if (have_image && (new_image || invalidate)) {
                cli_render_process_image();
                image_time = plat_get_ticks();
            }
        } else if (render_mode == CLI_RENDER_BLANK) {
            /* Render infobox if it has changed. */
            snprintf(text, sizeof(text), infobox, cli_term.size_x, cli_term.size_y);
            if (strcmp(text, infobox_text)) {
                strcpy(infobox_text, text);
                if (!invalidate)
                    cli_render_clearscreen();
                invalidate = 1;
            }
            if (invalidate)
                cli_render_updateinfobox(infobox_text);
        } else {
            /* Clear the screen if the black color has changed, as that is also used outside the text. */
            if ((render_mode == CLI_RENDER_CGA) && (terminal_colors[0] != clear_color) && ((plat_get_ticks() - clear_time) >= CLI_RENDER_PALETTE_MS))
                cli_render_clearscreen();

            cli_render_updatetext();
        }
        cli_render_updatecursor();

        /* Output everything at once, then let more changes come in before the next update. */
        cli_render_flush();
        if (!timeout)
            plat_delay_ms(CLI_RENDER_FRAME_MS);
    }
}

void
cli_render_init(void)
{
    /* Generate the code page 437 to UTF-8 lookup table. */
    for (int i = 0; i < 256; i++) {
        uint32_t ch;
        if (i < 0x20)
            ch = cp437_control[i];
        else if (i == 0x7c)
            ch = 0x00a6; /* broken bar, as seen on IBM fonts */
        else if (i == 0x7f)
            ch = 0x2302; /* house */
        else if (i >= 0x80)
            ch = cp437_unicode[i - 0x80];
        else
            ch = i;

        char *p = cp437[i];
        if (ch >= 0x800) {
            *p++ = 0xe0 | (ch >> 12);
            *p++ = 0x80 | ((ch >> 6) & 0x3f);
            *p++ = 0x80 | (ch & 0x3f);
        } else if (ch >= 0x80) {
            *p++ = 0xc0 | (ch >> 6);
            *p++ = 0x80 | (ch & 0x3f);
        } else {
            *p++ = ch;
        }
        *p           = '\0';
        cp437_len[i] = p - cp437[i];
    }

    /* Use a separate output buffer, so that each update is written at once. */
#ifdef _WIN32
    int fd = dup(fileno(stderr));
    if (fd >= 0)
        render_output = fdopen(fd, "w");
    if (render_output)
        setvbuf(render_output, NULL, _IOFBF, 65536);
    else
        render_output = stderr;
#else
    /* Open the terminal again for non-blocking output, so that we can still exit if it stalls.
       Setting that on stderr would also affect any other processes using this terminal. */
    char *tty = ttyname(fileno(stderr));
    if (tty)
        render_fd = open(tty, O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (render_fd < 0)
        render_fd = fileno(stderr);
    render_output = open_memstream(&render_buf, &render_buf_len);
    if (!render_output)
        fatal("CLI Render: Out of memory\n");
#endif

    fifo8_create(&shared.sideband, 0x1000);
    shared.lock   = thread_create_mutex();
    shared.wake   = thread_create_event();
    shared.parked = thread_create_event();

    /* Try loading libsixel. */
    libsixel_handle = dynld_module(PATH_LIBSIXEL_DLL, libsixel_imports);
    if (!libsixel_handle)
        libsixel_handle = dynld_module(PATH_LIBSIXEL_DLL_ALT, libsixel_imports);
    if (libsixel_handle && sixel_output_new && sixel_encode) {
        /* Create output object. */
        sixel_output_new(&libsixel_output, cli_render_process_sixelwrite, render_output, NULL);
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
    shared.thread = thread_create(cli_render_process, NULL);
}

void
cli_render_close(void)
{
    /* Stop the rendering thread. */
    thread_wait_mutex(shared.lock);
    shared.quit = 1;
    thread_release_mutex(shared.lock);
    thread_set_event(shared.wake);
#ifdef _WIN32
    /* Console output blocks while the user is selecting text, and can't be
       canceled, so end the selection if we're still waiting after a while. */
    if (render_thread) {
        while (WaitForSingleObject(render_thread, CLI_RENDER_QUIT_MS) == WAIT_TIMEOUT) {
            CONSOLE_SELECTION_INFO info = { 0 };
            if (GetConsoleSelectionInfo(&info) && (info.dwFlags & CONSOLE_SELECTION_IN_PROGRESS))
                PostMessage(GetConsoleWindow(), WM_KEYDOWN, VK_ESCAPE, 0x00010001);
        }
        CloseHandle(render_thread);
    }
#endif
    thread_wait(shared.thread);

    /* Clean up. The blit thread is already gone, as this is called after video_close. The lock and
       events are left alone, as the input thread may still be using them until the process exits. */
    for (int i = 0; i < 2; i++) {
        free(images[i].lines);
        free(images[i].fb);
    }
    if (sixel_colors)
        free(sixel_colors);
    if (libsixel_handle) {
        if (libsixel_output)
            sixel_output_destroy(libsixel_output);
        dynld_close(libsixel_handle);
    }
}
