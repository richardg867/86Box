/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Monitor console module for the command line interface.
 *
 *
 *
 * Authors: Cacodemon345
 *          RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2021-2023 Cacodemon345.
 *          Copyright 2021-2026 RichardG.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <sys/param.h>
#ifdef _WIN32
#    include <fcntl.h>
#else
#    include <dlfcn.h>
#    include <unistd.h>
#endif
#include <86box/86box.h>
#include "cpu.h"
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/timer.h>
#include <86box/cassette.h>
#include <86box/cdrom.h>
#include <86box/cli.h>
#include <86box/config.h>
#include <86box/fat_image.h>
#include <86box/machine.h>
#include <86box/media.h>
#include <86box/media_series.h>
#include <86box/midi.h>
#include <86box/network.h>
#include <86box/pcmcia.h>
#include <86box/plat.h>
#include <86box/plat_dynld.h>
#include <86box/runctl.h>
#include <86box/sound.h>
#include <86box/thread.h>
#include <86box/ui.h>
#include <86box/usb.h>
#include <86box/version.h>
#include <86box/video.h>

#define MONITOR_CMD_EXIT      0x01
#define MONITOR_CMD_UNBOUNDED 0x02
#define MONITOR_CMD_NOQUOTE   0x04
#define MONITOR_CMD_LOWPRIO   0x08 /* other commands take priority when abbreviated */

#ifndef _WIN32
#    ifdef __APPLE__
#        define PATH_LIBEDIT_DLL     "libedit.2.dylib"
#        define PATH_LIBEDIT_DLL_ALT "libedit.dylib"
#    else
#        define PATH_LIBEDIT_DLL     "libedit.so.2"
#        define PATH_LIBEDIT_DLL_ALT "libedit.so"
#    endif
#endif

static const struct {
    const char *name;
    uint16_t    code;
} named_seqs[] = {
    // clang-format off
    {"tab",        0x000f },
    { "enter",           0x001c },
    { "ret",0x001c },
    { "return",       0x001c },
    { "spc",           0x0039 },
    { "space",0x0039 },
    { "bksp",       0x000e },
    { "bkspc",           0x000e },
    { "backsp",       0x000e },
    { "backspc",      0x000e },
    { "backspace",           0x000e },
    { "menu",0xe05d },

    { "esc",    0x0001 },
    { "escape",           0x0001 },
    { "f1", 0x003b },
    { "f2", 0x003c },
    { "f3",           0x003d },
    { "f4",           0x003e },
    { "f5",       0x003f },
    { "f6",           0x0040 },
    { "f7",0x0041 },
    { "f8",        0x0042 },
    { "f9",           0x0043 },
    { "f10",      0x0044 },
    { "f11",        0x0057 },
    { "f12",           0x0058 },
    { "prtsc",0xe037 },
    { "prtscreen",        0xe037 },
    { "printsc",           0xe037 },
    { "printscreen",0xe037 },
    { "sysrq",        0xe037 },
    { "pause",           0xe11d },
    { "brk",0xe11d },
    { "break",        0xe11d },
    { "pausebrk",           0xe11d },
    { "pausebreak", 0xe11d },

    { "home",       0xe047 },
    { "ins",           0xe052 },
    { "insert",0xe052 },
    { "del",     0xe053 },
    { "delete",           0xe053 },
    { "end",0xe04f },
    { "pgup",   0xe049 },
    { "pageup",           0xe049 },
    { "pgdn",           0xe051 },
    { "pgdown",     0xe051 },
    { "pagedn",           0xe051 },
    { "pagedown",0xe051 },

    { "up",       0xe048 },
    { "down",           0xe050 },
    { "right",0xe04d },
    { "left",  0xe04b },

    { "numlk",           0x0045 },
    { "numlock",      0x0045 },
    { "capslk",      0x003a },
    { "capslock",           0x003a },
    { "scrlk",0x0046 },
    { "scrlock",    0x0046 },
    { "scrolllk",           0x0046 },
    { "scrolllock",  0x0046 },
    { 0   }
    // clang-format on
};

static int      first_run = 1;
static event_t *screenshot_event;

#ifndef _WIN32
/* libedit dynamic loading imports. */
static char *(*readline)(const char *)          = NULL;
static int (*add_history)(const char *)         = NULL;
static void (*rl_callback_handler_remove)(void) = NULL;
static FILE **rl_outstream                      = NULL;

static dllimp_t libedit_imports[] = {
    // clang-format off
    { "readline",                   &readline                   },
    { "add_history",                &add_history                },
    { "rl_callback_handler_remove", &rl_callback_handler_remove },
    { "rl_outstream",               &rl_outstream               },
    { NULL,                         NULL                        }
    // clang-format on
};
static void *libedit_handle = NULL;
#endif

typedef struct {
    media_kind_t kind;
    uint8_t      allow_dir;
    const char  *drive;
} media_cmd_t;

static int
cli_monitor_parsebool(char *arg)
{
    char ch = arg[0];
    if ((ch == 'o') || (ch == 'O')) {
        ch = arg[1];
        return (ch == 'n') || (ch == 'N');
    }
    return (ch == '1') || (ch == 'y') || (ch == 'Y') || (ch == 't') || (ch == 'T') || (ch == 'e') || (ch == 'E');
}

static int
cli_monitor_parsefile(char *path, uint8_t allow_dir, uint8_t wp)
{
    if (strlen(path) >= PATH_MAX) {
        fprintf(CLI_RENDER_OUTPUT, "File path too long.\n");
        return -4;
    }

    /* Handle the write protection prefix, which the media code also accepts. */
    if (!strncmp(path, "wp://", 5)) {
        path += 5;
        wp = 1;
    }

    /* Folders are not opened for writing, as they are converted to a temporary image. */
    if (plat_dir_check(path)) {
        if (allow_dir)
            return wp;
        fprintf(CLI_RENDER_OUTPUT, "Not a file: %s\n", path);
        return -3;
    }

    /* Check if the file can be read. */
    FILE *f = plat_fopen(path, "rb");
    if (!f) {
        if ((errno == EPERM) || (errno == EACCES)) {
            fprintf(CLI_RENDER_OUTPUT, "No permission to read file: %s\n", path);
            return -2;
        }
        fprintf(CLI_RENDER_OUTPUT, "File not found: %s\n", path);
        return -1;
    }
    fclose(f);

    /* Check if the file can be written. Playlists and archives are only ever read. */
    if (!wp && !media_series_is_m3u(path) && !fat_image_is_source(path)) {
        f = plat_fopen(path, "ab");
        if (f) {
            fclose(f);
        } else {
            if ((errno == EPERM) || (errno == EACCES))
                fprintf(CLI_RENDER_OUTPUT, "No permission to write file, enabling write protection.\n");
            else
                fprintf(CLI_RENDER_OUTPUT, "File is read-only, enabling write protection.\n");
            wp = 1;
        }
    }
    return wp;
}

static int
cli_monitor_parsemediaid(media_cmd_t *cmd, char *id_s)
{
    int id;
    if ((sscanf(id_s, "%d", &id) != 1) || (id < 0) || (id >= media_drive_count(cmd->kind))) {
        fprintf(CLI_RENDER_OUTPUT, "Invalid %s ID, expected 0-%d.\n", cmd->drive, media_drive_count(cmd->kind) - 1);
        return -1;
    }
    return id;
}

static void
cli_monitor_leftout(int left_out)
{
    /* List reasons why some files are missing from an image built from a folder or archive. */
    if (left_out & FAT_IMAGE_LEFT_OUT_SPACE)
        fprintf(CLI_RENDER_OUTPUT, "Some files were left out, as they don't fit on the image.\n");
    if (left_out & FAT_IMAGE_LEFT_OUT_ROOT)
        fprintf(CLI_RENDER_OUTPUT, "Some files were left out, as the top folder has too many files.\n");
    if (left_out & FAT_IMAGE_LEFT_OUT_READ)
        fprintf(CLI_RENDER_OUTPUT, "Some files were left out or are incomplete, as they could not be read.\n");
}

static void
cli_monitor_folderresult(int fat_result)
{
    /* Explain why an image could not be built from a folder or archive. */
    switch (fat_result) {
        case FAT_IMAGE_UNSUPPORTED:
            fprintf(CLI_RENDER_OUTPUT, "The drive does not support folders or archives.\n");
            break;

        case FAT_IMAGE_FULL:
            fprintf(CLI_RENDER_OUTPUT, "The folder or archive does not fit on the image.\n");
            break;

        case FAT_IMAGE_ROOT_FULL:
            fprintf(CLI_RENDER_OUTPUT, "The top folder has too many files.\n");
            break;

        case FAT_IMAGE_READ_ERROR:
            fprintf(CLI_RENDER_OUTPUT, "Could not read the folder or archive.\n");
            break;

        default:
            fprintf(CLI_RENDER_OUTPUT, "Could not build an image from the folder or archive.\n");
            break;
    }
}

static void
cli_monitor_mediaresult(media_result_t ret, media_status_t *status)
{
    /* Explain why a media command did nothing. */
    switch (ret) {
        case MEDIA_OK:
            if (status)
                cli_monitor_leftout(status->left_out);
            break;

        case MEDIA_ERR_INVALID:
            fprintf(CLI_RENDER_OUTPUT, "No such drive.\n");
            break;

        case MEDIA_ERR_NO_DEVICE:
            fprintf(CLI_RENDER_OUTPUT, "The drive is not attached.\n");
            break;

        case MEDIA_ERR_FOLDER:
            cli_monitor_folderresult(status ? status->fat_result : FAT_IMAGE_OK);
            break;

        case MEDIA_ERR_LOAD:
            fprintf(CLI_RENDER_OUTPUT, "Could not load the image.\n");
            break;

        case MEDIA_ERR_UNSUPPORTED:
            fprintf(CLI_RENDER_OUTPUT, "Not supported by this type of drive.\n");
            break;

        case MEDIA_ERR_NO_ADJACENT:
            fprintf(CLI_RENDER_OUTPUT, "There is no such image.\n");
            break;

        case MEDIA_ERR_PLAYLIST:
            fprintf(CLI_RENDER_OUTPUT, "Could not read the playlist, or it lists no images.\n");
            break;

        default:
            fprintf(CLI_RENDER_OUTPUT, "The operation failed.\n");
            break;
    }
}

static void
cli_monitor_mediaload(int argc, char **argv, const void *priv)
{
    /* Read media command information. */
    media_cmd_t *cmd = (media_cmd_t *) priv;

    /* Read and validate ID. */
    int id = cli_monitor_parsemediaid(cmd, argv[1]);
    if (id < 0)
        return;

    /* Read write protect flag. */
    int wp = (argc >= 3) && cli_monitor_parsebool(argv[3]);

    /* Validate file path. */
    wp = cli_monitor_parsefile(argv[2], cmd->allow_dir, wp);
    if (wp < 0)
        return;

    /* Provide feedback. */
    fprintf(CLI_RENDER_OUTPUT, "Inserting %simage into %s %d: %s\n",
            wp ? "write-protected " : "",
            cmd->drive, id,
            argv[2]);

    /* Mount image. */
    media_status_t status = { 0 };
    media_result_t ret    = media_mount(cmd->kind, id, argv[2], wp, &status);
    cli_monitor_mediaresult(ret, &status);
}

static void
cli_monitor_mediaload_nowp(int argc, char **argv, const void *priv)
{
    /* Read media command information. */
    media_cmd_t *cmd = (media_cmd_t *) priv;

    /* Read and validate ID. */
    int id = cli_monitor_parsemediaid(cmd, argv[1]);
    if (id < 0)
        return;

    /* Validate file path, unless this is a host CD-ROM drive. */
    if (((cmd->kind != MEDIA_CDROM) || strncmp(argv[2], "ioctl://", 8)) &&
        (cli_monitor_parsefile(argv[2], cmd->allow_dir, 1) < 0))
        return;

    /* Provide feedback. */
    fprintf(CLI_RENDER_OUTPUT, "Inserting image into %s %d: %s\n",
            cmd->drive, id, argv[2]);

    /* Mount image. */
    media_status_t status = { 0 };
    media_result_t ret    = media_mount(cmd->kind, id, argv[2], 0, &status);
    cli_monitor_mediaresult(ret, &status);
}

static void
cli_monitor_mediaeject(int argc, char **argv, const void *priv)
{
    /* Read media command information. */
    media_cmd_t *cmd = (media_cmd_t *) priv;

    /* Read and validate ID. */
    int id = cli_monitor_parsemediaid(cmd, argv[1]);
    if (id < 0)
        return;

    /* Provide feedback. */
    fprintf(CLI_RENDER_OUTPUT, "Ejecting image from %s %d.\n",
            cmd->drive, id);

    /* Eject image. */
    cli_monitor_mediaresult(media_eject(cmd->kind, id), NULL);
}

static const struct {
    const char  *name;
    media_kind_t kind;
} media_types[] = {
    // clang-format off
    { "cas",   MEDIA_CASSETTE  },
    { "cart",  MEDIA_CARTRIDGE },
    { "fdd",   MEDIA_FLOPPY    },
    { "cd",    MEDIA_CDROM     },
    { "rdisk", MEDIA_RDISK     },
    { "mo",    MEDIA_MO        },
    { "tape",  MEDIA_TAPE      },
    { "md",    MEDIA_MD        },
    { 0 }
    // clang-format on
};

static void
cli_monitor_mediastep(int argc, char **argv, const void *priv)
{
    /* Find drive type. */
    int type;
    for (type = 0; media_types[type].name; type++) {
        if (!stricmp(argv[1], media_types[type].name))
            break;
    }
    if (!media_types[type].name) {
        fprintf(CLI_RENDER_OUTPUT, "Invalid drive type, expected one of:");
        for (type = 0; media_types[type].name; type++)
            fprintf(CLI_RENDER_OUTPUT, " %s", media_types[type].name);
        fputc('\n', CLI_RENDER_OUTPUT);
        return;
    }

    /* Read and validate ID. */
    media_cmd_t cmd = { media_types[type].kind, 0, media_types[type].name };
    int         id  = cli_monitor_parsemediaid(&cmd, argv[2]);
    if (id < 0)
        return;

    /* Mount the previous or next image, or reload the last one. */
    int            dir    = *((const int *) priv);
    media_status_t status = { 0 };
    media_result_t ret    = dir ? media_step(cmd.kind, id, dir, &status) : media_reload(cmd.kind, id);

    /* Provide feedback. */
    if (ret == MEDIA_OK) {
        char path[MAX_IMAGE_PATH_LEN];
        fprintf(CLI_RENDER_OUTPUT, "Inserted image into %s %d: %s\n", cmd.drive, id, media_get_path(cmd.kind, id, path, sizeof(path)));
    }
    cli_monitor_mediaresult(ret, &status);
}

static void
cli_monitor_casload(int argc, char **argv, const void *priv)
{
    /* There is only one cassette deck, so add its ID. */
    char *new_argv[] = { argv[0], "0", argv[1], argv[2] };
    cli_monitor_mediaload(argc + 1, new_argv, priv);
}

static void
cli_monitor_caseject(int argc, char **argv, const void *priv)
{
    char *new_argv[] = { argv[0], "0" };
    cli_monitor_mediaeject(argc + 1, new_argv, priv);
}

enum {
    CASSETTE_PLAY = 0,
    CASSETTE_RECORD,
    CASSETTE_REWIND,
    CASSETTE_END
};

static void
cli_monitor_cassette_process(void *priv)
{
    /* The deck may have gone away in a hard reset. */
    if (!cassette)
        return;

    switch (*((int *) priv)) {
        case CASSETTE_PLAY:
        case CASSETTE_RECORD:
            pc_cas_set_mode(cassette, *((int *) priv) == CASSETTE_RECORD);
            break;

        case CASSETTE_REWIND:
            pc_cas_rewind(cassette);
            break;

        case CASSETTE_END:
            pc_cas_append(cassette);
            break;
    }
}

static void
cli_monitor_cassette(int argc, char **argv, const void *priv)
{
    static const char *actions[]  = { "play", "record", "rewind", "end" };
    static const char *feedback[] = { "Cassette set to play.", "Cassette set to record.", "Cassette rewound.", "Cassette forwarded to the end." };

    int action;
    for (action = 0; action < (sizeof(actions) / sizeof(actions[0])); action++) {
        if (!stricmp(argv[1], actions[action]))
            break;
    }
    if (action >= (sizeof(actions) / sizeof(actions[0]))) {
        fprintf(CLI_RENDER_OUTPUT, "Invalid action, expected play, record, rewind or end.\n");
        return;
    }

    if (!media_is_present(MEDIA_CASSETTE, 0)) {
        fprintf(CLI_RENDER_OUTPUT, "The drive is not attached.\n");
        return;
    } else if (media_is_empty(MEDIA_CASSETTE, 0)) {
        fprintf(CLI_RENDER_OUTPUT, "There is no cassette in the drive.\n");
        return;
    }

    runctl_call_wait(cli_monitor_cassette_process, &action);
    fprintf(CLI_RENDER_OUTPUT, "%s\n", feedback[action]);
}

static void
cli_monitor_cdmute(int argc, char **argv, const void *priv)
{
    /* Read and validate ID. */
    int id = cli_monitor_parsemediaid((media_cmd_t *) priv, argv[1]);
    if (id < 0)
        return;
    if (!media_is_present(MEDIA_CDROM, id)) {
        fprintf(CLI_RENDER_OUTPUT, "The drive is not attached.\n");
        return;
    }

    cdrom[id].sound_on ^= 1;
    sound_cd_thread_reset();
    media_changed(MEDIA_CDROM, id); /* save configuration and update UI */
    fprintf(CLI_RENDER_OUTPUT, "CD audio on drive %d %smuted.\n", id, cdrom[id].sound_on ? "un" : "");
}

/* These are large, and only used by the thread the monitor is on. */
static usb_port_info_t usb_ports[USB_PORTS_MAX];

static void
cli_monitor_usb(int argc, char **argv, const void *priv)
{
    /* Read action. */
    int plug = !stricmp(argv[1], "plug");
    if (!plug && stricmp(argv[1], "unplug")) {
        fprintf(CLI_RENDER_OUTPUT, "Invalid action, expected plug or unplug.\n");
        return;
    }

    /* Handle devices added through the machine's configuration. */
    for (int slot = 0; slot < USB_SLOTS; slot++) {
        if (!usb_slot_device(slot) || stricmp(argv[2], usb_slot_internal_name(slot)))
            continue;
        if (argc > 2) {
            fprintf(CLI_RENDER_OUTPUT, "Images can only be plugged into a port.\n");
            return;
        }
        usb_slot_want(slot, plug);
        config_save();
        fprintf(CLI_RENDER_OUTPUT, "%s USB device: %s\n", plug ? "Plugging" : "Unplugging", argv[2]);
        return;
    }

    /* Find port. */
    int port, ports = MIN(usb_ports_get(usb_ports, USB_PORTS_MAX), USB_PORTS_MAX);
    for (port = 0; port < ports; port++) {
        if (!stricmp(argv[2], usb_ports[port].label))
            break;
    }
    if (port >= ports) {
        fprintf(CLI_RENDER_OUTPUT, "No such USB port or device: %s\n", argv[2]);
        return;
    }

    /* Unplug flash drive. */
    char *label = usb_ports[port].label;
    if (!plug) {
        if (argc > 2) {
            fprintf(CLI_RENDER_OUTPUT, "No image is required to unplug.\n");
        } else if (usb_ports[port].state == USB_PORT_DEVICE) {
            fprintf(CLI_RENDER_OUTPUT, "Port %s has a device, unplug it by name instead.\n", label);
        } else {
            usb_port_flash_want(label, NULL, 0);
            config_save();
            fprintf(CLI_RENDER_OUTPUT, "Unplugging flash drive from USB port %s.\n", label);
        }
        return;
    }

    /* Validate port and image. */
    if (argc < 3) {
        fprintf(CLI_RENDER_OUTPUT, "An image is required to plug a flash drive.\n");
        return;
    } else if (usb_ports[port].state == USB_PORT_DEVICE) {
        fprintf(CLI_RENDER_OUTPUT, "Port %s is in use by a device.\n", label);
        return;
    }
    int wp = cli_monitor_parsefile(argv[3], 1, (argc >= 4) && cli_monitor_parsebool(argv[4]));
    if (wp < 0)
        return;
    char *path = argv[3];
    if (!strncmp(path, "wp://", 5))
        path += 5;

    /* Build an image if this is a folder or archive. */
    int left_out = 0;
    if (fat_image_is_source(path)) {
        int fat_result = usb_flash_prepare_folder(path, &left_out);
        if (fat_result != FAT_IMAGE_OK) {
            cli_monitor_folderresult(fat_result);
            return;
        }
    } else {
        FILE *f = plat_fopen64(path, "rb");
        if (f) {
            fseeko64(f, 0, SEEK_END);
            int valid = ftello64(f) >= 512;
            fclose(f);
            if (!valid) {
                fprintf(CLI_RENDER_OUTPUT, "Not a disk image: %s\n", path);
                return;
            }
        }
    }

    /* Plug flash drive. */
    usb_port_flash_want(label, path, wp);
    config_save();
    fprintf(CLI_RENDER_OUTPUT, "Plugging %sflash drive into USB port %s: %s\n", wp ? "write-protected " : "", label, path);
    cli_monitor_leftout(left_out);
}

static void
cli_monitor_pccard(int argc, char **argv, const void *priv)
{
    /* Read and validate socket. */
    int socket = (argv[2][0] | 0x20) - 'a';
    if (!pcmcia_slots_active()) {
        fprintf(CLI_RENDER_OUTPUT, "The emulated machine has no PC Card sockets.\n");
        return;
    } else if (argv[2][1] || (socket < 0) || (socket >= PCMCIA_SOCKETS)) {
        fprintf(CLI_RENDER_OUTPUT, "Invalid PC Card socket, expected a-%c.\n", 'a' + PCMCIA_SOCKETS - 1);
        return;
    }

    if (!stricmp(argv[1], "eject")) {
        pcmcia_request_card(socket, 0);
        fprintf(CLI_RENDER_OUTPUT, "Ejecting card from PC Card socket %c.\n", 'a' + socket);
    } else if (!stricmp(argv[1], "insert")) {
        /* List available cards if this one is not valid. */
        int type = (argc >= 3) ? pcmcia_card_get_from_internal_name(argv[3]) : 0;
        if (type <= 0) {
            fprintf(CLI_RENDER_OUTPUT, "Invalid PC Card, expected one of:\n");
            for (type = 1; type < pcmcia_card_count(); type++)
                fprintf(CLI_RENDER_OUTPUT, "  %s - %s\n", pcmcia_card_get_internal_name(type), pcmcia_card_get_name(type));
            return;
        }
        pcmcia_request_card(socket, type);
        fprintf(CLI_RENDER_OUTPUT, "Inserting card into PC Card socket %c: %s\n", 'a' + socket, pcmcia_card_get_name(type));
    } else if (!stricmp(argv[1], "cf")) {
        /* Validate file path. */
        if (argc < 3) {
            fprintf(CLI_RENDER_OUTPUT, "An image is required to insert a CompactFlash card.\n");
            return;
        }
        int wp = cli_monitor_parsefile(argv[3], 0, (argc >= 4) && cli_monitor_parsebool(argv[4]));
        if (wp < 0)
            return;
        char *path = argv[3];
        if (!strncmp(path, "wp://", 5))
            path += 5;

        if (!pcmcia_cf_insert_image(socket, path, wp)) {
            fprintf(CLI_RENDER_OUTPUT, "Could not load the image.\n");
            return;
        }
        fprintf(CLI_RENDER_OUTPUT, "Inserting %sCompactFlash card into PC Card socket %c: %s\n", wp ? "write-protected " : "", 'a' + socket, path);
    } else {
        fprintf(CLI_RENDER_OUTPUT, "Invalid action, expected insert, cf or eject.\n");
        return;
    }
    config_save();
}

static int
cli_monitor_netpresent(int id)
{
    /* PC Card sockets come after the regular cards. */
    if (id < NET_CARD_MAX)
        return network_dev_available(id);
    else
        return pcmcia_enabled && pcmcia_card_is_network(pcmcia_card_type[id - NET_CARD_MAX]);
}

static void
cli_monitor_net(int argc, char **argv, const void *priv)
{
    /* Read and validate ID. */
    int id;
    if ((sscanf(argv[1], "%d", &id) != 1) || (id < 0) || (id >= NET_CONF_MAX) || !cli_monitor_netpresent(id)) {
        fprintf(CLI_RENDER_OUTPUT, "No such network card, use the status command to list them.\n");
        return;
    }

    int connect = cli_monitor_parsebool(argv[2]);
    network_connect(id, connect);
    ui_sb_update_icon_state(SB_NETWORK | id, !connect);
    config_save();
    fprintf(CLI_RENDER_OUTPUT, "Network card %d %sconnected.\n", id, connect ? "" : "dis");
}

static void
cli_monitor_sendkey(int argc, char **argv, const void *priv)
{
    /* Parse key combination. */
    char     ch, sch, *p = argv[1];
    uint8_t  modifier = 0;
    uint16_t code     = 0;
    int      j;
    for (int i = 0;; i++) {
        /* We don't care about non-separator characters. */
        ch = argv[1][i];
        if ((ch != '\0') && (ch != ' ') && (ch != '-') && (ch != '+') && (ch != ',') && (ch != ';') && (ch != '_') && (ch != ':'))
            continue;

        /* Terminate this key name here. */
        argv[1][i] = '\0';

        /* Parse this key name. */
        if (!p[0]) { /* blank */
            /* Treat the separator as a character. (ctrl-- = ctrl + -) */
            argv[1][i] = sch = ch;
            goto separator;
        } else if (!p[1]) { /* single character */
            sch = p[0];

            /* Lowercase letters. */
            if ((sch >= 'A') && (sch <= 'Z'))
                sch += 32;

separator: /* Search lookup table. */
            if ((sch < (sizeof(ascii_seqs) / sizeof(ascii_seqs[0]))) && ascii_seqs[(uint8_t) sch]) {
                /* Set keycode. */
                code = ascii_seqs[(uint8_t) sch];
            } else {
                /* No match. */
                fprintf(CLI_RENDER_OUTPUT, "Unknown key: %c\n", sch);
                return;
            }
        } else if (!stricmp(p, "ctrl") || !stricmp(p, "control")) { /* modifiers */
            modifier |= VT_CTRL;
        } else if (!stricmp(p, "shift")) {
            modifier |= VT_SHIFT;
        } else if (!stricmp(p, "alt")) {
            modifier |= VT_ALT;
        } else if (!stricmp(p, "win") || !stricmp(p, "windows") || !stricmp(p, "meta")) {
            modifier |= VT_META;
        } else { /* other */
            /* Search named sequences. */
            for (j = 0; named_seqs[j].name; j++) {
                /* Move on if this sequence doesn't match. */
                if (stricmp(p, named_seqs[j].name))
                    continue;

                /* Set keycode and stop search. */
                code = named_seqs[j].code;
                break;
            }

            if (!code) {
                /* No match. */
                fprintf(CLI_RENDER_OUTPUT, "Unknown key: %s\n", p);
                return;
            }
        }

        /* Convert key name to sentence case for display purposes. */
        if (p[0]) {
            if ((p[0] >= 'a') && (p[0] <= 'z'))
                p[0] -= 32;
            for (j = 1; p[j]; j++) {
                sch = p[j];
                if ((sch >= 'A') && (sch <= 'Z'))
                    p[j] += 32;
            }
        }

        /* Stop if we've reached a termination key or the end. */
        if (code || (ch == '\0')) {
            argv[1][i] = '\0';
            break;
        }

        /* Restore separator and start the next key name. */
        argv[1][i] = '+';
        p          = &argv[1][i + 1];
    }

    /* Send key combination. */
    cli_input_send(code, modifier | VT_KEY_DOWN | VT_KEY_UP);
    fprintf(CLI_RENDER_OUTPUT, "Key combination sent: %s\n", argv[1]);
}

static void
cli_monitor_type(int argc, char **argv, const void *priv)
{
    /* Send individual keys. */
    char     ch;
    uint16_t code;
    int      utf8_warned = 0;
    for (int i = 0; argv[1][i]; i++) {
        /* Ignore and warn about UTF-8 sequences. */
        ch = argv[1][i];
        if (ch & 0x80) {
            if (!utf8_warned) {
                utf8_warned = 1;
                fprintf(CLI_RENDER_OUTPUT, "Ignoring UTF-8 characters.\n");
            }
            continue;
        }

        /* Convert character to keycode. */
        if (ch < (sizeof(ascii_seqs) / sizeof(ascii_seqs[0])))
            code = ascii_seqs[(uint8_t) ch];
        else
            code = 0;

        /* Convert Ctrl+letter codes. */
        if (!code && (ch <= 0x1a))
            code = ascii_seqs['`' + ch];

        /* Send key if a table match was found, otherwise warn about unknown keys. */
        if (code)
            cli_input_send(code, VT_KEY_DOWN | VT_KEY_UP);
        else
            fprintf(CLI_RENDER_OUTPUT, "Ignoring unknown key: %c\n", ch);
    }
}

static void
cli_monitor_hardreset(int argc, char **argv, const void *priv)
{
    fprintf(CLI_RENDER_OUTPUT, "Hard resetting emulated machine.\n");
    pc_reset_hard();
}

static void
cli_monitor_pause(int argc, char **argv, const void *priv)
{
    run_status_t st;
    runctl_status(&st);
    if (!runctl_can_toggle_pause(&st)) {
        fprintf(CLI_RENDER_OUTPUT, "Pause is controlled by automation or the debugger.\n");
        return;
    }

    runctl_toggle_pause();
    fprintf(CLI_RENDER_OUTPUT, "Emulated machine %spaused.\n", runctl_paused() ? "" : "un");
}

static void
cli_monitor_fastfwd(int argc, char **argv, const void *priv)
{
    run_status_t st;
    runctl_status(&st);
    if (!runctl_can_toggle_fast_forward(&st)) {
        fprintf(CLI_RENDER_OUTPUT, "Fast forward is controlled by automation.\n");
        return;
    }

    runctl_toggle_fast_forward();
    fprintf(CLI_RENDER_OUTPUT, "Emulated machine %sfast forwarded.\n", (runctl_mode() == RUN_MODE_FAST) ? "" : "no longer ");
}

static void
cli_monitor_fullscreen(int argc, char **argv, const void *priv)
{
    video_fullscreen ^= 1;
#ifdef USE_SDL_UI
    extern int fullscreen_pending;
    fullscreen_pending = 1;
#endif
    fprintf(CLI_RENDER_OUTPUT, "Fullscreen mode %s.\n", video_fullscreen ? "entered" : "exited");
}

static void
cli_monitor_screenshot_hook(char *path, uint32_t *buf, int start_x, int start_y, int w, int h, int row_len)
{
    /* This hook should only be called once. */
    screenshot_hook = NULL;

    /* Print screenshot path. */
    fprintf(CLI_RENDER_OUTPUT, "Saved screenshot to: %s\n", path);

#ifdef USE_CLI
    /* Render screenshot if supported by the terminal. */
    cli_render_process_screenshot(path, buf, start_x, start_y, w, h, row_len);
#endif

    /* Allow monitor thread to proceed. */
    thread_set_event(screenshot_event);
}

static void
cli_monitor_screenshot_request(monitor_t *monitor, void *priv)
{
    if (monitor->flags & VIDEO_MONITOR_SCREENSHOT)
        monitor->mon_screenshots_raw++;
}

static void
cli_monitor_screenshot(int argc, char **argv, const void *priv)
{
    /* Set up screenshot hook. */
    screenshot_event = thread_create_event();
    screenshot_hook  = cli_monitor_screenshot_hook;

    /* Take raw screenshot. */
    startblit();
    video_monitor_for_each(cli_monitor_screenshot_request, NULL);
    endblit();
    device_force_redraw();

    /* Wait for the hook. */
    thread_wait_event(screenshot_event, -1);
    thread_destroy_event(screenshot_event);
}

static void
cli_monitor_power_process(void *priv)
{
    machine_power_button_press();
}

static void
cli_monitor_power(int argc, char **argv, const void *priv)
{
    if (machine_power_button_type() < 0) {
        fprintf(CLI_RENDER_OUTPUT, "The emulated machine has no power button.\n");
        return;
    }

    runctl_call_wait(cli_monitor_power_process, NULL);
    fprintf(CLI_RENDER_OUTPUT, "Power button pressed.\n");
}

static void
cli_monitor_setup(int argc, char **argv, const void *priv)
{
    if (!machine_pc98_has_setup_menu(machine)) {
        fprintf(CLI_RENDER_OUTPUT, "Only supported on PC-98 machines with a setup menu.\n");
        return;
    }

    fprintf(CLI_RENDER_OUTPUT, "Hard resetting emulated machine into its setup menu.\n");
    machine_pc98_hard_reset_setup();
}

static void
cli_monitor_nmi_process(void *priv)
{
    nmi_raise();
}

static void
cli_monitor_nmi(int argc, char **argv, const void *priv)
{
    runctl_call_wait(cli_monitor_nmi_process, NULL);
    fprintf(CLI_RENDER_OUTPUT, "Non-maskable interrupt raised.\n");
}

static void
cli_monitor_turbo(int argc, char **argv, const void *priv)
{
    if (!cpu_turbo_button_available()) {
        fprintf(CLI_RENDER_OUTPUT, "The emulated machine has no turbo button.\n");
        return;
    }

    cpu_turbo_button_set(!cpu_turbo_button_get());
    fprintf(CLI_RENDER_OUTPUT, "Turbo %sabled.\n", cpu_turbo_button_get() ? "en" : "dis");
}

static void
cli_monitor_interpreter(int argc, char **argv, const void *priv)
{
    if (!cpu_use_dynarec) {
        fprintf(CLI_RENDER_OUTPUT, "The dynamic recompiler is not enabled on this machine.\n");
        return;
    }

    cpu_force_interpreter ^= 1;
    ui_update_force_interpreter();
    fprintf(CLI_RENDER_OUTPUT, "Interpreter %sforced.\n", cpu_force_interpreter ? "" : "no longer ");
}

static void
cli_monitor_mute(int argc, char **argv, const void *priv)
{
    sound_muted ^= 1;
    config_save();
    fprintf(CLI_RENDER_OUTPUT, "Sound %smuted.\n", sound_muted ? "" : "un");
}

static void
cli_monitor_volume(int argc, char **argv, const void *priv)
{
    if (argc >= 1) {
        int gain;
        if ((sscanf(argv[1], "%d", &gain) != 1) || (gain < -18) || (gain > 18)) {
            fprintf(CLI_RENDER_OUTPUT, "Invalid gain, expected -18 to 18.\n");
            return;
        }
        sound_gain = gain;
        config_save();
    }
    fprintf(CLI_RENDER_OUTPUT, "Sound gain is %+d dB%s.\n", sound_gain, sound_muted ? " (muted)" : "");
}

static void
cli_monitor_midi(int argc, char **argv, const void *priv)
{
    static const struct {
        const char *name, *feedback;
        int         cmd;
    } midi_cmds[] = {
        // clang-format off
        { "gm",   "Sent General MIDI reset.", MIDI_CMD_GM_ON         },
        { "gs",   "Sent GS reset.",           MIDI_CMD_GS_RESET      },
        { "xg",   "Sent XG reset.",           MIDI_CMD_XG_ON         },
        { "mt32", "Sent MT-32 reset.",        MIDI_CMD_MT32_RESET    },
        { "off",  "Turned all notes off.",    MIDI_CMD_ALL_NOTES_OFF },
        { 0 }
        // clang-format on
    };

    for (int i = 0; midi_cmds[i].name; i++) {
        if (stricmp(argv[1], midi_cmds[i].name))
            continue;
        if (midi_output_device_current <= 0) {
            fprintf(CLI_RENDER_OUTPUT, "There is no MIDI output device.\n");
            return;
        }
        runctl_sync_pause();
        midi_out_send_command(midi_cmds[i].cmd);
        runctl_sync_resume();
        fprintf(CLI_RENDER_OUTPUT, "%s\n", midi_cmds[i].feedback);
        return;
    }
    fprintf(CLI_RENDER_OUTPUT, "Invalid action, expected gm, gs, xg, mt32 or off.\n");
}

static void
cli_monitor_status(int argc, char **argv, const void *priv)
{
    /* Print machine status. */
    fprintf(CLI_RENDER_OUTPUT, "Machine: %s\n", machine_getname(machine));
    fprintf(CLI_RENDER_OUTPUT, "State: %s, %d%% speed%s\n", runctl_paused() ? "paused" : "running", runctl_speed(),
            (runctl_mode() == RUN_MODE_FAST) ? ", fast forward" : "");
    if (cpu_turbo_button_available())
        fprintf(CLI_RENDER_OUTPUT, "Turbo: %s\n", cpu_turbo_button_get() ? "on" : "off");
    fprintf(CLI_RENDER_OUTPUT, "Sound: %+d dB%s\n", sound_gain, sound_muted ? ", muted" : "");

    /* Print drives. */
    char path[MAX_IMAGE_PATH_LEN];
    for (int type = 0; media_types[type].name; type++) {
        media_kind_t kind = media_types[type].kind;
        for (int id = 0; id < media_drive_count(kind); id++) {
            if (!media_is_present(kind, id))
                continue;
            int empty = media_is_empty(kind, id);
            fprintf(CLI_RENDER_OUTPUT, "%s %d: %s%s%s\n", media_types[type].name, id,
                    empty ? "(empty)" : media_get_path(kind, id, path, sizeof(path)),
                    (!empty && media_is_write_protected(kind, id)) ? " (write-protected)" : "",
                    ((kind == MEDIA_CDROM) && !cdrom[id].sound_on) ? " (muted)" : "");
        }
    }

    /* Print USB devices and ports. */
    for (int slot = 0; slot < USB_SLOTS; slot++) {
        if (!usb_slot_device(slot))
            continue;
        const char *name = usb_slot_name(slot);
        fprintf(CLI_RENDER_OUTPUT, "usb %s: %s%s\n", usb_slot_internal_name(slot), name ? name : usb_slot_device(slot)->name,
                usb_slot_requested(slot) ? "" : " (unplugged)");
    }
    int ports = MIN(usb_ports_get(usb_ports, USB_PORTS_MAX), USB_PORTS_MAX);
    for (int port = 0; port < ports; port++) {
        usb_port_info_t *info = &usb_ports[port];
        fprintf(CLI_RENDER_OUTPUT, "usb %s: %s%s\n", info->label,
                (info->state == USB_PORT_FLASH) ? info->image : ((info->state == USB_PORT_DEVICE) ? info->name : ((info->state == USB_PORT_OFF) ? "(off)" : "(empty)")),
                ((info->state == USB_PORT_FLASH) && info->wp) ? " (write-protected)" : "");
    }

    /* Print PC Card sockets. */
    if (pcmcia_slots_active()) {
        for (int socket = 0; socket < PCMCIA_SOCKETS; socket++) {
            const char *name = pcmcia_socket_card_name(socket);
            fprintf(CLI_RENDER_OUTPUT, "pccard %c: %s\n", 'a' + socket, name ? name : "(empty)");
        }
    }

    /* Print network cards. */
    for (int id = 0; id < NET_CONF_MAX; id++) {
        if (cli_monitor_netpresent(id))
            fprintf(CLI_RENDER_OUTPUT, "net %d: %s, %sconnected\n", id,
                    (id < NET_CARD_MAX) ? network_card_getdevice(net_cards_conf[id].device_num)->name : pcmcia_card_get_name(pcmcia_card_type[id - NET_CARD_MAX]),
                    network_is_connected(id) ? "" : "dis");
    }
}

static void
cli_monitor_version(int argc, char **argv, const void *priv)
{
    fputs(
        EMU_NAME " v" EMU_VERSION_FULL
#ifdef EMU_GIT_HASH
                 " [" EMU_GIT_HASH "]"
#endif
                 " ["
#if defined(__aarch64__) || defined(_M_ARM64)
                 "arm64, "
#elif defined(__x86_64) || defined(__x86_64__) || defined(__amd64) || defined(_M_X64)
                 "x86_64, "
#endif
#ifdef USE_DYNAREC
                 "dynarec"
#else
                 "no dynarec"
#endif
                 "]\n\n"
                 "An emulator of old computers\n"
                 "Authors: Miran Grča (OBattler), RichardG867, Jasmine Iwanek, TC1995, coldbrewed, Teemu Korhonen (Manaatti), "
                 "Joakim L. Gilje, Adrien Moulin (elyosh), Daniel Balsom (gloriouscow), Cacodemon345, Fred N. van Kempen (waltje), "
                 "Tiseno100, reenigne, and others.\n"
                 "With previous core contributions from Sarah Walker, leilei, JohnElliott, greatpsycho, and others.\n\n"
                 "Released under the GNU General Public License version 2 or later. See LICENSE for more information.\n",
        CLI_RENDER_OUTPUT);
}

static void
cli_monitor_exit(int argc, char **argv, const void *priv)
{
    fprintf(CLI_RENDER_OUTPUT, "Exiting.\n");
    do_stop();
}

static void cli_monitor_help(int argc, char **argv, const void *priv);

enum {
    MONITOR_CATEGORY_MEDIALOAD = 0,
    MONITOR_CATEGORY_MEDIAEJECT,
    MONITOR_CATEGORY_INPUT,
    MONITOR_CATEGORY_DEVICES,
    MONITOR_CATEGORY_EMULATOR,
    MONITOR_CATEGORY_HIDDEN
};

static const struct {
    const char *name, *helptext, **args;
    uint8_t     args_min, args_max, flags, category;
    void (*handler)(int argc, char **argv, const void *priv);
    const void *priv;
} commands[] = {
    { .name     = "fddload",
     .helptext = "Load floppy disk image <filename> into drive <id>.\n[wp] enables write protection when set to 1.",
     .args     = (const char *[]) { "id", "filename", "wp" },
     .args_min = 2,
     .args_max = 3,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload,
     .priv     = &(const media_cmd_t) { MEDIA_FLOPPY, 1, "floppy drive" } },
    { .name     = "cdload",
     .helptext = "Load CD-ROM image <filename> into drive <id>.",
     .args     = (const char *[]) { "id", "filename" },
     .args_min = 2,
     .args_max = 2,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload_nowp,
     .priv     = &(const media_cmd_t) { MEDIA_CDROM, 1, "CD-ROM drive" } },
    { .name     = "rdiskload",
     .helptext = "Load removable disk image <filename> into drive <id>.\n[wp] enables write protection when set to 1.",
     .args     = (const char *[]) { "id", "filename", "wp" },
     .args_min = 2,
     .args_max = 3,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload,
     .priv     = &(const media_cmd_t) { MEDIA_RDISK, 1, "removable disk drive" } },
    { .name     = "moload",
     .helptext = "Load MO disk image <filename> into drive <id>.\n[wp] enables write protection when set to 1.",
     .args     = (const char *[]) { "id", "filename", "wp" },
     .args_min = 2,
     .args_max = 3,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload,
     .priv     = &(const media_cmd_t) { MEDIA_MO, 1, "MO drive" } },
    { .name     = "tapeload",
     .helptext = "Load tape image <filename> into drive <id>.\n[wp] enables write protection when set to 1.",
     .args     = (const char *[]) { "id", "filename", "wp" },
     .args_min = 2,
     .args_max = 3,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload,
     .priv     = &(const media_cmd_t) { MEDIA_TAPE, 0, "tape drive" } },
    { .name     = "cartload",
     .helptext = "Load cartridge image <filename> into slot <id>.",
     .args     = (const char *[]) { "id", "filename" },
     .args_min = 2,
     .args_max = 2,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload_nowp,
     .priv     = &(const media_cmd_t) { MEDIA_CARTRIDGE, 0, "cartridge slot" } },
    { .name     = "mdload",
     .helptext = "Load MD DATA image <filename> into drive <id>.\n[wp] enables write protection when set to 1.",
     .args     = (const char *[]) { "id", "filename", "wp" },
     .args_min = 2,
     .args_max = 3,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediaload,
     .priv     = &(const media_cmd_t) { MEDIA_MD, 0, "MD DATA drive" } },
    { .name     = "casload",
     .helptext = "Load cassette image <filename>.\n[wp] enables write protection when set to 1.",
     .args     = (const char *[]) { "filename", "wp" },
     .args_min = 1,
     .args_max = 2,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_casload,
     .priv     = &(const media_cmd_t) { MEDIA_CASSETTE, 0, "cassette deck" } },
    { .name     = "next",
     .helptext = "Load the next image of a set into drive <id>.\n<type> is cas, cart, fdd, cd, rdisk, mo, tape or md.",
     .args     = (const char *[]) { "type", "id" },
     .args_min = 2,
     .args_max = 2,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediastep,
     .priv     = &(const int) { 1 } },
    { .name     = "previous",
     .helptext = "Load the previous image of a set into drive <id>.\n<type> is cas, cart, fdd, cd, rdisk, mo, tape or md.",
     .args     = (const char *[]) { "type", "id" },
     .args_min = 2,
     .args_max = 2,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediastep,
     .priv     = &(const int) { -1 } },
    { .name     = "reload",
     .helptext = "Load the last ejected image back into drive <id>.\n<type> is cas, cart, fdd, cd, rdisk, mo, tape or md.",
     .args     = (const char *[]) { "type", "id" },
     .args_min = 2,
     .args_max = 2,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIALOAD,
     .handler  = cli_monitor_mediastep,
     .priv     = &(const int) { 0 } },

    { .name     = "fddeject",
     .helptext = "Eject disk from floppy drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_FLOPPY, 0, "floppy drive" } },
    { .name     = "cdeject",
     .helptext = "Eject disc from CD-ROM drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_CDROM, 1, "CD-ROM drive" } },
    { .name     = "rdiskeject",
     .helptext = "Eject disk from removable disk drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_RDISK, 0, "removable disk drive" } },
    { .name     = "moeject",
     .helptext = "Eject disk from MO drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_MO, 0, "MO drive" } },
    { .name     = "tapeeject",
     .helptext = "Eject tape from tape drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_TAPE, 0, "tape drive" } },
    { .name     = "carteject",
     .helptext = "Eject cartridge from slot <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_CARTRIDGE, 0, "cartridge slot" } },
    { .name     = "mdeject",
     .helptext = "Eject disc from MD DATA drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_mediaeject,
     .priv     = &(const media_cmd_t) { MEDIA_MD, 0, "MD DATA drive" } },
    { .name     = "caseject",
     .helptext = "Eject cassette.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_MEDIAEJECT,
     .handler  = cli_monitor_caseject,
     .priv     = &(const media_cmd_t) { MEDIA_CASSETTE, 0, "cassette deck" } },
    {
     .name     = "sendkey",
     .helptext = "Send key combination <combo>.",
     .args     = (const char *[]) { "combo" },
     .args_min = 1,
     .flags    = MONITOR_CMD_UNBOUNDED,
     .category = MONITOR_CATEGORY_INPUT,
     .handler  = cli_monitor_sendkey,
     },
    {
     .name     = "type",
     .helptext = "Type <text> on the keyboard.",
     .args     = (const char *[]) { "text" },
     .args_min = 1,
     .flags    = MONITOR_CMD_UNBOUNDED | MONITOR_CMD_NOQUOTE,
     .category = MONITOR_CATEGORY_INPUT,
     .handler  = cli_monitor_type,
     },

    { .name     = "cassette",
     .helptext = "Control the cassette deck.\n<action> is play, record, rewind or end.",
     .args     = (const char *[]) { "action" },
     .args_min = 1,
     .args_max = 1,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_cassette },
    { .name     = "usb",
     .helptext = "Plug or unplug USB devices.\nplug <port> <filename> [wp] plugs a flash drive with an image or folder.\nunplug <port> unplugs a flash drive.\nplug <device> and unplug <device> control devices from the machine's settings.\nUse the status command to list ports and devices.",
     .args     = (const char *[]) { "action", "port", "filename", "wp" },
     .args_min = 2,
     .args_max = 4,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_usb },
    { .name     = "pccard",
     .helptext = "Insert or eject PC Cards.\ninsert <socket> <card> inserts a card. Leave <card> out to list all cards.\ncf <socket> <filename> [wp] inserts a CompactFlash card with an image.\neject <socket> ejects a card.",
     .args     = (const char *[]) { "action", "socket", "card", "wp" },
     .args_min = 2,
     .args_max = 4,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_pccard },
    { .name     = "net",
     .helptext = "Connect or disconnect network card <id>.\n<state> is on or off.",
     .args     = (const char *[]) { "id", "state" },
     .args_min = 2,
     .args_max = 2,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_net },
    { .name     = "cdmute",
     .helptext = "Mute or unmute audio from CD-ROM drive <id>.",
     .args     = (const char *[]) { "id" },
     .args_min = 1,
     .args_max = 1,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_cdmute,
     .priv     = &(const media_cmd_t) { MEDIA_CDROM, 0, "CD-ROM drive" } },
    { .name     = "mute",
     .helptext = "Mute or unmute sound.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_mute },
    { .name     = "volume",
     .helptext = "Show or set the sound gain.\n[gain] is -18 to 18 dB.",
     .args     = (const char *[]) { "gain" },
     .args_max = 1,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_volume },
    { .name     = "midi",
     .helptext = "Control the MIDI output device.\n<action> is gm, gs, xg or mt32 to send a reset, or off to turn all notes off.",
     .args     = (const char *[]) { "action" },
     .args_min = 1,
     .args_max = 1,
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_DEVICES,
     .handler  = cli_monitor_midi },

    { .name     = "status",
     .helptext = "Show the status of the emulated machine, drives and devices.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_status },
    { .name     = "hardreset",
     .helptext = "Hard reset the emulated machine.",
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_hardreset },
    { .name     = "power",
     .helptext = "Press the power button.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_power },
    { .name     = "setup",
     .helptext = "Hard reset a PC-98 machine into its setup menu.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_setup },
    { .name     = "nmi",
     .helptext = "Raise a non-maskable interrupt.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_nmi },
    { .name     = "turbo",
     .helptext = "Press the turbo button.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_turbo },
    { .name     = "interpreter",
     .helptext = "Force or stop forcing the interpreter over the dynamic recompiler.",
     .flags    = MONITOR_CMD_LOWPRIO,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_interpreter },
    { .name     = "pause",
     .helptext = "Pause or unpause the emulated machine.",
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_pause },
    { .name     = "fastfwd",
     .helptext = "Fast forward the emulated machine.",
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_fastfwd },
    { .name     = "fullscreen",
     .helptext = "Enter or exit fullscreen mode.",
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_fullscreen },
    { .name     = "screenshot",
     .helptext = "Take a screenshot.",
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_screenshot },
    { .name     = "version",
     .helptext = "Show version and license information.",
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_version },
    { .name     = "exit",
     .helptext = "Exit " EMU_NAME ".",
     .flags    = MONITOR_CMD_EXIT,
     .category = MONITOR_CATEGORY_EMULATOR,
     .handler  = cli_monitor_exit },
#ifdef USE_CLI
    { .name     = "back",
     .helptext = "Return to the screen.",
     .flags    = MONITOR_CMD_EXIT,
     .category = MONITOR_CATEGORY_EMULATOR },
#endif

    { .name     = "help",
     .helptext = "List all commands, or show detailed usage for <command>.",
     .args     = (const char *[]) { "command" },
     .args_max = 1,
     .category = MONITOR_CATEGORY_HIDDEN,
     .handler  = cli_monitor_help },
    { 0 }
};

static void
cli_monitor_printargs(int cmd)
{
    /* Make sure this is a valid command. */
    if ((cmd >= (sizeof(commands) / sizeof(commands[0]))) || !commands[cmd].name)
        return;

    /* Output command name. */
    fputs(commands[cmd].name, CLI_RENDER_OUTPUT);

    /* Determine argument count. */
    if (!commands[cmd].args)
        return;
    int max_args = (commands[cmd].flags & MONITOR_CMD_UNBOUNDED) ? 1 : commands[cmd].args_max;

    /* Output argument names. */
    for (int arg = 0; (arg < max_args) && commands[cmd].args[arg]; arg++) {
        if (arg < commands[cmd].args_min)
            fprintf(CLI_RENDER_OUTPUT, " <%s>", commands[cmd].args[arg]);
        else
            fprintf(CLI_RENDER_OUTPUT, " [%s]", commands[cmd].args[arg]);
    }
}

static void
cli_monitor_helptext(int cmd, int limit)
{
    /* Output nothing if the command has no helptext. */
    if (!commands[cmd].helptext)
        return;

    /* Copy the command's helptext. */
    char *buf = strdup(commands[cmd].helptext), *p = buf, ch;
    if (!buf)
        return;

    /* Print each helptext line. */
    for (int i = 0;; i++) {
        /* We don't care about non-termination characters. */
        ch = buf[i];
        if ((ch != '\n') && (ch != '\0'))
            continue;

        /* Remove trailing period if this is a single-line helptext. */
        if ((limit == 1) && (i > 0) && (buf[i - 1] == '.'))
            buf[i - 1] = '\0';

        /* Terminate this line here and print it. */
        buf[i] = '\0';
        fprintf(CLI_RENDER_OUTPUT, "%c %s\n", (p == buf) ? '-' : ' ', p);

        /* Stop if we've reached the line limit or the helptext's end. */
        if ((--limit == 0) || (ch == '\0'))
            break;

        /* Start the next line. */
        p = &buf[i + 1];
    }

    /* Clean up. */
    free(buf);
}

static void
cli_monitor_usage(int cmd)
{
    cli_monitor_printargs(cmd);
    fprintf(CLI_RENDER_OUTPUT, "\n");
    cli_monitor_helptext(cmd, 0);
}

static int
cli_monitor_getcmd(const char *name)
{
    /* Go through the command list. */
    size_t cmd_len = strlen(name), cmd_count = 0;
    int    cmd, first_cmd                    = -1;
    for (cmd = 0; commands[cmd].name; cmd++) {
        /* Check if the command name matches. */
        if (!strnicmp(name, commands[cmd].name, cmd_len)) {
            /* An exact match is never ambiguous. */
            if (!commands[cmd].name[cmd_len])
                return cmd;

            /* Store the first found command, giving priority to the ones without the low priority flag. */
            int lowprio = commands[cmd].flags & MONITOR_CMD_LOWPRIO;
            if ((first_cmd < 0) || (!lowprio && (commands[first_cmd].flags & MONITOR_CMD_LOWPRIO))) {
                first_cmd = cmd;
                cmd_count = 1;
            } else if (lowprio == (commands[first_cmd].flags & MONITOR_CMD_LOWPRIO)) {
                cmd_count++;
            }
        }
    }

    /* Handle ambiguous commands. */
    if (cmd_count > 1) {
        /* Output list of ambiguous commands. */
        fprintf(CLI_RENDER_OUTPUT, "Ambiguous command: ");
        for (cmd = 0; commands[cmd].name; cmd++) {
            if (!strnicmp(name, commands[cmd].name, cmd_len)) {
                if (cmd_count) {
                    cmd_count = 0;
                    fputs(commands[cmd].name, CLI_RENDER_OUTPUT);
                } else {
                    fprintf(CLI_RENDER_OUTPUT, ", %s", commands[cmd].name);
                }
            }
        }
        fputc('\n', CLI_RENDER_OUTPUT);

        /* Inform callers that this was an ambiguous command. */
        return -1;
    } else if (first_cmd > -1) {
        /* Take the first/only found command. */
        return first_cmd;
    } else {
        /* Take the final dummy command. */
        return cmd;
    }
}

static void
cli_monitor_help(int argc, char **argv, const void *priv)
{
    /* Print help for a specific command if one was provided. */
    int cmd;
    if (argv[1] && argv[1][0]) {
        cmd = cli_monitor_getcmd(argv[1]);
        if (cmd < 0) {
            return;
        } else if (commands[cmd].name) {
            cli_monitor_usage(cmd);
            return;
        }
        fprintf(CLI_RENDER_OUTPUT, "Unknown command: %s\n", argv[1]);
        return;
    }

    /* List all commands. */
    int category = 0;
    for (cmd = 0; commands[cmd].name; cmd++) {
        /* Don't list commands with no helptext or hidden commands. */
        if (!commands[cmd].helptext || (commands[cmd].category == MONITOR_CATEGORY_HIDDEN))
            continue;

        /* Print blank line if this is a new category. */
        if (commands[cmd].category != category) {
            category = commands[cmd].category;
            fprintf(CLI_RENDER_OUTPUT, "\n");
        }

        /* Print arguments and single-line helptext. */
        cli_monitor_printargs(cmd);
        fputc(' ', CLI_RENDER_OUTPUT);
        cli_monitor_helptext(cmd, 1);
    }
}

void
cli_monitor_thread(void *priv)
{
    /* The monitor should only be available if both stdin and output are not redirected. */
    if (!isatty(fileno(stdin)) || !isatty(fileno(CLI_RENDER_OUTPUT)))
        return;

    if (first_run) {
        first_run = 0;
        fprintf(CLI_RENDER_OUTPUT, EMU_NAME " monitor console.\n");
    }

    char buf[4096], *line = NULL, *argv[8],
                    ch, in_quote;
    int  argc, end, i, j, cmd, arg_start;

    /* Read and process commands. */
    while (!feof(stdin)) {
        /* Read line. */
#ifndef _WIN32
        if (readline) {
            line = readline("(" EMU_NAME ") ");
        } else
#endif
        {
            fprintf(CLI_RENDER_OUTPUT, "(" EMU_NAME ") ");
            line = fgets(buf, sizeof(buf), stdin);
        }
        if (!line)
            continue;

        /* Remove trailing newline characters. */
        end = strlen(line) - 1;
        while (end && (((line[end] == '\r') || (line[end] == '\n'))))
            line[end--] = '\0';

#ifndef _WIN32
        /* Add line to libedit history. */
        if (add_history)
            add_history(line);
#endif

        /* Prepare line parsing. */
        memset(argv, 0, sizeof(argv));
        argc = arg_start = 0;
        in_quote         = 0;

        /* Remove leading spaces from the line. */
        i = j = 0;
        while (line[i] == ' ')
            i++;

        /* Remove trailing spaces and newlines from the line. */
        while ((line[end] == ' ') || (line[end] == '\r') || (line[end] == '\n'))
            line[end--] = '\0';

        /* Ignore blank lines. */
        cmd = (sizeof(commands) / sizeof(commands[0])) - 1;
        if (!line[0])
            goto have_cmd;

        /* Parse line. */
        for (; i <= end; i++) {
            ch = line[i];
            if (ch == '\\') {
#ifdef _WIN32 /* On Windows, treat \ as a path separator if the \
                 next character is a valid filename character. */
                ch = line[i + 1];
                if ((ch != '\\') && (in_quote || (ch != ' ')) && (ch != '/') && (ch != ':') && (ch != '*') && (ch != '?') && (ch != '"') && (ch != '<') && (ch != '>') && (ch != '|')) {
                    line[j++] = '\\';
                    continue;
                }
#endif
                /* Add escaped character. */
                line[j++] = line[++i];
            } else if ((ch == '"') || (ch == '\'')) {
                /* Enter or exit quote mode. */
                if (!in_quote && !(commands[cmd].flags & MONITOR_CMD_NOQUOTE) && (i != end))
                    in_quote = ch;
                else if (in_quote == ch)
                    in_quote = 0;
                else
                    line[j++] = ch;
            } else if (!in_quote && (line[i] == ' ')) {
                /* Terminate and save this argument. */
                line[j++]    = '\0';
                argv[argc++] = &line[arg_start];
                arg_start    = j;

                /* Identify command now to disable quote mode for commands which request that. */
                if (argc == 1) {
identify_cmd:
                    /* Find one or more matching commands, and bypass
                       handling if this is an ambiguous command. */
                    cmd = cli_monitor_getcmd(argv[0]);
                    if (cmd < 0)
                        goto have_cmd;

                    /* Return to main flow if this is the second check further down. */
                    if (!ch)
                        goto have_args;
                }

                /* Stop if we have too many arguments. */
                if (argc >= (sizeof(argv) / sizeof(argv[0])))
                    goto have_args;
            } else {
                /* Add character. */
                line[j++] = ch;
            }
        }

        /* Add final argument. */
        line[j++]    = '\0';
        argv[argc++] = &line[arg_start];

        /* Identify command now if it wasn't identified earlier. */
        if (argc == 1) {
            ch = 0;
            goto identify_cmd;
        }

have_args:
        argc--;

        /* Process command if any match was found. */
        if (commands[cmd].name) {
            /* Flatten arguments for unbounded commands. */
            if (commands[cmd].flags & MONITOR_CMD_UNBOUNDED) {
                for (i = 2; i <= argc; i++)
                    *(&argv[i][0] - 1) = ' ';
            }

            /* Check number of arguments. */
            if ((argc < commands[cmd].args_min) || (!(commands[cmd].flags & MONITOR_CMD_UNBOUNDED) && (argc > commands[cmd].args_max))) {
                /* Print usage and don't process this command. */
                cli_monitor_usage(cmd);
            } else {
                /* Call command handler. */
                if (commands[cmd].handler)
                    commands[cmd].handler(argc, argv, commands[cmd].priv);
            }
        } else {
            /* No matching command was found. */
            fprintf(CLI_RENDER_OUTPUT, "Unknown command: %s\n", argv[0]);
        }

have_cmd:
        /* Clean up, while saving a "line not blank" flag. */
        ch = line[0];
#ifndef _WIN32
        if (readline)
            free(line);
#endif

        /* Stop thread if the line has a valid exiting command. */
        if (ch && (commands[cmd].flags & MONITOR_CMD_EXIT))
            break;
    }
}

void
cli_monitor_init(int independent)
{
    /* The monitor should only be available if both stdin and output are not redirected. */
    if (!isatty(fileno(stdin)) || !isatty(fileno(CLI_RENDER_OUTPUT)))
        return;

#ifndef _WIN32
    /* Try loading libedit. We don't need libedit on Windows since cmd has
       its own line editing, which is activated when raw input is disabled. */
#    if defined(RTLD_DEEPBIND) && !defined(__SANITIZE_ADDRESS__)
    /* GNU readline has the same symbol names, and may already be loaded as a dependency of
       another library such as FluidSynth. Load libedit in a way that makes it use its own
       symbols, otherwise it ends up initializing GNU readline instead of itself and crashes. */
    void *deepbind_handle = dlopen(PATH_LIBEDIT_DLL, RTLD_LAZY | RTLD_LOCAL | RTLD_DEEPBIND);
    if (!deepbind_handle)
        deepbind_handle = dlopen(PATH_LIBEDIT_DLL_ALT, RTLD_LAZY | RTLD_LOCAL | RTLD_DEEPBIND);
#    endif
    libedit_handle = dynld_module(PATH_LIBEDIT_DLL, libedit_imports);
    if (!libedit_handle)
        libedit_handle = dynld_module(PATH_LIBEDIT_DLL_ALT, libedit_imports);
#    if defined(RTLD_DEEPBIND) && !defined(__SANITIZE_ADDRESS__)
    if (deepbind_handle)
        dlclose(deepbind_handle); /* dynld_module holds its own reference */
#    endif
    if (libedit_handle && readline) {
        if (rl_outstream)
            *rl_outstream = CLI_RENDER_OUTPUT;
    } else {
        fprintf(CLI_RENDER_OUTPUT, "libedit not loaded, monitor line editing will be limited.\n");
    }
#endif

    if (independent) {
        /* Start monitor processing thread. */
        thread_create(cli_monitor_thread, NULL);
    }
}

void
cli_monitor_close(void)
{
#ifndef _WIN32
    /* Stop and close libedit, only once as both the CLI and SDL UI call this. */
    if (libedit_handle) {
        if (rl_callback_handler_remove)
            rl_callback_handler_remove();
        dynld_close(libedit_handle);
        libedit_handle = NULL;
    }
#endif
}
