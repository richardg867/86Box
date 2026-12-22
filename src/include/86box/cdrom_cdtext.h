/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          CD-Text encoder header.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
#ifndef EMU_CDROM_CDTEXT_H
#define EMU_CDROM_CDTEXT_H

#include <stddef.h>
#include <stdint.h>

#define CDTEXT_PACK_SIZE 18

/* Text pack types, in order from pack type 80h. */
enum {
    CDTEXT_TITLE = 0,
    CDTEXT_PERFORMER,
    CDTEXT_SONGWRITER,
    CDTEXT_COMPOSER,
    CDTEXT_ARRANGER,
    CDTEXT_MESSAGE,
    CDTEXT_TYPES
};

/* Texts of a disc in the encoding of the sheet they come from. Track 0 is the disc itself. */
typedef struct cdtext_t {
    char *text[CDTEXT_TYPES][100];
} cdtext_t;

/* Sets the text of the disc or a track, copying it. An empty text is the same as none. */
extern void     cdtext_set(cdtext_t *cdtext, int type, int track, const char *text);
extern void     cdtext_free(cdtext_t *cdtext);
/* Makes the packs that go in the lead-in of a disc with the given first and last tracks. Returns them
   with their total size, to be released with free(), or NULL if there are no texts. */
extern uint8_t *cdtext_encode(const cdtext_t *cdtext, int first_track, int last_track, size_t *size);
/* Extracts the packs from the contents of a CD-Text file: bare packs, optionally followed by a zero
   byte, or a READ TOC/PMA/ATIP response. Returns the same as above, or NULL if it's not such a file. */
extern uint8_t *cdtext_parse_file(const uint8_t *data, size_t data_size, size_t *size);

#endif /*EMU_CDROM_CDTEXT_H*/
