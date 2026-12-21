/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Definitions for the PCTel PCT789T PCI softmodem.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
#ifndef EMU_SND_PCT789T_H
#define EMU_SND_PCT789T_H

/* For chips with this modem as one of their PCI functions. The parent device
   passes on the configuration cycles for that function, and has to have the
   options in modem_softmodem_config.h. */
extern void   *pct789t_cmi8738_init(uint8_t *pci_slot);
extern void    pct789t_close(void *priv);
extern void    pct789t_reset(void *priv);
extern void    pct789t_speed_changed(void *priv);
extern uint8_t pct789t_pci_read(int func, int addr, int len, void *priv);
extern void    pct789t_pci_write(int func, int addr, int len, uint8_t val, void *priv);

#ifdef EMU_DEVICE_H
extern const device_t pct789t_device;
extern const device_t pct789t_onboard_device;
#endif

#endif /* EMU_SND_PCT789T_H */
