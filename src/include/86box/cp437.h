/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Definitions for the code page 437 table.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
#ifndef EMU_CP437_H
#define EMU_CP437_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Unicode code points for characters 80h to FFh, all of them below U+10000. */
extern const uint16_t cp437_unicode[128];

#ifdef __cplusplus
}
#endif

#endif /*EMU_CP437_H*/
