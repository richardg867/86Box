/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Softmodem line and network options, to be included inside the
 *          device_config_t array of every device with a softmodem. The
 *          including target needs the ENABLE_MODEM_ADVANCED_CONFIG and
 *          ENABLE_VSERVER_NETBEUI definitions of the backend, and
 *          modem_common.h, modem_ppp.h and modem_sound.h.
 *
 * Authors: RichardG, <richardg867@gmail.com>
 *
 *          Copyright 2026 RichardG.
 */
/* No include guard: a file may have more than one such device. */
    {
        .name           = "sound_region",
        .description    = "Telephone Tone Region",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = MODEM_SOUND_REGION_SYSTEM_LANGUAGE,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            MODEM_SOUND_REGION_SELECTION,
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "modem_standard",
        .description    = "Modem Standard",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = MODEM_SOUND_STD_V90,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "V.21 (300 bps)",      .value = MODEM_SOUND_STD_V21 },
            { .description = "V.22 (1200 bps)",     .value = MODEM_SOUND_STD_V22 },
            { .description = "V.22bis (2400 bps)",  .value = MODEM_SOUND_STD_V22BIS },
            { .description = "V.32 (9600 bps)",     .value = MODEM_SOUND_STD_V32 },
            { .description = "V.32bis (14400 bps)", .value = MODEM_SOUND_STD_V32BIS },
            { .description = "V.34 (33600 bps)",    .value = MODEM_SOUND_STD_V34 },
            { .description = "K56flex",             .value = MODEM_SOUND_STD_K56FLEX },
            { .description = "X2 (56K)",            .value = MODEM_SOUND_STD_X2 },
            { .description = "V.90 (56000 bps)",    .value = MODEM_SOUND_STD_V90 },
            { .description = "V.92",                .value = MODEM_SOUND_STD_V92 },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "v8bis",
        .description    = "V.8bis negotiation",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "listen_port",
        .description    = "TCP/IP listening port",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = {
            .min =     0,
            .max = 32767
        },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "phonebook_file",
        .description    = "Phonebook File",
        .type           = CONFIG_FNAME,
        .default_string = NULL,
        .file_filter    = "Text files (*.txt)|*.txt",
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "telnet_mode",
        .description    = "Telnet emulation",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "connection_type",
        .description    = "Connection Type",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = MODEM_TYPE_PPP,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "PPP",                                .value = MODEM_TYPE_PPP },
            { .description = "SLIP",                               .value = MODEM_TYPE_SLIP },
            { .description = "CSLIP",                              .value = MODEM_TYPE_CSLIP },
#ifdef ENABLE_VSERVER_NETBEUI
            { .description = "Microsoft RAS (WFW 3.11 / NT 3.1)", .value = MODEM_TYPE_RAS },
#endif
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "username",
        .description    = "Username",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "password",
        .description    = "Password",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
#ifndef ENABLE_MODEM_ADVANCED_CONFIG
    {
        .name           = "ppp_security",
        .description    = "PPP Compression and Encryption",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = PPP_SECURITY_AUTOMATIC,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Automatic",    .value = PPP_SECURITY_AUTOMATIC },
            { .description = "Off",          .value = PPP_SECURITY_OFF },
            { .description = "Require MPPE", .value = PPP_SECURITY_REQUIRE },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
#else
    {
        .name           = "ppp_auth_type",
        .description    = "PPP authentication",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = PPP_AUTH_CONFIG_AUTOMATIC,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Automatic",           .value = PPP_AUTH_CONFIG_AUTOMATIC },
            { .description = "None",                .value = PPP_AUTH_CONFIG_NONE },
            { .description = "PAP",                 .value = PPP_AUTH_CONFIG_PAP },
            { .description = "CHAP (MD5)",          .value = PPP_AUTH_CONFIG_CHAP_MD5 },
            { .description = "MS-CHAP",             .value = PPP_AUTH_CONFIG_MSCHAP },
            { .description = "MS-CHAPv2",           .value = PPP_AUTH_CONFIG_MSCHAPV2 },
            { .description = "CHAP (SHA-1)",        .value = PPP_AUTH_CONFIG_CHAP_SHA1 },
            { .description = "CHAP (SHA-256)",      .value = PPP_AUTH_CONFIG_CHAP_SHA256 },
            { .description = "CHAP (SHA-384)",      .value = PPP_AUTH_CONFIG_CHAP_SHA384 },
            { .description = "CHAP (SHA-512)",      .value = PPP_AUTH_CONFIG_CHAP_SHA512 },
            { .description = "EAP (MD5-Challenge)", .value = PPP_AUTH_CONFIG_EAP },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "mppe_bitmask",
        .description    = "MPPE key strength policy",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = CCP_MPPE_AUTOMATIC,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Automatic",                      .value = CCP_MPPE_AUTOMATIC },
            { .description = "Required (strongest offered)",   .value = CCP_MPPE_REQUIRED_ANY },
            { .description = "Disabled",                       .value = CCP_MPPE_DISABLED },
            { .description = "40-Bit",                         .value = CCP_MPPE_40 },
            { .description = "56-Bit",                         .value = CCP_MPPE_56 },
            { .description = "40+56-Bit (require 40-Bit)",     .value = CCP_MPPE_40 | CCP_MPPE_56 },
            { .description = "128-Bit",                        .value = CCP_MPPE_128 },
            { .description = "40+128-Bit (require 40-Bit)",    .value = CCP_MPPE_40 | CCP_MPPE_128 },
            { .description = "56+128-Bit (require 56-Bit)",    .value = CCP_MPPE_56 | CCP_MPPE_128 },
            { .description = "40+56+128-Bit (require 40-Bit)", .value = CCP_MPPE_40 | CCP_MPPE_56 | CCP_MPPE_128 },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "ppp_compression",
        .description    = "PPP payload compression",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = PPP_COMPRESSION_PREFER_MPPC,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Disabled",                                            .value = PPP_COMPRESSION_DISABLED },
            { .description = "Prefer Stac LZS Extended to MPPC",                    .value = PPP_COMPRESSION_PREFER_LZS },
            { .description = "Prefer MPPC to Stac LZS Extended",                    .value = PPP_COMPRESSION_PREFER_MPPC },
            { .description = "Prefer Predictor Type 1 to Stac LZS Extended / MPPC", .value = PPP_COMPRESSION_PREFER_PREDICTOR },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "ccp_mode",
        .description    = "CCP negotiation mode",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = PPP_CCP_MODE_ENABLED,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Enabled",                                 .value = PPP_CCP_MODE_ENABLED },
            { .description = "Disabled (skip CCP phase entirely)",      .value = PPP_CCP_MODE_DISABLED },
            { .description = "Passive (respond to peer requests only)", .value = PPP_CCP_MODE_PASSIVE },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
#endif
    {
        .name           = "ppp_dns1",
        .description    = "PPP Primary DNS Server",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "ppp_dns2",
        .description    = "PPP Secondary DNS Server",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "ccp_direction",
        .description    = "CCP Directional Negotiation",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = PPP_CCP_DIRECTION_BIDIRECTIONAL,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Bidirectional",        .value = PPP_CCP_DIRECTION_BIDIRECTIONAL },
            { .description = "Transmit-Only",        .value = PPP_CCP_DIRECTION_TRANSMIT_ONLY },
            { .description = "Receive-Only",         .value = PPP_CCP_DIRECTION_RECEIVE_ONLY },
            { .description = "Asymmetric Preferred", .value = PPP_CCP_DIRECTION_ASYMMETRIC_PREFERRED },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "ppp_keepalive_interval",
        .description    = "PPP Keepalive Interval (seconds, 0 = off)",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = PPP_KEEPALIVE_DEFAULT_S,
        .file_filter    = NULL,
        .spinner        = {
            .min =    0,
            .max = 3600
        },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "send_deadline",
        .description    = "TCP send timeout",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Off",  .value = 0 },
            { .description = "5 s",  .value = 5000 },
            { .description = "10 s", .value = 10000 },
            { .description = "30 s", .value = 30000 },
            { .description = "" }
        },
        .bios           = { { 0 } }
    },
