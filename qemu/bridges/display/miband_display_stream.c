/* Direct framebuffer stream for a host application on the same device.
 *
 * VNC makes a local viewer pay for a comparison pass, an RFB encoder and a
 * relay. A client of this chardev instead receives the rows the panel just
 * presented, already in R,G,B,A byte order, and returns touch and key events
 * on the same connection.
 *
 * Server to client, little-endian, one message per frame:
 *   "MBDS", u8 version (1), u8 type (1 = frame), u16 reserved,
 *   u16 width, u16 height, u16 first row, u16 rows, then rows * width * 4
 *   bytes. The first frame of a connection covers the whole surface.
 * Client to server:
 *   01                                 frame consumed, send the next one
 *   04 down 00 00 keysym(be32)         RFB KeyEvent (Home and End only)
 *   05 buttons x(be16) y(be16)         RFB PointerEvent, framebuffer pixels
 *
 * A frame is sent only after the previous one was acknowledged, so a slow or
 * stopped client costs nothing and at most one frame is ever buffered.
 *
 * The stream serves nobody until the machine property
 * "display-stream-enabled" is set; clearing it drops the client and releases
 * its input. The owner of QMP thereby admits and withdraws the viewer, as it
 * does for VNC sessions, for example while guest state is being saved.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/qdev-core.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "ui/console.h"
#include "ui/input.h"
#include "miband_display_stream.h"

#define STREAM_HEADER 16
#define STREAM_KEYSYM_HOME 0xff50
#define STREAM_KEYSYM_END 0xff57
#define STREAM_ENABLED_PROPERTY "display-stream-enabled"

struct MiBandDisplayStream {
    CharBackend chr;
    QemuConsole *console;
    unsigned width, height;
    bool enabled, connected, ready, dirty;
    QEMUBH *drop;
    unsigned first, last;
    uint8_t *tx;
    size_t tx_size, tx_capacity, tx_offset;
    guint watch;
    uint8_t rx[8];
    unsigned rx_length;
    bool pointer_down, home_down, end_down;
};

/* One panel, one stream: the machine property has no other handle to it. */
static MiBandDisplayStream *machine_stream;

static void stream_flush(MiBandDisplayStream *s);

static void stream_release_input(MiBandDisplayStream *s)
{
    if (s->pointer_down) {
        s->pointer_down = false;
        qemu_input_queue_btn(s->console, INPUT_BUTTON_LEFT, false);
        qemu_input_event_sync();
    }
    if (s->home_down) {
        s->home_down = false;
        qemu_input_event_send_key_qcode(s->console, Q_KEY_CODE_HOME, false);
    }
    if (s->end_down) {
        s->end_down = false;
        qemu_input_event_send_key_qcode(s->console, Q_KEY_CODE_END, false);
    }
}

static void stream_drop_output(MiBandDisplayStream *s)
{
    if (s->watch) {
        g_source_remove(s->watch);
        s->watch = 0;
    }
    s->tx_size = s->tx_offset = 0;
}

static gboolean stream_writable(void *do_not_use, GIOCondition condition,
                                void *opaque);

/* Never blocks: what the socket does not take now leaves through a watch. */
static void stream_drain(MiBandDisplayStream *s)
{
    while (s->connected && s->tx_offset < s->tx_size) {
        int written = qemu_chr_fe_write(&s->chr, s->tx + s->tx_offset,
                                        s->tx_size - s->tx_offset);
        if (written > 0) {
            s->tx_offset += written;
            continue;
        }
        if (!s->watch) {
            s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                             stream_writable, s);
        }
        if (!s->watch) {
            /* The backend cannot be watched, so it is not a live client. */
            s->tx_size = s->tx_offset = 0;
        }
        return;
    }
    s->tx_size = s->tx_offset = 0;
}

static gboolean stream_writable(void *do_not_use, GIOCondition condition,
                                void *opaque)
{
    MiBandDisplayStream *s = opaque;
    s->watch = 0;
    stream_drain(s);
    return G_SOURCE_REMOVE;
}

static void stream_flush(MiBandDisplayStream *s)
{
    DisplaySurface *surface;
    unsigned rows;
    size_t size;
    uint8_t *out;

    if (!s->enabled || !s->connected || !s->ready || !s->dirty || s->tx_size) {
        return;
    }
    surface = qemu_console_surface(s->console);
    if (!surface || surface_bits_per_pixel(surface) != 32 ||
        surface_width(surface) != s->width || surface_height(surface) != s->height) {
        return;
    }
    rows = s->last - s->first + 1;
    size = STREAM_HEADER + (size_t)rows * s->width * 4;
    if (size > s->tx_capacity) {
        s->tx = g_realloc(s->tx, size);
        s->tx_capacity = size;
    }
    out = s->tx;
    memcpy(out, "MBDS", 4);
    out[4] = 1;
    out[5] = 1;
    stw_le_p(out + 6, 0);
    stw_le_p(out + 8, s->width);
    stw_le_p(out + 10, s->height);
    stw_le_p(out + 12, s->first);
    stw_le_p(out + 14, rows);
    out += STREAM_HEADER;
    for (unsigned y = s->first; y <= s->last; y++) {
        const uint8_t *row = (const uint8_t *)surface_data(surface) +
                             (size_t)y * surface_stride(surface);
        /* Surface words are 0xXXRRGGBB; the client wants R,G,B,A bytes. */
        for (unsigned x = 0; x < s->width; x++, row += 4, out += 4) {
            uint32_t pixel = ldl_he_p(row);
            out[0] = pixel >> 16;
            out[1] = pixel >> 8;
            out[2] = pixel;
            out[3] = 0xff;
        }
    }
    s->tx_size = size;
    s->tx_offset = 0;
    s->ready = false;
    s->dirty = false;
    stream_drain(s);
}

static void stream_pointer(MiBandDisplayStream *s, const uint8_t *message)
{
    bool down = message[1] & 1;
    if (down != s->pointer_down) {
        s->pointer_down = down;
        qemu_input_queue_btn(s->console, INPUT_BUTTON_LEFT, down);
    }
    /* Same inclusive pixel range as QEMU's VNC pointer handler. */
    qemu_input_queue_abs(s->console, INPUT_AXIS_X,
                         MIN(lduw_be_p(message + 2), s->width), 0, s->width);
    qemu_input_queue_abs(s->console, INPUT_AXIS_Y,
                         MIN(lduw_be_p(message + 4), s->height), 0, s->height);
    qemu_input_event_sync();
}

static void stream_key(MiBandDisplayStream *s, const uint8_t *message)
{
    bool down = message[1] != 0;
    uint32_t keysym = ldl_be_p(message + 4);
    bool *state = keysym == STREAM_KEYSYM_HOME ? &s->home_down :
                  keysym == STREAM_KEYSYM_END ? &s->end_down : NULL;
    if (!state || *state == down) {
        return;
    }
    *state = down;
    qemu_input_event_send_key_qcode(s->console, keysym == STREAM_KEYSYM_HOME ?
                                    Q_KEY_CODE_HOME : Q_KEY_CODE_END, down);
}

static int stream_can_read(void *opaque)
{
    return 256;
}

static void stream_read(void *opaque, const uint8_t *data, int size)
{
    MiBandDisplayStream *s = opaque;
    if (!s->enabled) {
        return;
    }
    for (int i = 0; i < size; i++) {
        unsigned need;
        s->rx[s->rx_length++] = data[i];
        switch (s->rx[0]) {
        case 1: need = 1; break;
        case 4: need = 8; break;
        case 5: need = 6; break;
        default:
            /* Not this protocol: stop serving the connection. */
            s->rx_length = 0;
            s->ready = false;
            s->connected = false;
            stream_drop_output(s);
            stream_release_input(s);
            qemu_bh_schedule(s->drop);
            return;
        }
        if (s->rx_length < need) {
            continue;
        }
        s->rx_length = 0;
        if (s->rx[0] == 1) {
            s->ready = true;
            stream_flush(s);
        } else if (s->rx[0] == 4) {
            stream_key(s, s->rx);
        } else {
            stream_pointer(s, s->rx);
        }
    }
}

/* Disconnecting inside a chardev callback would free the channel under the
 * backend, so every refusal is deferred to the main loop. */
static void stream_drop_client(void *opaque)
{
    MiBandDisplayStream *s = opaque;
    qemu_chr_fe_disconnect(&s->chr);
}

static void stream_event(void *opaque, QEMUChrEvent event)
{
    MiBandDisplayStream *s = opaque;
    if (event == CHR_EVENT_OPENED && !s->enabled) {
        qemu_bh_schedule(s->drop);
    } else if (event == CHR_EVENT_OPENED) {
        stream_drop_output(s);
        s->connected = true;
        s->ready = true;
        s->rx_length = 0;
        s->dirty = true;
        s->first = 0;
        s->last = s->height - 1;
        stream_flush(s);
    } else if (event == CHR_EVENT_CLOSED) {
        s->connected = false;
        s->ready = false;
        s->rx_length = 0;
        stream_drop_output(s);
        stream_release_input(s);
    }
}

static bool stream_get_enabled(Object *machine, Error **errp)
{
    return machine_stream->enabled;
}

static void stream_set_enabled(Object *machine, bool enabled, Error **errp)
{
    MiBandDisplayStream *s = machine_stream;
    if (s->enabled == enabled) {
        return;
    }
    s->enabled = enabled;
    if (!enabled && s->connected) {
        s->connected = false;
        s->ready = false;
        s->rx_length = 0;
        stream_drop_output(s);
        stream_release_input(s);
        qemu_chr_fe_disconnect(&s->chr);
    }
}

MiBandDisplayStream *miband_display_stream_new(QemuConsole *console,
                                               unsigned width, unsigned height)
{
    Chardev *chardev = qemu_chr_find(MIBAND_DISPLAY_STREAM_CHARDEV);
    MiBandDisplayStream *s;

    if (!chardev || machine_stream || !width || !height ||
        width > UINT16_MAX || height > UINT16_MAX) {
        return NULL;
    }
    s = g_new0(MiBandDisplayStream, 1);
    s->console = console;
    s->width = width;
    s->height = height;
    if (!qemu_chr_fe_init(&s->chr, chardev, NULL)) {
        g_free(s);
        return NULL;
    }
    s->drop = qemu_bh_new(stream_drop_client, s);
    machine_stream = s;
    object_property_add_bool(qdev_get_machine(), STREAM_ENABLED_PROPERTY,
                             stream_get_enabled, stream_set_enabled);
    qemu_chr_fe_set_handlers(&s->chr, stream_can_read, stream_read,
                             stream_event, NULL, s, NULL, true);
    return s;
}

void miband_display_stream_update(MiBandDisplayStream *s,
                                  unsigned first, unsigned rows)
{
    unsigned last;
    if (!s || !rows || first >= s->height) {
        return;
    }
    last = MIN(first + rows, s->height) - 1;
    if (s->dirty) {
        s->first = MIN(s->first, first);
        s->last = MAX(s->last, last);
    } else {
        s->dirty = true;
        s->first = first;
        s->last = last;
    }
    stream_flush(s);
}
