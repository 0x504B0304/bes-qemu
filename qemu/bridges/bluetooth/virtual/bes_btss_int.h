/* SPDX-License-Identifier: GPL-2.0-or-later
 * Adapted from AstralSightStudios/qemu-miwear, ceac001066440c7ed1a4ff71b6e0923bc352cfbd.
 * Modified 2026-12-14 for the BES HCI bridge, QEMU 8.2 and loopback-only I/O.
 */
/*
 * BES Bluetooth subsystem stand-in (best1503, best1700): inter-core
 * mailbox peer, HCI controller and a virtual air interface to one peer
 * device
 *
 * This code is licensed under the GPL version 2 or later.
 */

#ifndef HW_MISC_BES_BTSS_H
#define HW_MISC_BES_BTSS_H

#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "miband_hci_bridge.h"
#define BES_BTSS_MSG_MAX 2048
#define BES_BTSS_QUEUE_LEN 128
#define BES_BTSS_RADIO_BUF 4096

typedef struct BesBtssState BesBtssState;

/*
 * The virtual air interface joins two controllers: the band's own (its
 * host is the AP firmware, over the mailbox) and the peer's (its host is
 * whatever drives the "chardev" backend as an H4 HCI transport, e.g. a
 * phone-side Bluetooth stack). Link Manager procedures between the two
 * are resolved directly instead of being carried over a radio.
 */
enum {
    BTSS_BAND,
    BTSS_PEER,
    BTSS_SIDES,
};

#define BTSS_ADV_SETS       4
#define BTSS_ADV_DATA_MAX   251         /* one Extended Advertising Report */
#define BTSS_ADV_LEGACY     0xFF        /* set of the legacy commands */

/* one LE advertising set (Vol 4 Part E 7.8.53); legacy PDUs carry 31 */
typedef struct BesBtssAdvSet {
    bool used;
    bool enabled;
    uint8_t handle;                     /* BTSS_ADV_LEGACY: legacy commands */
    uint16_t props;                     /* Advertising_Event_Properties */
    uint8_t own_addr_type;              /* 0 public, else random */
    uint8_t random[6];                  /* LE Set Adv Set Random Address */
    uint8_t data_len;
    uint8_t rsp_len;
    uint8_t data[BTSS_ADV_DATA_MAX];
    uint8_t rsp[BTSS_ADV_DATA_MAX];
} BesBtssAdvSet;

/* per-controller state written by its host */
typedef struct BesBtssHost {
    uint8_t bdaddr[6];                  /* least significant octet first */
    uint8_t scan_enable;                /* bit 0 inquiry scan, bit 1 page scan */
    uint8_t cod[3];
    char name[249];
    uint8_t eir[241];                   /* FEC_Required + 240 octets */
    uint8_t inquiry_mode;
    uint32_t iac;                       /* LAP inquiry scan listens on */
    uint16_t page_timeout;
    uint16_t acl_len;                   /* Host Buffer Size; 0 = unstated */
    bool ssp;                           /* host supported features */
    bool sc;
    bool le;
    /* Secure Simple Pairing inputs of the procedure in progress */
    uint8_t io_cap;
    uint8_t oob;
    uint8_t auth_req;
    bool key_valid;
    uint8_t key[16];
    bool replied;
    uint32_t passkey;
    QEMUTimer *inq_timer;               /* Inquiry_Length expiry */
    /* LE broadcast */
    uint8_t le_random[6];               /* LE Set Random Address */
    BesBtssAdvSet adv[BTSS_ADV_SETS];
    bool le_scan;                       /* scanning enabled */
    bool le_scan_ext;                   /* ... with the extended commands */
    bool le_scan_active;                /* scan requests: scan responses too */
} BesBtssHost;

typedef enum {
    BTSS_LINK_IDLE,
    BTSS_LINK_PAGING,                   /* Connection Request outstanding */
    BTSS_LINK_UP,
} BesBtssLinkState;

typedef enum {
    BTSS_SEC_IDLE,
    BTSS_SEC_KEY_INIT,                  /* Link Key Request to the initiator */
    BTSS_SEC_KEY_RESP,                  /* ... and to the responder */
    BTSS_SEC_IO_INIT,                   /* IO Capability Request, initiator */
    BTSS_SEC_IO_RESP,                   /* ... and responder */
    BTSS_SEC_CONFIRM,                   /* user confirmation / passkey */
} BesBtssSecState;

typedef struct BesBtssLink {
    BesBtssLinkState state;
    int central;                        /* side in the central role */
    uint16_t handle;
    BesBtssSecState sec;
    int sec_init;                       /* side that started authentication */
    bool auth_requested;                /* by Authentication_Requested */
    bool encrypt_pending;               /* Set_Connection_Encryption waits */
    bool authenticated;
    uint8_t encrypted;                  /* Encryption_Enabled value */
    bool mitm;                          /* association model protects MITM */
    bool passkey_entry;
    uint32_t numeric;
    bool page_wait;                     /* target not page scanning yet */
    int64_t page_deadline_ms;           /* Page_Timeout of that page */
} BesBtssLink;

struct BesBtssState {
    MiBandHciBridgeCallbacks callbacks;
    QEMUTimer *delivery;
    unsigned head, count;
    uint16_t lengths[BES_BTSS_QUEUE_LEN];
    uint8_t packets[BES_BTSS_QUEUE_LEN][BES_BTSS_MSG_MAX];
    bool overflow, disconnect;
    uint16_t hci_revision;
    char *bdaddr_str[BTSS_SIDES];       /* "bdaddr", "peer-bdaddr" */
    BesBtssHost host[BTSS_SIDES];
    BesBtssLink link;

    CharBackend radio;                 /* the peer's H4 transport */
    bool radio_open;
    int64_t air_free_ns;                /* end of the last ACL baseband packet */
    QEMUTimer *air_timer;               /* the channel is free again */
    QEMUTimer *page_timer;              /* page waiting for a page scan */
    uint8_t rbuf[BES_BTSS_RADIO_BUF];
    unsigned rlen;
};

#define H4_CMD                  0x01
#define H4_ACL                  0x02
#define H4_EVT                  0x04

#define HCI_EVT_CMD_COMPLETE    0x0E
#define HCI_EVT_CMD_STATUS      0x0F

/* front end (bes_btss.c) */
void btss_event(BesBtssState *s, int side, uint8_t code,
                const uint8_t *params, unsigned plen);
void btss_cmd_status(BesBtssState *s, int side, uint16_t opcode,
                     uint8_t status);
void btss_cmd_complete(BesBtssState *s, int side, uint16_t opcode,
                       const uint8_t *rp, unsigned rp_len);
void btss_hci_command(BesBtssState *s, int side, const uint8_t *cmd,
                      unsigned len);
bool btss_band_acl(BesBtssState *s, const uint8_t *pkt, unsigned len);
unsigned btss_band_queue_free(BesBtssState *s);
void btss_lmp_features(BesBtssState *s, int side, unsigned page,
                       uint8_t *out);

/* link layer (bes_btss_link.c) */
bool btss_link_command(BesBtssState *s, int side, uint16_t opcode,
                       const uint8_t *p, unsigned plen);
void btss_link_acl(BesBtssState *s, int side, const uint8_t *pkt,
                   unsigned len);
void btss_link_peer_send(BesBtssState *s, const uint8_t *pkt, unsigned len);
void btss_link_band_drained(BesBtssState *s);
void btss_link_host_reset(BesBtssState *s, int side);
void btss_link_realize(BesBtssState *s, Error **errp);
void btss_link_reset(BesBtssState *s);

/* listen_host: numeric host, or NULL for 127.0.0.1 with an OS-assigned port. */
BesBtssState *bes_radio_new(const char *addr, const char *listen_host,
                            unsigned listen_port,
                            MiBandHciBridgeCallbacks callbacks);
void bes_radio_free(BesBtssState *s);
bool bes_radio_send(BesBtssState *s, const uint8_t *packet, unsigned size);
unsigned bes_radio_recv(BesBtssState *s, uint8_t *packet);
#endif
