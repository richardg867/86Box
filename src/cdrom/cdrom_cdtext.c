/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          CD-Text encoder, following Annex J of MMC-3.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include <86box/cdrom.h>
#include <86box/cdrom_cdtext.h>
#include <86box/fs_name.h>

#define PACK_DATA           12
/* The size of a string, terminator included, is recommended to be less than 160 bytes. */
#define MAX_STRING          159
/* A block has up to 255 packs, three of which are its size information. */
#define MAX_PACKS           255
#define SIZE_PACKS          3
#define MAX_BLOCKS          8

#define CHARSET_ISO_8859_1  0x00
#define CHARSET_MS_JIS      0x80

#define LANGUAGE_ENGLISH    0x09
#define LANGUAGE_JAPANESE   0x69

/* Shift-JIS double byte characters from the sheet are kept as they are, past the end of Unicode. */
#define RAW_SJIS            0x110000

enum {
    SHEET_UTF8 = 0,
    SHEET_SJIS,
    SHEET_CP1252
};

typedef struct string_t {
    int     len; /* without the terminator */
    uint8_t data[MAX_STRING + 1];
} string_t;

typedef struct encoder_t {
    int      first_track;
    int      last_track;
    int      charset;
    int      width;                  /* bytes per character */
    uint8_t  used[CDTEXT_TYPES];
    uint8_t  has_disc[CDTEXT_TYPES]; /* there is a text for the disc, not only for tracks */
    uint8_t  count[CDTEXT_TYPES];    /* packs of each type */
    string_t strings[CDTEXT_TYPES][100];
    uint8_t  packs[MAX_PACKS][CDTEXT_PACK_SIZE];
} encoder_t;

/* Windows-1252, 80h to 9Fh. */
static const uint16_t cp1252[32] = {
    0x20ac, 0xfffd, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0xfffd, 0x017d, 0xfffd,
    0xfffd, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0xfffd, 0x017e, 0x0178
};

/* What to write for the letters from U+00C0 to U+00FF where they don't exist. */
static const char unaccented[65] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";

/* Full width forms of the half width punctuation and katakana from U+FF61 to U+FF9F. */
static const uint16_t katakana[63] = {
            0x3002, 0x300c, 0x300d, 0x3001, 0x30fb, 0x30f2, 0x30a1, 0x30a3, 0x30a5, 0x30a7, 0x30a9, 0x30e3, 0x30e5, 0x30e7, 0x30c3,
    0x30fc, 0x30a2, 0x30a4, 0x30a6, 0x30a8, 0x30aa, 0x30ab, 0x30ad, 0x30af, 0x30b1, 0x30b3, 0x30b5, 0x30b7, 0x30b9, 0x30bb, 0x30bd,
    0x30bf, 0x30c1, 0x30c4, 0x30c6, 0x30c8, 0x30ca, 0x30cb, 0x30cc, 0x30cd, 0x30ce, 0x30cf, 0x30d2, 0x30d5, 0x30d8, 0x30db, 0x30de,
    0x30df, 0x30e0, 0x30e1, 0x30e2, 0x30e4, 0x30e6, 0x30e8, 0x30e9, 0x30ea, 0x30eb, 0x30ec, 0x30ed, 0x30ef, 0x30f3, 0x309b, 0x309c
};

void
cdtext_set(cdtext_t *cdtext, int type, int track, const char *text)
{
    if ((track < 0) || (track > 99))
        return;

    free(cdtext->text[type][track]);
    cdtext->text[type][track] = text[0] ? strdup(text) : NULL;
}

void
cdtext_free(cdtext_t *cdtext)
{
    for (int type = 0; type < CDTEXT_TYPES; type++) {
        for (int track = 0; track < 100; track++) {
            free(cdtext->text[type][track]);
            cdtext->text[type][track] = NULL;
        }
    }
}

static int
is_sjis_lead(uint8_t c)
{
    /* F0h to F9h are user-defined characters, which no sheet should have. */
    return ((c >= 0x81) && (c <= 0x9f)) || ((c >= 0xe0) && (c <= 0xef)) || ((c >= 0xfa) && (c <= 0xfc));
}

/* Returns -1 if a text can't be Shift-JIS, 1 if it looks like Japanese or 0 if it doesn't. Accented letters
   in other encodings can pass for a double byte character, but rarely for two in a row, unless the second
   byte of each is an ASCII letter. */
static int
check_sjis(const char *text)
{
    const uint8_t *s    = (const uint8_t *) text;
    int            prev = 0; /* 1 after a double byte character, 2 if its second byte isn't ASCII */
    int            ret  = 0;

    while (*s) {
        if (is_sjis_lead(s[0])) {
            if ((s[1] < 0x40) || (s[1] == 0x7f) || (s[1] > 0xfc))
                return -1;
            int cur = (s[1] >= 0x80) ? 2 : 1;
            if (prev && ((prev | cur) & 2))
                ret = 1;
            prev = cur;
            s += 2;
        } else {
            if ((s[0] == 0x80) || (s[0] == 0xa0) || (s[0] >= 0xf0))
                return -1;
            prev = 0;
            s++;
        }
    }

    return ret;
}

static int
detect_sheet_encoding(const cdtext_t *cdtext)
{
    int utf8 = 1;
    int sjis = 0;

    for (int type = 0; type < CDTEXT_TYPES; type++) {
        for (int track = 0; track < 100; track++) {
            const char *text = cdtext->text[type][track];
            if (!text)
                continue;
            if (fs_utf8_check(text) < 0)
                utf8 = 0;
            if (sjis >= 0) {
                int check = check_sjis(text);
                if (check)
                    sjis = (check < 0) ? -1 : 1;
            }
        }
    }

    return utf8 ? SHEET_UTF8 : ((sjis > 0) ? SHEET_SJIS : SHEET_CP1252);
}

/* Decodes a text to Unicode and RAW_SJIS characters, without control characters, which CD-Text gives
   a meaning to. Returns the number of characters. */
static int
decode_text(uint32_t *dest, const char *text, int encoding)
{
    const uint8_t *s   = (const uint8_t *) text;
    int            len = 0;

    if (encoding == SHEET_UTF8)
        len = (int) fs_utf8_decode(dest, strlen(text) + 1, text);
    else while (*s) {
        if (encoding == SHEET_CP1252)
            dest[len++] = ((s[0] >= 0x80) && (s[0] <= 0x9f)) ? cp1252[s[0] - 0x80] : s[0];
        else if (is_sjis_lead(s[0])) {
            dest[len++] = RAW_SJIS | (s[0] << 8) | s[1];
            s++;
        } else
            dest[len++] = (s[0] >= 0xa1) ? (0xff61 + s[0] - 0xa1) : s[0];
        s++;
    }

    int out = 0;
    for (int i = 0; i < len; i++) {
        if (dest[i] == '\t')
            dest[out++] = ' ';
        else if ((dest[i] >= 0x20) && (dest[i] != 0x7f) && (dest[i] != 0xfeff))
            dest[out++] = dest[i];
    }
    return out;
}

/* Encodes a character as ISO 8859-1. Returns the number of bytes, or 0 if it doesn't exist there. */
static int
encode_latin1(uint32_t c, uint8_t *out)
{
    out[1] = out[2] = '.';
    switch (c) {
        /* Typographic punctuation, which many sheets have, isn't a reason to give up on it. */
        case 0x2010 ... 0x2015:
        case 0x2212:
            c = '-';
            break;
        case 0x2018 ... 0x201b:
        case 0x2032:
            c = '\'';
            break;
        case 0x201c ... 0x201f:
        case 0x2033:
            c = '"';
            break;
        case 0x2026:
            out[0] = '.';
            return 3;
        default:
            break;
    }
    if ((c >= 0x100) || ((c >= 0x80) && (c < 0xa0)))
        return 0;
    out[0] = c;
    return 1;
}

/* Encodes a character as Shift-JIS, in which CD-Text only allows double byte characters. Returns
   the number of bytes, or 0 if it doesn't exist there. */
static int
encode_sjis(uint32_t c, uint8_t *out)
{
    if (c >= RAW_SJIS) {
        out[0] = c >> 8;
        out[1] = c;
        return 2;
    }

    switch (c) {
        /* The full width forms of these are only in vendor extensions. */
        case '"':
            c = 0x201d;
            break;
        case '\'':
            c = 0x2019;
            break;
        case ' ':
        case 0xa0:
            c = 0x3000;
            break;
        case 0x21:
        case 0x23 ... 0x26:
        case 0x28 ... 0x7e:
            c += 0xfee0;
            break;
        /* Code page 932 maps these characters of JIS X 0208 to different ones, depending on who made it. */
        case 0x2014:
            c = 0x2015;
            break;
        case 0xa2:
            c = 0xffe0;
            break;
        case 0xa3:
            c = 0xffe1;
            break;
        case 0xa5:
            c = 0xffe5;
            break;
        case 0xac:
            c = 0xffe2;
            break;
        case 0x2016:
            c = 0x2225;
            break;
        case 0x2010 ... 0x2013:
        case 0x2212:
            c = 0xff0d;
            break;
        case 0x301c:
            c = 0xff5e;
            break;
        case 0xff61 ... 0xff9f:
            c = katakana[c - 0xff61];
            break;
        default:
            break;
    }

    return (fs_codepage_encode(932, c, out) == 2) ? 2 : 0;
}

/* Combines half width katakana with the half width (semi-)voiced sound mark that follows. */
static uint32_t
combine_katakana(uint32_t c, uint32_t mark)
{
    if ((c < 0xff66) || (c > 0xff9d))
        return 0;

    uint32_t full = katakana[c - 0xff61];
    if (mark == 0xff9e) {
        if (full == 0x30a6)
            return 0x30f4;
        if (((c >= 0xff76) && (c <= 0xff84)) || ((c >= 0xff8a) && (c <= 0xff8e)))
            return full + 1;
    } else if ((mark == 0xff9f) && (c >= 0xff8a) && (c <= 0xff8e))
        return full + 2;
    return 0;
}

/* Encodes a text, as far as it fits. Returns the number of characters that don't exist in the character set. */
static int
encode_text(string_t *dest, const char *text, int encoding, int charset, int width)
{
    int       missing = 0;
    int       full    = 0;
    uint32_t *chars   = text ? (uint32_t *) malloc((strlen(text) + 1) * sizeof(uint32_t)) : NULL;

    memset(dest, 0, sizeof(string_t));
    if (!chars)
        return 0;

    int len = decode_text(chars, text, encoding);
    for (int i = 0; i < len; i++) {
        uint8_t  out[3];
        uint32_t c = chars[i];
        int      n;

        if (charset == CHARSET_MS_JIS) {
            uint32_t combined = ((i + 1) < len) ? combine_katakana(c, chars[i + 1]) : 0;
            if (combined) {
                c = combined;
                i++;
            }
            n = encode_sjis(c, out);
            if (!n) {
                missing++;
                n = encode_sjis(((c >= 0xc0) && (c <= 0xff)) ? unaccented[c - 0xc0] : '?', out);
            }
        } else {
            n = encode_latin1(c, out);
            if (!n) {
                missing++;
                out[0] = '?';
                n      = 1;
            }
        }

        if ((dest->len + n + width) > MAX_STRING)
            full = 1;
        if (!full) {
            memcpy(&dest->data[dest->len], out, n);
            dest->len += n;
        }
    }

    free(chars);
    return missing;
}

/* The track after another in the order that strings go in. */
static int
next_track(const encoder_t *enc, int track)
{
    return track ? (track + 1) : enc->first_track;
}

/* Encodes all texts. Returns the number of characters that don't exist in the character set. */
static int
encode_strings(encoder_t *enc, const cdtext_t *cdtext, int encoding, int charset)
{
    int missing = 0;

    enc->charset = charset;
    enc->width   = (charset == CHARSET_MS_JIS) ? 2 : 1;
    for (int type = 0; type < CDTEXT_TYPES; type++) {
        for (int track = 0; track <= enc->last_track; track = next_track(enc, track)) {
            const char *text = cdtext->text[type][track];
            /* Whoever made the disc made its tracks, unless stated otherwise. */
            if (!text && (type >= CDTEXT_PERFORMER) && (type <= CDTEXT_ARRANGER))
                text = cdtext->text[type][0];
            missing += encode_text(&enc->strings[type][track], text, encoding, charset, enc->width);
        }
    }

    return missing;
}

/* Makes the text packs, with strings cut to a number of bytes, and optionally replacing those repeated from
   the previous track. Returns the number of packs, or -1 if there are too many. */
static int
make_packs(encoder_t *enc, int limit, int repeat)
{
    int width = enc->width;
    int num   = 0;

    memset(enc->packs, 0, sizeof(enc->packs));
    memset(enc->count, 0, sizeof(enc->count));
    for (int type = 0; type < CDTEXT_TYPES; type++) {
        int pos = PACK_DATA;

        if (!enc->used[type])
            continue;

        for (int track = enc->has_disc[type] ? 0 : enc->first_track; track <= enc->last_track; track = next_track(enc, track)) {
            const string_t *string = &enc->strings[type][track];
            uint8_t         data[MAX_STRING + 1];
            int             len = MIN(string->len, limit);

            if (repeat && (track > enc->first_track) && (len > width) && (string->len == string[-1].len) &&
                !memcmp(string->data, string[-1].data, string->len)) {
                memset(data, '\t', width);
                len = width;
            } else
                memcpy(data, string->data, len);
            memset(&data[len], 0, width);
            len += width;

            for (int i = 0; i < len; i += width) {
                if (pos == PACK_DATA) {
                    if (num == (MAX_PACKS - SIZE_PACKS))
                        return -1;
                    enc->packs[num][0] = 0x80 + type;
                    enc->packs[num][1] = track;
                    enc->packs[num][2] = num;
                    /* Position 15 stands for a string which started before the previous pack. */
                    enc->packs[num][3] = ((width == 2) ? 0x80 : 0x00) | ((i > PACK_DATA) ? 15 : (i / width));
                    enc->count[type]++;
                    num++;
                    pos = 0;
                }
                memcpy(&enc->packs[num - 1][4 + pos], &data[i], width);
                pos += width;
            }
        }
    }

    return num;
}

uint8_t *
cdtext_encode(const cdtext_t *cdtext, int first_track, int last_track, size_t *size)
{
    int any = 0;

    *size = 0;
    if ((first_track < 1) || (last_track > 99) || (first_track > last_track))
        return NULL;

    encoder_t *enc = (encoder_t *) calloc(1, sizeof(encoder_t));
    if (!enc)
        return NULL;
    enc->first_track = first_track;
    enc->last_track  = last_track;
    for (int type = 0; type < CDTEXT_TYPES; type++) {
        enc->has_disc[type] = !!cdtext->text[type][0];
        for (int track = 0; track <= last_track; track = next_track(enc, track))
            enc->used[type] |= !!cdtext->text[type][track];
        any |= enc->used[type];
    }
    if (!any) {
        free(enc);
        return NULL;
    }

    /* Use the character set which has the most of the characters, preferring the one that any player supports. */
    int encoding = detect_sheet_encoding(cdtext);
    int missing  = encode_strings(enc, cdtext, encoding, CHARSET_ISO_8859_1);
    if (missing && (encode_strings(enc, cdtext, encoding, CHARSET_MS_JIS) >= missing))
        encode_strings(enc, cdtext, encoding, CHARSET_ISO_8859_1);

    /* Not all players know that strings can be replaced if repeated, so only do that if they don't fit
       otherwise, then cut the longest strings if it's not enough. */
    int limit = MAX_STRING - 1;
    int num   = make_packs(enc, limit, 0);
    while (num < 0) {
        num = make_packs(enc, limit, 1);
        limit -= 2;
    }

    uint8_t info[SIZE_PACKS][PACK_DATA] = { 0 };
    info[0][0]                          = enc->charset;
    info[0][1]                          = first_track;
    info[0][2]                          = last_track;
    memcpy(&info[0][4], enc->count, sizeof(enc->count));
    info[1][7] = SIZE_PACKS;
    info[1][8] = num + SIZE_PACKS - 1; /* last sequence number */
    info[2][4] = (enc->charset == CHARSET_MS_JIS) ? LANGUAGE_JAPANESE : LANGUAGE_ENGLISH;
    for (int i = 0; i < SIZE_PACKS; i++) {
        enc->packs[num][0] = 0x8f;
        enc->packs[num][1] = i;
        enc->packs[num][2] = num;
        memcpy(&enc->packs[num][4], info[i], PACK_DATA);
        num++;
    }

    for (int i = 0; i < num; i++) {
        uint16_t crc      = cdrom_crc16(0xffff, enc->packs[i], CDTEXT_PACK_SIZE - 2);
        enc->packs[i][16] = crc >> 8;
        enc->packs[i][17] = crc;
    }

    uint8_t *ret = (uint8_t *) malloc(num * CDTEXT_PACK_SIZE);
    if (ret) {
        *size = num * CDTEXT_PACK_SIZE;
        memcpy(ret, enc->packs, *size);
    }
    free(enc);
    return ret;
}

uint8_t *
cdtext_parse_file(const uint8_t *data, size_t data_size, size_t *size)
{
    *size = 0;
    if ((data_size % CDTEXT_PACK_SIZE) == 4) {
        data += 4;
        data_size -= 4;
    } else if (((data_size % CDTEXT_PACK_SIZE) == 1) && !data[data_size - 1])
        data_size--;
    if (!data_size || (data_size % CDTEXT_PACK_SIZE) || (data_size > (MAX_BLOCKS * 256 * CDTEXT_PACK_SIZE)))
        return NULL;
    for (size_t i = 0; i < data_size; i += CDTEXT_PACK_SIZE) {
        if ((data[i] & 0xf0) != 0x80)
            return NULL;
    }

    uint8_t *packs = (uint8_t *) malloc(data_size);
    if (packs) {
        memcpy(packs, data, data_size);
        *size = data_size;
    }
    return packs;
}
