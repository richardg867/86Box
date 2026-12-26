/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Savage Quest arcade cabinet control board emulation.
 *
 *          The joystick, buttons, coin switch and lamps of the cabinet are
 *          wired to a microcontroller board on COM1, which the game calls
 *          the GCI. There is no documentation or dump of the board: this is
 *          based on the game's side of the protocol. The game only looks for
 *          the board while starting up, and has no controls without it.
 *
 *          Messages are 115200 bps 8N1 ASCII, as Z<command><data><sum><CR>,
 *          where the sum is that of all characters before it, as 4 hex
 *          digits. The commands used by the game are:
 *
 *          Z0  Initialize. Reply has the board version, starting with REX.
 *          Z3  Set outputs: 8 lamps, then the number of tickets to dispense.
 *          Z9  Get firmware version.
 *          ZH  Joystick button report, sent on changes. The game echoes it.
 *          ZI  Get button status, in the same format as ZP.
 *          ZG  Get joystick button status, in the same format as ZH.
 *          ZJ  Get joystick position, also sent periodically if enabled.
 *          ZL  Set joystick and trackball report periods in milliseconds.
 *          ZP  Button report, sent on changes. The game echoes it.
 *          ZQ  Presence check, sent twice per second. The reply is the
 *              character received, then Y if the board has been reset.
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
#include <86box/board_led.h>
#include <86box/timer.h>
#include <86box/fifo8.h>
#include <86box/char.h>
#include <86box/serial.h>
#include <86box/gameport.h>
#include <86box/plat_unused.h>

#define SAVQUEST_PORT        0      /* COM1, hardcoded in the game's configuration */
#define SAVQUEST_BYTE_US     86.806 /* 10 bits at 115200 bps */
#define SAVQUEST_SCAN_US     1000.0
#define SAVQUEST_RESEND_MS   500
#define SAVQUEST_MSG_MAX     32

enum {
    SAVQUEST_REPORT_BUTTONS = 0, /* ZP: 7 buttons, then the coin counter */
    SAVQUEST_REPORT_JOYSTICK,    /* ZH: 2 buttons for each joystick, then 2 spares */
    SAVQUEST_REPORT_MAX
};

/* The game stores its joystick calibration on the hard disk. These are the values
   found on the only known dump, so that it doesn't have to be calibrated again. */
static const struct {
    uint8_t min;
    uint8_t center;
    uint8_t max;
} savquest_axes[] = {
    { 0x1f, 0x74, 0xba }, /* left to right */
    { 0x2a, 0x7a, 0xc4 }  /* up to down */
};

/* Where each of our buttons is on the board. */
static const struct {
    uint8_t report;
    uint8_t input;
} savquest_buttons[] = {
    { SAVQUEST_REPORT_JOYSTICK, 0 }, /* trigger */
    { SAVQUEST_REPORT_JOYSTICK, 1 }, /* thumb */
    { SAVQUEST_REPORT_BUTTONS,  1 }, /* roar */
    { SAVQUEST_REPORT_BUTTONS,  3 }, /* start */
    { SAVQUEST_REPORT_BUTTONS,  7 }, /* coin */
    { SAVQUEST_REPORT_BUTTONS,  6 }  /* operator */
};
#define SAVQUEST_BUTTONS (sizeof(savquest_buttons) / sizeof(savquest_buttons[0]))

static const struct {
    char    command;
    char    get_command;
    uint8_t inputs;
} savquest_reports[SAVQUEST_REPORT_MAX] = {
    [SAVQUEST_REPORT_BUTTONS]  = { 'P', 'I', 8 },
    [SAVQUEST_REPORT_JOYSTICK] = { 'H', 'G', 6 }
};

/* Lamps shown in the status bar, and their bits in the first digit of Z3. */
static const struct {
    const char *name;
    uint8_t     mask;
} savquest_lamps[] = {
    { "Start lamp", 0x8 },
    { "Roar lamp",  0x2 }
};
#define SAVQUEST_LAMPS (sizeof(savquest_lamps) / sizeof(savquest_lamps[0]))

typedef struct {
    ser_port_t *serial;
    pc_timer_t  scan_timer;
    pc_timer_t  tx_timer;
    Fifo8       tx_fifo;

    char    rx_buf[SAVQUEST_MSG_MAX];
    uint8_t rx_pos;

    uint8_t initialized;
    uint8_t poll_count;
    uint8_t joystick_period;
    uint8_t joystick_elapsed;

    int leds[SAVQUEST_LAMPS];

    struct {
        uint8_t  pressed; /* bitmask */
        uint8_t  count[8];
        uint16_t resend_ms; /* 0 if the last report was acknowledged */
    } report[SAVQUEST_REPORT_MAX];
} savquest_t;

#ifdef ENABLE_SAVQUEST_LOG
int savquest_do_log = ENABLE_SAVQUEST_LOG;

static void
savquest_log(const char *fmt, ...)
{
    va_list ap;

    if (savquest_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define savquest_log(fmt, ...)
#endif

static uint16_t
savquest_checksum(const char *msg, int len)
{
    uint16_t sum = 0;

    for (int i = 0; i < len; i++)
        sum += (uint8_t) msg[i];

    return sum;
}

static void
savquest_send(savquest_t *dev, const char *msg)
{
    char buf[SAVQUEST_MSG_MAX];
    int  len = snprintf(buf, sizeof(buf), "%s%04X\r", msg, savquest_checksum(msg, strlen(msg)));

    /* Drop the message if the port is not being serviced fast enough for some reason. */
    if (fifo8_num_free(&dev->tx_fifo) < len) {
        savquest_log("Savage Quest: Transmit buffer full, dropping [%s]\n", msg);
        return;
    }

    fifo8_push_all(&dev->tx_fifo, (uint8_t *) buf, len);
    if (!timer_is_enabled(&dev->tx_timer))
        timer_on_auto(&dev->tx_timer, SAVQUEST_BYTE_US);
}

static void
savquest_tx_timer(void *priv)
{
    savquest_t *dev = (savquest_t *) priv;

    if (fifo8_is_empty(&dev->tx_fifo))
        return;

    serial_port_receive(dev->serial, fifo8_pop(&dev->tx_fifo));
    if (!fifo8_is_empty(&dev->tx_fifo))
        timer_on_auto(&dev->tx_timer, SAVQUEST_BYTE_US);
}

static void
savquest_send_report(savquest_t *dev, int report, char command)
{
    char msg[SAVQUEST_MSG_MAX];
    int  pos = snprintf(msg, sizeof(msg), "Z%c", command);

    /* Each input is a digit with the number of times it was pressed, plus 8 if it's not pressed now. */
    for (int i = 0; i < savquest_reports[report].inputs; i++)
        pos += snprintf(&msg[pos], sizeof(msg) - pos, "%X",
                        (dev->report[report].count[i] & 7) | ((dev->report[report].pressed & (1 << i)) ? 0 : 8));

    /* Ticket dispenser status: 1 = ok, 2 = low, 4 = empty, 8 = power problem.
       Not all cabinets have a dispenser, and the game doesn't use it by default. */
    if (report == SAVQUEST_REPORT_BUTTONS)
        snprintf(&msg[pos], sizeof(msg) - pos, "0");

    savquest_log("Savage Quest: Sending [%s]\n", msg);
    savquest_send(dev, msg);
}

static void
savquest_set_lamps(savquest_t *dev, uint8_t val)
{
    for (int i = 0; i < SAVQUEST_LAMPS; i++)
        board_led_set(dev->leds[i], val & savquest_lamps[i].mask);
}

static uint8_t
savquest_read_axis(int axis)
{
    int val = joystick_state[0][0].axis[axis];

    if (val < 0)
        return savquest_axes[axis].center + ((val * (savquest_axes[axis].center - savquest_axes[axis].min)) / 32768);
    else
        return savquest_axes[axis].center + ((val * (savquest_axes[axis].max - savquest_axes[axis].center)) / 32767);
}

static void
savquest_send_joystick(savquest_t *dev)
{
    char msg[SAVQUEST_MSG_MAX];

    /* The second joystick is not present on this cabinet. */
    snprintf(msg, sizeof(msg), "ZJ%02X%02X8080%02X", savquest_read_axis(0), savquest_read_axis(1), dev->poll_count++);
    savquest_send(dev, msg);
}

static void
savquest_scan_timer(void *priv)
{
    savquest_t *dev = (savquest_t *) priv;

    timer_on_auto(&dev->scan_timer, SAVQUEST_SCAN_US);
    if (!dev->initialized)
        return;

    /* Look for button changes. */
    uint8_t pressed[SAVQUEST_REPORT_MAX] = { 0 };
    for (int i = 0; i < SAVQUEST_BUTTONS; i++) {
        if (joystick_state[0][0].button[i])
            pressed[savquest_buttons[i].report] |= 1 << savquest_buttons[i].input;
    }

    for (int i = 0; i < SAVQUEST_REPORT_MAX; i++) {
        uint8_t changed = pressed[i] ^ dev->report[i].pressed;

        if (changed) {
            for (int j = 0; j < savquest_reports[i].inputs; j++) {
                if (changed & pressed[i] & (1 << j))
                    dev->report[i].count[j]++;
            }
            dev->report[i].pressed = pressed[i];
        } else if (!dev->report[i].resend_ms || --dev->report[i].resend_ms) {
            /* Nothing to report, or still waiting on an acknowledgement. */
            continue;
        }

        savquest_send_report(dev, i, savquest_reports[i].command);
        dev->report[i].resend_ms = SAVQUEST_RESEND_MS;
    }

    /* Report the joystick position if it's time to do so. */
    if (dev->joystick_period && (++dev->joystick_elapsed >= dev->joystick_period)) {
        dev->joystick_elapsed = 0;
        savquest_send_joystick(dev);
    }
}

static void
savquest_process(savquest_t *dev)
{
    unsigned int val[2];
    char         reply[5];

    /* Validate and remove the checksum. */
    int len = dev->rx_pos - 4;
    if ((len < 2) || (sscanf(&dev->rx_buf[len], "%4x", &val[0]) != 1) ||
        (val[0] != savquest_checksum(dev->rx_buf, len))) {
        savquest_log("Savage Quest: Bad message [%s]\n", dev->rx_buf);
        return;
    }
    dev->rx_buf[len] = '\0';

    char        command = dev->rx_buf[1];
    const char *data    = &dev->rx_buf[2];
    if (command != 'Q')
        savquest_log("Savage Quest: Received [%s]\n", dev->rx_buf);

    switch (command) {
        case '0':
            memset(dev->report, 0, sizeof(dev->report));
            dev->initialized     = 1;
            dev->joystick_period = 0;
            savquest_set_lamps(dev, 0);
            savquest_send(dev, "Z0REX 1.00");
            break;

        case '3':
            /* The lamps in the second digit and the tickets are not used by this cabinet. */
            if (sscanf(data, "%1x", &val[0]) == 1)
                savquest_set_lamps(dev, val[0]);
            break;

        case '9':
            savquest_send(dev, "Z91.00");
            break;

        case 'J':
            savquest_send_joystick(dev);
            break;

        case 'L':
            /* The trackball is not present on this cabinet. */
            if (sscanf(data, "%2x%2x", &val[0], &val[1]) == 2) {
                dev->joystick_period  = val[0];
                dev->joystick_elapsed = 0;
                savquest_send(dev, "ZL");
            }
            break;

        case 'Q':
            snprintf(reply, sizeof(reply), "ZQ%cN", data[0] ? data[0] : '0');
            savquest_send(dev, reply);
            break;

        default:
            for (int i = 0; i < SAVQUEST_REPORT_MAX; i++) {
                if (command == savquest_reports[i].command)
                    dev->report[i].resend_ms = 0;
                else if (command == savquest_reports[i].get_command)
                    savquest_send_report(dev, i, command);
            }
            break;
    }
}

static void
savquest_write(UNUSED(serial_t *serial), void *priv, uint8_t val)
{
    savquest_t *dev = (savquest_t *) priv;

    if (val == 'Z') {
        /* Always the start of a message. */
        dev->rx_buf[0] = val;
        dev->rx_pos    = 1;
    } else if (dev->rx_pos) {
        if (val == '\r') {
            dev->rx_buf[dev->rx_pos] = '\0';
            savquest_process(dev);
            dev->rx_pos = 0;
        } else if (dev->rx_pos < (sizeof(dev->rx_buf) - 1)) {
            dev->rx_buf[dev->rx_pos++] = val;
        } else {
            dev->rx_pos = 0;
        }
    }
}

static void
savquest_close(void *priv)
{
    savquest_t *dev = (savquest_t *) priv;

    if (dev->serial)
        serial_port_detach(dev->serial);

    for (int i = SAVQUEST_LAMPS - 1; i >= 0; i--)
        board_led_remove(dev->leds[i]);

    timer_disable(&dev->scan_timer);
    timer_disable(&dev->tx_timer);
    fifo8_destroy(&dev->tx_fifo);

    free(dev);
}

static void *
savquest_init(UNUSED(const device_t *info))
{
    savquest_t *dev = (savquest_t *) calloc(1, sizeof(savquest_t));

    fifo8_create(&dev->tx_fifo, 256);
    timer_add(&dev->tx_timer, savquest_tx_timer, dev, 0);
    timer_add(&dev->scan_timer, savquest_scan_timer, dev, 0);

    for (int i = 0; i < SAVQUEST_LAMPS; i++)
        dev->leds[i] = board_led_add(savquest_lamps[i].name);

    dev->serial = serial_attach(SAVQUEST_PORT, NULL, savquest_write, dev);
    if (dev->serial) {
        serial_port_set_line(dev->serial, CHAR_COM_CTS, 1);
        serial_port_set_line(dev->serial, CHAR_COM_DSR, 1);
        serial_port_set_line(dev->serial, CHAR_COM_DCD, 1);
        timer_on_auto(&dev->scan_timer, SAVQUEST_SCAN_US);
    } else {
        pclog("Savage Quest: COM%d is disabled or in use by another device\n", SAVQUEST_PORT + 1);
    }

    return dev;
}

static const device_t savquest_controls_device = {
    .name          = "Savage Quest cabinet controls",
    .internal_name = "savquest_controls",
    .flags         = DEVICE_COM,
    .local         = 0,
    .init          = savquest_init,
    .close         = savquest_close,
    .reset         = NULL,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = NULL
};

const joystick_t joystick_savquest = {
    .name          = "Savage Quest cabinet controls (COM1)",
    .internal_name = "savquest_controls",
    .init          = joystick_usb_init,
    .close         = joystick_usb_close,
    .read          = joystick_usb_read,
    .write         = joystick_usb_write,
    .read_axis     = joystick_usb_read_axis,
    .a0_over       = joystick_usb_a0_over,
    .axis_count    = 2,
    .button_count  = SAVQUEST_BUTTONS,
    .pov_count     = 0,
    .max_joysticks = 1,
    .axis_names    = { "X axis", "Y axis" },
    .button_names  = { "Bite (trigger)", "Charge (thumb)", "Roar", "Start", "Coin", "Operator" },
    .pov_names     = { NULL },
    .axis_roles    = { JOY_AXIS_ROLE_LEFT_X, JOY_AXIS_ROLE_LEFT_Y },
    .serial_device = &savquest_controls_device
};
