/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Board LEDs, shown in the status bar.
 *
 * Authors: Nathan Lewis, <git@nrlewis.dev>
 *
 *          Copyright 2026 Nathan Lewis.
 */
#ifndef EMU_BOARD_LED_H
#define EMU_BOARD_LED_H

#define BOARD_LED_MAX 8

#ifdef __cplusplus
extern "C" {
#endif

/* How many LEDs there are: 0 unless the machine's init added board_led_device,
   or another device called board_led_add(). */
extern int  board_led_count(void);
extern int  board_led_get(int led);
extern void board_led_set(int led, int on);

/* The name given to board_led_add(), or NULL for an LED of the machine. */
extern const char *board_led_get_name(int led);

/* Add an LED which is not part of the machine, after any others. The name must
   remain valid, and be in the translations. Returns the number for the other
   functions, or -1, which they ignore, if there are too many LEDs. */
extern int board_led_add(const char *name);

/* Remove an LED added by board_led_add(), and any others added after it, as
   devices are closed in the reverse of the order they were added in. */
extern void board_led_remove(int led);

#ifdef EMU_DEVICE_H
/* The parameter is the number of LEDs, up to BOARD_LED_MAX. */
extern const device_t board_led_device;
#endif

#ifdef __cplusplus
}
#endif

#endif /*EMU_BOARD_LED_H*/
