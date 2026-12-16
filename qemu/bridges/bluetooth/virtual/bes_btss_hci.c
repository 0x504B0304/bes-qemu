/* SPDX-License-Identifier: GPL-2.0-or-later
 * Adapted from AstralSightStudios/qemu-miwear, ceac001066440c7ed1a4ff71b6e0923bc352cfbd.
 * Modified 2026-12-14 for the BES HCI bridge, QEMU 8.2 and loopback-only I/O.
 */
/* Controller command tables and replies from hw/misc/bes_btss.c.
 * This code is licensed under the GPL version 2 or later.
 */
#include "qemu/osdep.h"
#include "qemu/guest-random.h"
#include "crypto/aes.h"
#include "bes_btss_int.h"

/* ---- HCI controller ---- */

/* an event to the host of controller "side" */
void btss_event(BesBtssState *s, int side, uint8_t code,
                const uint8_t *params, unsigned plen)
{
    uint8_t pkt[3 + 255];

    plen = MIN(plen, 255u);
    pkt[0] = H4_EVT;
    pkt[1] = code;
    pkt[2] = plen;
    memcpy(pkt + 3, params, plen);
    if (side == BTSS_BAND) {
        btss_band_acl(s, pkt, 3 + plen);
    } else {
        btss_link_peer_send(s, pkt, 3 + plen);
    }
}

void btss_cmd_complete(BesBtssState *s, int side, uint16_t opcode,
                       const uint8_t *rp, unsigned rp_len)
{
    uint8_t p[3 + 252];

    p[0] = 1;                       /* Num_HCI_Command_Packets */
    stw_le_p(p + 1, opcode);
    memcpy(p + 3, rp, MIN(rp_len, 252u));
    btss_event(s, side, HCI_EVT_CMD_COMPLETE, p, 3 + MIN(rp_len, 252u));
}

void btss_cmd_status(BesBtssState *s, int side, uint16_t opcode,
                     uint8_t status)
{
    uint8_t p[4] = { status, 1, opcode & 0xFF, opcode >> 8 };

    btss_event(s, side, HCI_EVT_CMD_STATUS, p, sizeof(p));
}

/* commands whose completion is reported by a later event */
static bool hci_uses_cmd_status(uint16_t opcode)
{
    static const uint16_t cs[] = {
        0x0401, 0x0405, 0x0406, 0x0408, 0x0409, 0x040A, 0x040F, 0x0411,
        0x0413, 0x0415, 0x0417, 0x0419, 0x041B, 0x041C, 0x041D, 0x041F,
        0x0428, 0x0429, 0x042A, 0x043D, 0x043E,
        0x200D, 0x2013, 0x2016, 0x2019, 0x2025, 0x2026, 0x2032, 0x2043,
        0x2064, 0x2066, 0x2068, 0x206A,
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(cs); i++) {
        if (cs[i] == opcode) {
            return true;
        }
    }
    return false;
}

/*
 * Return parameter sizes (status excluded) of the read-type commands, per
 * Bluetooth Core Specification v5.3 Vol 4 Part E section 7. Commands not
 * listed return only a status. Contents default to zero; the ones a host
 * interprets are filled in by hci_fill_return().
 */
static const struct {
    uint16_t opcode;
    uint8_t len;
} hci_ret_len[] = {
    /* link policy */
    { 0x0809, 3 },      /* Role Discovery */
    { 0x080C, 4 },      /* Read Link Policy Settings */
    { 0x080D, 2 },      /* Write Link Policy Settings */
    { 0x080E, 2 },      /* Read Default Link Policy Settings */
    /* controller & baseband */
    { 0x0C08, 2 },      /* Flush */
    { 0x0C09, 1 },      /* Read PIN Type */
    { 0x0C0D, 4 },      /* Read Stored Link Key */
    { 0x0C11, 1 },      /* Write Stored Link Key */
    { 0x0C12, 2 },      /* Delete Stored Link Key */
    { 0x0C14, 248 },    /* Read Local Name */
    { 0x0C15, 2 },      /* Read Connection Accept Timeout */
    { 0x0C17, 2 },      /* Read Page Timeout */
    { 0x0C19, 1 },      /* Read Scan Enable */
    { 0x0C1B, 4 },      /* Read Page Scan Activity */
    { 0x0C1D, 4 },      /* Read Inquiry Scan Activity */
    { 0x0C1F, 1 },      /* Read Authentication Enable */
    { 0x0C23, 3 },      /* Read Class of Device */
    { 0x0C25, 2 },      /* Read Voice Setting */
    { 0x0C27, 4 },      /* Read Automatic Flush Timeout */
    { 0x0C28, 2 },      /* Write Automatic Flush Timeout */
    { 0x0C29, 1 },      /* Read Num Broadcast Retransmissions */
    { 0x0C2B, 1 },      /* Read Hold Mode Activity */
    { 0x0C2D, 3 },      /* Read Transmit Power Level */
    { 0x0C2E, 1 },      /* Read Synchronous Flow Control Enable */
    { 0x0C36, 4 },      /* Read Link Supervision Timeout */
    { 0x0C37, 2 },      /* Write Link Supervision Timeout */
    { 0x0C38, 1 },      /* Read Number Of Supported IAC */
    { 0x0C39, 4 },      /* Read Current IAC LAP (one IAC) */
    { 0x0C42, 1 },      /* Read Inquiry Scan Type */
    { 0x0C44, 1 },      /* Read Inquiry Mode */
    { 0x0C46, 1 },      /* Read Page Scan Type */
    { 0x0C48, 1 },      /* Read AFH Channel Assessment Mode */
    { 0x0C51, 241 },    /* Read Extended Inquiry Response */
    { 0x0C55, 1 },      /* Read Simple Pairing Mode */
    { 0x0C57, 32 },     /* Read Local OOB Data */
    { 0x0C58, 1 },      /* Read Inquiry Response TX Power Level */
    { 0x0C5A, 1 },      /* Read Default Erroneous Data Reporting */
    { 0x0C61, 2 },      /* Read Logical Link Accept Timeout */
    { 0x0C66, 1 },      /* Read Flow Control Mode */
    { 0x0C68, 5 },      /* Read Enhanced Transmit Power Level */
    { 0x0C6A, 4 },      /* Read Best Effort Flush Timeout */
    { 0x0C6C, 2 },      /* Read LE Host Support */
    { 0x0C76, 7 },      /* Read Synchronization Train Parameters */
    { 0x0C79, 1 },      /* Read Secure Connections Host Support */
    { 0x0C7B, 4 },      /* Read Authenticated Payload Timeout */
    { 0x0C7C, 2 },      /* Write Authenticated Payload Timeout */
    { 0x0C7D, 64 },     /* Read Local OOB Extended Data */
    { 0x0C7E, 2 },      /* Read Extended Page Timeout */
    { 0x0C80, 2 },      /* Read Extended Inquiry Length */
    /* informational */
    { 0x1001, 8 },      /* Read Local Version Information */
    { 0x1002, 64 },     /* Read Local Supported Commands */
    { 0x1003, 8 },      /* Read Local Supported Features */
    { 0x1004, 10 },     /* Read Local Extended Features */
    { 0x1005, 7 },      /* Read Buffer Size */
    { 0x1009, 6 },      /* Read BD_ADDR */
    { 0x100A, 6 },      /* Read Data Block Size */
    { 0x100B, 2 },      /* Read Local Supported Codecs (none) */
    { 0x100C, 2 },      /* Read Local Simple Pairing Options */
    { 0x100D, 2 },      /* Read Local Supported Codecs v2 (none) */
    { 0x100E, 1 },      /* Read Local Supported Codec Capabilities */
    { 0x100F, 6 },      /* Read Local Supported Controller Delay */
    /* status */
    { 0x1401, 4 },      /* Read Failed Contact Counter */
    { 0x1402, 2 },      /* Reset Failed Contact Counter */
    { 0x1403, 3 },      /* Read Link Quality */
    { 0x1405, 3 },      /* Read RSSI */
    { 0x1406, 13 },     /* Read AFH Channel Map */
    { 0x1407, 8 },      /* Read Clock */
    { 0x1408, 3 },      /* Read Encryption Key Size */
    /* LE */
    { 0x2002, 3 },      /* LE Read Buffer Size v1 */
    { 0x2003, 8 },      /* LE Read Local Supported Features */
    { 0x2007, 1 },      /* LE Read Advertising Channel TX Power */
    { 0x200F, 1 },      /* LE Read Filter Accept List Size */
    { 0x2015, 7 },      /* LE Read Channel Map */
    { 0x2017, 16 },     /* LE Encrypt */
    { 0x2018, 8 },      /* LE Rand */
    { 0x201A, 2 },      /* LE LTK Request Reply */
    { 0x201B, 2 },      /* LE LTK Request Negative Reply */
    { 0x201C, 8 },      /* LE Read Supported States */
    { 0x201F, 2 },      /* LE Test End */
    { 0x2020, 2 },      /* LE Remote Conn Param Request Reply */
    { 0x2021, 2 },      /* LE Remote Conn Param Request Neg Reply */
    { 0x2022, 2 },      /* LE Set Data Length */
    { 0x2023, 4 },      /* LE Read Suggested Default Data Length */
    { 0x202A, 1 },      /* LE Read Resolving List Size */
    { 0x202B, 6 },      /* LE Read Peer Resolvable Address */
    { 0x202C, 6 },      /* LE Read Local Resolvable Address */
    { 0x202F, 8 },      /* LE Read Maximum Data Length */
    { 0x2030, 4 },      /* LE Read PHY */
    { 0x2036, 1 },      /* LE Set Extended Advertising Parameters */
    { 0x203A, 2 },      /* LE Read Maximum Advertising Data Length */
    { 0x203B, 1 },      /* LE Read Number of Supported Adv Sets */
    { 0x2046, 1 },      /* LE Read Periodic Advertiser List Size */
    { 0x2049, 2 },      /* LE Read Transmit Power */
    { 0x204A, 4 },      /* LE Read RF Path Compensation */
    { 0x2060, 6 },      /* LE Read Buffer Size v2 */
    { 0x2061, 11 },     /* LE Read ISO TX Sync */
    { 0x2075, 5 },      /* LE Enhanced Read Transmit Power Level */
};

/* LMP feature pages 0 and 2 (page 1 holds the host's features) */
static const uint8_t hci_lmp_features[8] = {
    0xBF, 0xFE, 0xCF, 0xFE, 0xDB, 0xFF, 0x7B, 0x87
};
static const uint8_t hci_lmp_features_p2[8] = {
    0x00, 0x03,                     /* Secure Connections (Controller), Ping */
};

void btss_lmp_features(BesBtssState *s, int side, unsigned page,
                       uint8_t *out)
{
    BesBtssHost *h = &s->host[side];

    memset(out, 0, 8);
    switch (page) {
    case 0:
        memcpy(out, hci_lmp_features, 8);
        break;
    case 1:
        out[0] = (h->ssp ? 0x01 : 0) | (h->le ? 0x02 : 0) |
                 (h->sc ? 0x08 : 0);
        break;
    case 2:
        memcpy(out, hci_lmp_features_p2, 8);
        break;
    }
}

/* fill the interpreted return values (rp[0] is the status) */
static void hci_fill_return(BesBtssState *s, int side, uint16_t opcode,
                            const uint8_t *cmd, unsigned len, uint8_t *rp)
{
    BesBtssHost *h = &s->host[side];

    /* commands carrying a connection handle echo it first */
    switch (opcode) {
    case 0x0809: case 0x080C: case 0x080D: case 0x0C08: case 0x0C27:
    case 0x0C28: case 0x0C2D: case 0x0C36: case 0x0C37: case 0x0C68:
    case 0x0C6A: case 0x0C7B: case 0x0C7C: case 0x1401: case 0x1402:
    case 0x1403: case 0x1405: case 0x1406: case 0x1408: case 0x201A:
    case 0x201B: case 0x2015: case 0x2020: case 0x2021: case 0x2022:
    case 0x2030: case 0x2075:
        if (len >= 6) {
            memcpy(rp + 1, cmd + 4, 2);
        }
        break;
    }

    switch (opcode) {
    case 0x1001:                    /* Read Local Version Information */
        rp[1] = 0x0B;               /* HCI 5.2 */
        stw_le_p(rp + 2, s->hci_revision);
        rp[4] = 0x0B;               /* LMP 5.2 */
        stw_le_p(rp + 5, 0x02B0);   /* Bestechnic (Shenzhen) */
        break;
    case 0x1002:                    /* Read Local Supported Commands */
        memset(rp + 1, 0xFF, 64);
        break;
    case 0x1003:                    /* Read Local Supported Features */
        btss_lmp_features(s, side, 0, rp + 1);
        break;
    case 0x1004:                    /* Read Local Extended Features */
        rp[1] = len > 4 ? cmd[4] : 0;
        rp[2] = 2;                  /* max page */
        btss_lmp_features(s, side, rp[1], rp + 3);
        break;
    case 0x1005:                    /* Read Buffer Size */
        stw_le_p(rp + 1, 1021);
        rp[3] = 64;
        stw_le_p(rp + 4, 8);
        stw_le_p(rp + 6, 4);
        break;
    case 0x100A:                    /* Read Data Block Size */
        /* the ACL buffers of Read Buffer Size, as blocks of one packet */
        stw_le_p(rp + 1, 1021);
        stw_le_p(rp + 3, 1021);
        stw_le_p(rp + 5, 8);
        break;
    case 0x1009:                    /* Read BD_ADDR */
        memcpy(rp + 1, h->bdaddr, 6);
        break;
    case 0x100C:                    /* Read Local Simple Pairing Options */
        rp[2] = 16;                 /* max encryption key size */
        break;
    case 0x0C14:                    /* Read Local Name */
        memcpy(rp + 1, h->name, 248);
        break;
    case 0x0C15:                    /* Read Connection Accept Timeout */
        stw_le_p(rp + 1, 0x1F40);
        break;
    case 0x0C17:                    /* Read Page Timeout */
        stw_le_p(rp + 1, h->page_timeout);
        break;
    case 0x0C19:                    /* Read Scan Enable */
        rp[1] = h->scan_enable;
        break;
    case 0x0C23:                    /* Read Class of Device */
        memcpy(rp + 1, h->cod, 3);
        break;
    case 0x0C44:                    /* Read Inquiry Mode */
        rp[1] = h->inquiry_mode;
        break;
    case 0x0C51:                    /* Read Extended Inquiry Response */
        memcpy(rp + 1, h->eir, 241);
        break;
    case 0x0C55:                    /* Read Simple Pairing Mode */
        rp[1] = h->ssp;
        break;
    case 0x0C79:                    /* Read Secure Connections Host Support */
        rp[1] = h->sc;
        break;
    case 0x0C1B:                    /* Read Page Scan Activity */
    case 0x0C1D:                    /* Read Inquiry Scan Activity */
        stw_le_p(rp + 1, 0x0800);
        stw_le_p(rp + 3, 0x0012);
        break;
    case 0x0C25:                    /* Read Voice Setting */
        stw_le_p(rp + 1, 0x0060);
        break;
    case 0x0C38:                    /* Read Number Of Supported IAC */
        rp[1] = 1;
        break;
    case 0x0C39:                    /* Read Current IAC LAP: GIAC */
        rp[1] = 1;
        rp[2] = 0x33;
        rp[3] = 0x8B;
        rp[4] = 0x9E;
        break;
    case 0x0C6C:                    /* Read LE Host Support */
        rp[1] = h->le;
        break;
    case 0x0C7B:                    /* Read Authenticated Payload Timeout */
        stw_le_p(rp + 3, 3000);
        break;
    case 0x1408:                    /* Read Encryption Key Size */
        rp[3] = 16;
        break;
    case 0x2002:                    /* LE Read Buffer Size v1 */
    case 0x2060:                    /* LE Read Buffer Size v2 (no ISO) */
        stw_le_p(rp + 1, 251);
        rp[3] = 8;
        break;
    case 0x2003:                    /* LE Read Local Supported Features */
        rp[1] = 0xFF;
        rp[2] = 0x79;
        rp[3] = 0x01;
        break;
    case 0x200F:                    /* LE Read Filter Accept List Size */
    case 0x202A:                    /* LE Read Resolving List Size */
    case 0x2046:                    /* LE Read Periodic Advertiser List */
        rp[1] = 8;
        break;
    case 0x2015:                    /* LE Read Channel Map: all 37 */
        memset(rp + 3, 0xFF, 4);
        rp[7] = 0x1F;
        break;
    case 0x2017: {                  /* LE Encrypt: AES-128(key, plaintext) */
        AES_KEY key;
        uint8_t k[16], pt[16], ct[16];
        int i;

        if (len < 4 + 32) {
            rp[0] = 0x12;           /* invalid HCI command parameters */
            break;
        }
        /* HCI carries both little-endian (least significant octet first) */
        for (i = 0; i < 16; i++) {
            k[i] = cmd[4 + 15 - i];
            pt[i] = cmd[20 + 15 - i];
        }
        AES_set_encrypt_key(k, 128, &key);
        AES_encrypt(pt, ct, &key);
        for (i = 0; i < 16; i++) {
            rp[1 + i] = ct[15 - i];
        }
        break;
    }
    case 0x2018: {                  /* LE Rand */
        qemu_guest_getrandom_nofail(rp + 1, 8);
        break;
    }
    case 0x201C:                    /* LE Read Supported States */
        memset(rp + 1, 0xFF, 5);
        rp[6] = 0x03;
        break;
    case 0x2023:                    /* LE Read Suggested Default Data Len */
        stw_le_p(rp + 1, 27);
        stw_le_p(rp + 3, 328);
        break;
    case 0x202F:                    /* LE Read Maximum Data Length */
        stw_le_p(rp + 1, 251);
        stw_le_p(rp + 3, 2120);
        stw_le_p(rp + 5, 251);
        stw_le_p(rp + 7, 2120);
        break;
    case 0x2030:                    /* LE Read PHY: 1M/1M */
        rp[3] = 1;
        rp[4] = 1;
        break;
    case 0x203A:                    /* LE Read Max Advertising Data Length */
        stw_le_p(rp + 1, 1650);
        break;
    case 0x203B:                    /* LE Read Num Supported Adv Sets */
        rp[1] = 4;
        break;
    case 0x2049:                    /* LE Read Transmit Power */
        rp[1] = (uint8_t)-20;
        rp[2] = 10;
        break;
    }
}

void btss_hci_command(BesBtssState *s, int side, const uint8_t *cmd,
                             unsigned len)
{
    uint16_t opcode;
    uint8_t rp[252];
    unsigned n = 1;                 /* status only by default */
    int i;

    if (len < 4) {
        return;
    }
    opcode = lduw_le_p(cmd + 1);
    if (opcode == 0x0C35) { /* Host Number Of Completed Packets */
        return;
    }
    if ((opcode >> 10) == 0x3f) {
        /* BES wake/sleep setup expects a status-only completion. */
        const uint8_t status = side == BTSS_BAND && opcode == 0xfc77 ? 0 : 1;
        btss_cmd_complete(s, side, opcode, &status, 1);
        return;
    }
    if (btss_link_command(s, side, opcode, cmd + 4, len - 4)) {
        return;
    }
    if (hci_uses_cmd_status(opcode)) {
        btss_cmd_status(s, side, opcode, 0x00);
        return;
    }
    memset(rp, 0, sizeof(rp));
    for (i = 0; i < ARRAY_SIZE(hci_ret_len); i++) {
        if (hci_ret_len[i].opcode == opcode) {
            n = 1 + hci_ret_len[i].len;
            break;
        }
    }
    hci_fill_return(s, side, opcode, cmd, len, rp);
    btss_cmd_complete(s, side, opcode, rp, n);
}
