/* BEST1502X channel zero. Only the media service is supplied by the host.
 * The AP owns both virtqueues, the socket layer and all application callbacks.
 * Addresses below are offsets in the chip's shared SRAM, never AP code PCs.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "sysemu/reset.h"
#include "best1502x_media.h"

#define SRAM_BASE 0x20000000u
#define RESOURCE  0x1a9400u
#define RX_RING   (RESOURCE + 0xd0)
#define TX_RING   (RX_RING + 0xe0)
#define POOL      (TX_RING + 0xe0)
#define COUNT     8
#define BUFFER    1024
#define HEADER    16
#define CP_CONFIG 0x1bff20u
#define CP_MAIL   0x1bffe4u
#define RX_READY  0x10

static void media_fail(Best1502xMedia *s, const char *reason)
{
    if (!s->failed) {
        error_report("BEST1502X media: %s", reason);
        s->failed = true;
    }
}

static bool media_layout(uint8_t *r)
{
    return ldl_le_p(r) == 1 && ldl_le_p(r + 4) == 1 &&
           ldl_le_p(r + 0x10) == 0x48 && ldl_le_p(r + 0x48) == 3 &&
           ldl_le_p(r + 0x4c) == 7 && r[0x60] == 4 && r[0x61] == 2 &&
           ldl_le_p(r + 0x64) == SRAM_BASE + RX_RING &&
           ldl_le_p(r + 0x78) == SRAM_BASE + TX_RING &&
           ldl_le_p(r + 0x68) == 8 && ldl_le_p(r + 0x7c) == 8 &&
           ldl_le_p(r + 0x6c) == COUNT && ldl_le_p(r + 0x80) == COUNT &&
           ldl_le_p(r + 0x8c) == BUFFER && ldl_le_p(r + 0x90) == BUFFER;
}

static void media_ring(Best1502xMedia *s, bool tx)
{
    uint8_t *ring = s->ram + (tx ? TX_RING : RX_RING);
    uint8_t *avail = ring + 0x80, *used = ring + 0x98;
    uint16_t index = s->consumed[tx];
    uint16_t count = lduw_le_p(avail + 2) - index;
    unsigned initial = index;

    if (count > COUNT || lduw_le_p(used + 2) != index) {
        media_fail(s, "invalid ring index");
        return;
    }
    while (count--) {
        unsigned id = lduw_le_p(avail + 4 + (index % COUNT) * 2);
        uint32_t pool = POOL + (tx ? COUNT * BUFFER : 0);
        uint64_t offset;
        uint8_t *desc, *packet, *frame, *entry;
        uint32_t size;

        if (id >= COUNT) {
            media_fail(s, "invalid descriptor id");
            return;
        }
        desc = ring + id * 16;
        offset = ldq_le_p(desc) - SRAM_BASE;
        if (offset < pool || offset >= pool + COUNT * BUFFER ||
            (offset - pool) % BUFFER ||
            ldl_le_p(desc + 8) != BUFFER ||
            lduw_le_p(desc + 12) != (tx ? 0 : 2)) {
            media_fail(s, "invalid descriptor");
            return;
        }
        packet = s->ram + offset;
        if (tx) {
            size = lduw_le_p(packet + 12);
            if (size > BUFFER - HEADER) {
                media_fail(s, "invalid packet size");
                return;
            }
            if (s->out_len + HEADER + size > sizeof(s->output)) {
                break;
            }
            frame = s->output + s->out_len;
            stl_le_p(frame, (s->generation << 8) | 1);
            stl_le_p(frame + 4, size);
            memcpy(frame + 8, packet, 8);
            memcpy(frame + HEADER, packet + HEADER, size);
            s->out_len += HEADER + size;
        } else {
            frame = s->input;
            if (s->in_len < HEADER) {
                break;
            }
            size = ldl_le_p(frame + 4);
            if (size > BUFFER - HEADER || frame[0] != 1) {
                media_fail(s, "invalid media frame");
                return;
            }
            if (s->in_len < HEADER + size) {
                break;
            }
            if (ldl_le_p(frame) >> 8 != s->generation) {
                s->in_len -= HEADER + size;
                memmove(frame, frame + HEADER + size, s->in_len);
                break;
            }
            memcpy(packet, frame + 8, 8);
            stl_le_p(packet + 8, 0);
            stl_le_p(packet + 12, size);
            memcpy(packet + HEADER, frame + HEADER, size);
            s->in_len -= HEADER + size;
            memmove(frame, frame + HEADER + size, s->in_len);
        }
        entry = used + 4 + (index % COUNT) * 8;
        stl_le_p(entry, id);
        stl_le_p(entry + 4, tx ? BUFFER : HEADER + size);
        stw_le_p(used + 2, ++index);
    }
    s->consumed[tx] = index;
    if (!tx && index != initial) {
        /* One empty CP message kicks the AP's RPTUN worker for the batch. */
        uint8_t *cfg = s->ram + CP_CONFIG;
        stl_le_p(s->ram + CP_MAIL, SRAM_BASE + CP_CONFIG);
        stl_le_p(cfg + 0x38, SRAM_BASE + CP_CONFIG + 0x40);
        stl_le_p(cfg + 0x40, SRAM_BASE + CP_CONFIG + 0x50);
        memset(cfg + 0x50, 0, 12);
        /* TX completion is visible in the used ring. Do not acknowledge
         * unrelated MCU-to-CP traffic (including power management). */
        s->pending |= RX_READY;
        qemu_set_irq(s->rx, 1);
    }
}

static void media_tick(void *opaque)
{
    Best1502xMedia *s = opaque;
    if (s->failed) {
        return;
    }
    if (media_layout(s->ram + RESOURCE)) {
        media_ring(s, true);
        if (!(s->pending & RX_READY) && !s->failed && s->in_len) {
            media_ring(s, false);
            qemu_chr_fe_accept_input(&s->chr);
        }
    }
    if (s->out_len) {
        int n = qemu_chr_fe_write(&s->chr, s->output, s->out_len);
        if (n > 0) {
            s->out_len -= n;
            memmove(s->output, s->output + n, s->out_len);
        }
    }
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2);
}

void best1502x_media_write(Best1502xMedia *s, hwaddr addr, uint32_t value)
{
    if (addr == 0x4000009c) {
        s->pending &= ~value;
        qemu_set_irq(s->rx, !!(s->pending & RX_READY));
    }
}

static int media_capacity(void *opaque)
{
    Best1502xMedia *s = opaque;
    return s->failed ? 0 : sizeof(s->input) - s->in_len;
}

static void media_read(void *opaque, const uint8_t *data, int size)
{
    Best1502xMedia *s = opaque;
    memcpy(s->input + s->in_len, data, size);
    s->in_len += size;
}

static void media_event(void *opaque, QEMUChrEvent event)
{
    Best1502xMedia *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        media_fail(s, "media service disconnected");
    }
}

static void media_reset(void *opaque)
{
    Best1502xMedia *s = opaque;
    /* Keep partial stream frames intact across reset. Generation tags
     * discard old replies without losing socket framing. */
    s->generation = (s->generation + 1) & 0xffffff;
    s->failed = false;
    s->consumed[0] = s->consumed[1] = 0;
    best1502x_media_write(s, 0x4000009c, UINT32_MAX);
    s->ram[RESOURCE + 0x60] = 0;
    if (s->out_len > sizeof(s->output) - HEADER) {
        media_fail(s, "reset queue full");
        return;
    }
    memset(s->output + s->out_len, 0, HEADER);
    stl_le_p(s->output + s->out_len, (s->generation << 8) | 2);
    s->out_len += HEADER;
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2);
}

void best1502x_media_init(Best1502xMedia *s, Chardev *chr, uint8_t *ram,
                         qemu_irq rx)
{
    s->ram = ram;
    s->rx = rx;
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, media_tick, s);
    qemu_chr_fe_init(&s->chr, chr, &error_fatal);
    qemu_chr_fe_set_handlers(&s->chr, media_capacity, media_read, media_event,
                             NULL, s, NULL, true);
    qemu_register_reset(media_reset, s);
}
