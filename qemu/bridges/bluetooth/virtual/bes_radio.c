/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Loopback H4 transport for the BES mailbox bridge. All callbacks hold the BQL. */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "bes_btss_int.h"

static void deliver(void *opaque)
{
    BesBtssState *s = opaque;

    if (s->disconnect) {
        qemu_chr_fe_disconnect(&s->radio);
    }
    if (!s->overflow) {
        btss_link_band_drained(s);
    }
    /* Either callback may close the bridge and free s. */
    if (s->overflow) {
        s->callbacks.failed(s->callbacks.opaque, "virtual H4 queue overflow");
    } else if (s->count) {
        s->callbacks.read_ready(s->callbacks.opaque);
    }
}

static void disconnect_peer(Object *obj, bool value, Error **errp)
{
    if (value && CHARDEV(obj)->be) {
        qemu_chr_fe_disconnect(CHARDEV(obj)->be);
    }
}

BesBtssState *bes_radio_new(const char *addr, MiBandHciBridgeCallbacks callbacks)
{
    BesBtssState *s;
    Error *err = NULL;
    Chardev *chr = qemu_chr_new("bes-virtual-h4",
        "tcp:127.0.0.1:0,server=on,wait=off,nodelay=on", NULL);

    if (!chr) {
        return NULL;
    }
    s = g_new0(BesBtssState, 1);
    s->callbacks = callbacks;
    s->delivery = timer_new_ns(QEMU_CLOCK_REALTIME, deliver, s);
    s->bdaddr_str[BTSS_BAND] = g_strdup(addr);
    if (!qemu_chr_fe_init(&s->radio, chr, &err)) {
        object_unparent(OBJECT(chr));
    } else {
        object_property_add_bool(OBJECT(chr), "disconnect-peer", NULL, disconnect_peer);
        btss_link_realize(s, &err);
    }
    if (err) {
        error_report_err(err);
        bes_radio_free(s);
        return NULL;
    }
    return s;
}

void bes_radio_free(BesBtssState *s)
{
    if (!s) {
        return;
    }
    qemu_chr_fe_deinit(&s->radio, true);
    timer_free(s->delivery);
    timer_free(s->air_timer);
    timer_free(s->page_timer);
    for (int i = 0; i < BTSS_SIDES; i++) {
        timer_free(s->host[i].inq_timer);
        g_free(s->bdaddr_str[i]);
    }
    g_free(s);
}

bool bes_radio_send(BesBtssState *s, const uint8_t *packet, unsigned size)
{
    if (size < 4 || size > BES_BTSS_MSG_MAX || s->overflow) {
        return false;
    }
    if (packet[0] == H4_CMD && size == 4u + packet[3]) {
        btss_hci_command(s, BTSS_BAND, packet, size);
    } else if (packet[0] == H4_ACL && size >= 5 &&
               size == 5u + lduw_le_p(packet + 3)) {
        btss_link_acl(s, BTSS_BAND, packet, size);
    } else {
        return false;
    }
    return true;
}

unsigned btss_band_queue_free(BesBtssState *s)
{
    return BES_BTSS_QUEUE_LEN - s->count;
}

bool btss_band_acl(BesBtssState *s, const uint8_t *pkt, unsigned len)
{
    unsigned tail = (s->head + s->count) % BES_BTSS_QUEUE_LEN;

    timer_mod(s->delivery, qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
    if (!btss_band_queue_free(s) || len > BES_BTSS_MSG_MAX) {
        s->overflow = true;
        return false;
    }
    memcpy(s->packets[tail], pkt, len);
    s->lengths[tail] = len;
    s->count++;
    return true;
}

unsigned bes_radio_recv(BesBtssState *s, uint8_t *packet)
{
    unsigned len;

    if (!s->count) {
        return 0;
    }
    len = s->lengths[s->head];
    memcpy(packet, s->packets[s->head], len);
    s->head = (s->head + 1) % BES_BTSS_QUEUE_LEN;
    s->count--;
    timer_mod(s->delivery, qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
    return len;
}
