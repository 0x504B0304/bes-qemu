/*
 * HIFI4 protocol peer for the BEST1700 shared-memory IPC transport.
 * This executes neither DSP instructions nor audio workloads.  The guest
 * remains responsible for virtio initialization and its audio service reply.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qjson.h"
#include "qapi/qmp/qnum.h"
#include "chardev/char-fe.h"
#include "chardev/char.h"
#include "best1700_hifi4_endpoint.h"

static void peer_object_unref(QObject *obj)
{
    qobject_unref(obj);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(QObject, peer_object_unref)

#define AP_IND  (1u << 3)
#define AP_DONE (1u << 6)
#define DSP_IND (1u << 9)
#define DSP_DONE (1u << 0)
#define CFG_SIZE 0x58
#define P65_CFG_SIZE 0x54
#define P65_CHANNEL_SIZE 0x30
#define P65_CHANNEL 1
#define P65_CHANNEL_OFFSET (P65_CHANNEL_SIZE * P65_CHANNEL)
#define P65_NOTIFY_RX 0xffffff14u
#define P65_NOTIFY_TX 0xffffff15u
#define CHANNEL_SIZE 0x34
#define RECORD_SIZE 20
#define RSC_SIZE 0xd0
#define RPMSG_HEADER_SIZE 16
#define RPMSG_NS_ADDRESS 0x35
#define RPMSG_NS_SIZE 40
#define PEER_TICK_NS 1000000
#define TOKEN_LIMIT 64
#define FS_ENDPOINT_LIMIT 16
#define REPLY_LIMIT 32
#define RPMSGFS_HEADER_SIZE 16
/* NuttX wire errno, independent of the host C runtime's errno numbering. */
#define RPMSGFS_ENOSYS 38
#define RPMSGFS_ENOENT 2
#define RPMSGFS_STAT 20
#define RPMSGFS_STAT_PATH_OFFSET 104
#define RPC_FRAME_HEADER 16
#define RPC_FRAME_LIMIT 4096
#define RPC_QUEUE_LIMIT (256 * 1024)
/* 4.x (NuttX 12.7 BES framework) hal_rmt_ipc: each side publishes an array
 * of per-channel ring states {u16 rd, u16 wr, u16, u16 count, u32 messages,
 * u32 chan_cfg, u32 rsc_begin, u32 rsc_end} through its mailbox. Messages are
 * {u32 reserved, u32 length, u32 data}; the receiver owns rd. The resource
 * table gains a third offset word, moving vdev/vrings/config by four bytes. */
#define RMT_V2_LAYOUT "rmt-ipc-v2"
#define RMT_V2_CFG_SIZE 0x60
#define RMT_V2_STATE_SIZE 0x18
#define RMT_V2_MSG_SIZE 12
#define RMT_V2_MSG_LIMIT 256
#define RMT_V2_RSC_SIZE 0x108
#define RMT_V2_RSC_SHIFT 4
#define RMT_V2_RSC_VDEV 0x4c
#define RMT_V2_RSC_CHANNEL 0xb9
#define RMT_V2_RSC_VERSION 0xbc
#define LOADER_HEADER_SIZE 0xc8

#define CONFIG_NUMBERS(F) \
    F(mailbox_ap) F(mailbox_dsp) F(peer_config) F(peer_channels) \
    F(peer_records) F(resource_table) F(resource_size) F(vring) \
    F(vring_num) F(buffer_size) F(channel_id) F(version) F(features) \
    F(image_config_offset) F(image_resource_offset) F(notify_mask) \
    F(start_token) F(reset_token) F(panic_token) F(service_address) \
    F(payload_offset) F(payload_size) F(timeout_ms) F(expected_reset_vector)

typedef struct Hifi4Config {
#define CONFIG_MEMBER(name) uint32_t name;
    CONFIG_NUMBERS(CONFIG_MEMBER)
#undef CONFIG_MEMBER
    char service_name[32];
    uint8_t *request;
    uint8_t *response;
    size_t request_size;
    size_t response_size;
    uint32_t fs_address;
    char fs_root[64];
} Hifi4Config;

typedef struct PeerReply {
    uint32_t src, dst;
    uint8_t *payload;
    size_t size;
} PeerReply;

struct Best1700Hifi4Endpoint {
    AddressSpace *as;
    qemu_irq rx_irq;
    qemu_irq done_irq;
    QEMUTimer *timer;
    Hifi4Config cfg;
    uint8_t config_template[RMT_V2_CFG_SIZE];
    uint8_t *resource_template;
    uint32_t rsc;
    uint32_t pending;
    uint32_t tokens[TOKEN_LIMIT];
    unsigned token_head, token_count;
    uint16_t next_avail[2];
    uint32_t remote_service;
    int64_t deadline;
    int64_t paused_at;
    uint64_t ipc_tx, ipc_rx, rpmsg_tx, rpmsg_rx, resets, unsupported;
    bool started, published, transport_ready, ns_sent, ns_bound;
    bool request_sent, service_ready, tx_busy;
    bool paused;
    bool p65;
    bool v2;
    uint16_t v2_messages;
    uint32_t records_size;
    const char *error;
    uint32_t fs_clients[FS_ENDPOINT_LIMIT];
    PeerReply replies[REPLY_LIMIT];
    unsigned reply_head, reply_count;
    uint64_t fs_rejected;
    uint64_t fs_root_stats;
    CharBackend rpc;
    GByteArray *rpc_in, *rpc_out;
    bool rpc_attached, rpc_connected;
    uint64_t rpc_rx, rpc_tx;
    uint32_t rpc_generation;
};

static void peer_tick(void *opaque);

static void update_irq(Best1700Hifi4Endpoint *s)
{
    qemu_set_irq(s->rx_irq, !!(s->pending & DSP_IND));
    qemu_set_irq(s->done_irq, !!(s->pending & AP_DONE));
}

static void fail(Best1700Hifi4Endpoint *s, const char *reason)
{
    if (!s->error) {
        s->error = reason;
        s->service_ready = false;
        timer_del(s->timer);
        qemu_log_mask(LOG_GUEST_ERROR, "%s audio: %s\n",
                      s->p65 ? "best1502p" : "best1700 hifi4", reason);
    }
}

static bool read_mem(Best1700Hifi4Endpoint *s, uint32_t addr,
                     void *data, size_t size)
{
    MemTxAttrs attrs = { .secure = false, .memory = true };
    if ((uint64_t)addr + size > (1ULL << 32) ||
        address_space_read(s->as, addr, attrs, data, size) != MEMTX_OK) {
        fail(s, "guest shared-memory read failed");
        return false;
    }
    return true;
}

static bool write_mem(Best1700Hifi4Endpoint *s, uint32_t addr,
                      const void *data, size_t size)
{
    MemTxAttrs attrs = { .secure = false, .memory = true };
    if ((uint64_t)addr + size > (1ULL << 32) ||
        address_space_write(s->as, addr, attrs, data, size) != MEMTX_OK) {
        fail(s, "guest shared-memory write failed");
        return false;
    }
    return true;
}

static bool read32(Best1700Hifi4Endpoint *s, uint32_t addr, uint32_t *value)
{
    uint8_t data[4];
    if (!read_mem(s, addr, data, sizeof(data))) {
        return false;
    }
    *value = ldl_le_p(data);
    return true;
}

static bool write32(Best1700Hifi4Endpoint *s, uint32_t addr, uint32_t value)
{
    uint8_t data[4];
    stl_le_p(data, value);
    return write_mem(s, addr, data, sizeof(data));
}

static bool write16(Best1700Hifi4Endpoint *s, uint32_t addr, uint16_t value)
{
    uint8_t data[2];
    stw_le_p(data, value);
    return write_mem(s, addr, data, sizeof(data));
}

static uint32_t ring_bytes(uint32_t num)
{
    return QEMU_ALIGN_UP(16 * num + 2 * (num + 3), 8) + 8 * num + 6;
}

/* Resource-table vdev/vring/config offsets are expressed in the 3.x layout. */
static uint32_t rsc_field(const Best1700Hifi4Endpoint *s, uint32_t offset)
{
    return offset + (s->v2 ? RMT_V2_RSC_SHIFT : 0);
}

static void schedule(Best1700Hifi4Endpoint *s)
{
    if (s->started && !s->paused && !s->error) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  PEER_TICK_NS);
    }
}

static void queue_token(Best1700Hifi4Endpoint *s, uint32_t token)
{
    if (s->token_count == TOKEN_LIMIT) {
        fail(s, "IPC notification queue overflow");
        return;
    }
    s->tokens[(s->token_head + s->token_count) % TOKEN_LIMIT] = token;
    s->token_count++;
}

static void notify_ring(Best1700Hifi4Endpoint *s, unsigned ring)
{
    uint32_t id;
    /* The AP allocates notify IDs when it configures the resource table.
     * These are not queue indices: a vdev typically takes ID 0, leaving
     * IDs 1 and 2 for its rings. A wrong ID can strand an asynchronous
     * reply until an unrelated guest transmission happens to wake RX. */
    if (!read32(s, s->rsc + rsc_field(s, 0x70) + ring * 20, &id)) {
        return;
    }
    if (id != UINT32_MAX && id > 0xff) {
        fail(s, "guest virtqueue notify ID exceeds IPC token range");
        return;
    }
    queue_token(s, s->p65 ? (ring ? P65_NOTIFY_TX : P65_NOTIFY_RX) :
                s->cfg.notify_mask | (id & 0xff));
}

static uint32_t peer_channel(const Best1700Hifi4Endpoint *s)
{
    return s->cfg.peer_channels + (s->p65 ? P65_CHANNEL_OFFSET : 0);
}

/* 4.x: append one zero-length message to the DSP-owned channel 0 ring. */
static bool send_rmt_v2(Best1700Hifi4Endpoint *s, uint32_t token)
{
    uint8_t state[4], message[RMT_V2_MSG_SIZE] = { 0 };
    uint16_t rd, wr, next;
    if (!read_mem(s, s->cfg.peer_channels, state, sizeof(state))) {
        return false;
    }
    rd = lduw_le_p(state);
    wr = lduw_le_p(state + 2);
    if (rd >= s->v2_messages || wr >= s->v2_messages) {
        fail(s, "guest IPC ring index is invalid");
        return false;
    }
    next = (wr + 1) % s->v2_messages;
    if (next == rd) {
        return false; /* Ring full: keep the token queued. */
    }
    stl_le_p(message + 8, token);
    return write_mem(s, s->cfg.peer_records + wr * RMT_V2_MSG_SIZE,
                     message, sizeof(message)) &&
           write16(s, s->cfg.peer_channels + 2, next);
}

static void send_token(Best1700Hifi4Endpoint *s)
{
    uint8_t record[RECORD_SIZE] = { 0 };
    if (s->tx_busy || !s->token_count || s->error) {
        return;
    }
    if (s->v2) {
        if (!send_rmt_v2(s, s->tokens[s->token_head])) {
            return;
        }
    } else {
        /* Zero-length IPC messages carry the notification in the data field. */
        stl_le_p(record + 8, s->tokens[s->token_head]);
        record[16] = 1;
        if (!write_mem(s, s->cfg.peer_records, record, sizeof(record)) ||
            !write32(s, peer_channel(s) + 4, s->cfg.peer_records)) {
            return;
        }
    }
    s->token_head = (s->token_head + 1) % TOKEN_LIMIT;
    s->token_count--;
    s->tx_busy = true;
    s->pending |= DSP_IND;
    s->ipc_tx++;
    update_irq(s);
}

/* 4.x: the AP reads only the channel-0 ring state published through the
 * mailbox; the DSP configuration itself stays in the image. */
static bool publish_rmt_v2(Best1700Hifi4Endpoint *s, const uint8_t *rsc,
                           const uint8_t *zero, uint32_t buffer_bytes)
{
    Hifi4Config *c = &s->cfg;
    uint8_t states[RMT_V2_STATE_SIZE * 2] = { 0 };
    g_autofree uint8_t *messages = g_malloc0(s->records_size);

    stw_le_p(states + 6, s->v2_messages);
    stl_le_p(states + 8, c->peer_records);
    stl_le_p(states + 0x10, c->resource_table);
    stl_le_p(states + 0x14, c->resource_table + c->resource_size);
    return write_mem(s, c->vring, zero, buffer_bytes) &&
           write_mem(s, c->peer_records, messages, s->records_size) &&
           write_mem(s, c->peer_channels, states, sizeof(states)) &&
           write_mem(s, c->resource_table, rsc, c->resource_size) &&
           write32(s, c->mailbox_dsp, c->peer_channels);
}

static bool publish_peer(Best1700Hifi4Endpoint *s)
{
    Hifi4Config *c = &s->cfg;
    uint8_t config[CFG_SIZE];
    uint8_t channels[CHANNEL_SIZE * 2] = { 0 };
    g_autofree uint8_t *rsc = g_memdup2(s->resource_template, c->resource_size);
    uint32_t buffer_bytes = QEMU_ALIGN_UP(ring_bytes(c->vring_num), 8) +
                            c->vring_num * c->buffer_size;
    g_autofree uint8_t *zero = g_malloc0(buffer_bytes);
    uint8_t *resource = rsc + (s->rsc - c->resource_table);
    bool published;

    memcpy(config, s->config_template, sizeof(config));
    stl_le_p(config + 4, c->mailbox_ap);
    stl_le_p(config + 8, c->mailbox_dsp);
    if (s->p65) {
        uint8_t *channel = channels + P65_CHANNEL_OFFSET;
        stl_le_p(config + 0x34, 0x00030002);
        stl_le_p(config + 0x38, c->peer_channels);
        stl_le_p(config + 0x3c, c->peer_records);
        stl_le_p(config + 0x4c, c->resource_table);
        stl_le_p(config + 0x50, c->resource_table + c->resource_size);
        stl_le_p(channel, c->peer_config);
        channel[0x2b] = 1;
        channel[0x2f] = 1;
    } else {
        stl_le_p(config + 0x3c, c->peer_channels);
        stl_le_p(config + 0x40, c->peer_records);
        stl_le_p(config + 0x50, c->resource_table);
        stl_le_p(config + 0x54, c->resource_table + c->resource_size);
        stl_le_p(channels, c->peer_config);
        stl_le_p(channels + 0xc, c->peer_records);
        stw_le_p(channels + 0x2c, lduw_le_p(config + 0x3a));
        channels[0x33] = 1;
    }

    /* The peer advertises one RPMsg vdev. The AP owns ring 1 and DRIVER_OK.
     * The 4.x image template already carries its offset table. */
    if (!s->v2) {
        stl_le_p(resource + 0x10, 0x48);
    }
    stl_le_p(resource + rsc_field(s, 0x48), 3);
    stl_le_p(resource + rsc_field(s, 0x4c), 7);
    stl_le_p(resource + rsc_field(s, 0x50), UINT32_MAX);
    stl_le_p(resource + rsc_field(s, 0x54), c->features);
    stl_le_p(resource + rsc_field(s, 0x58), 0);
    stl_le_p(resource + rsc_field(s, 0x5c), 0x40);
    resource[rsc_field(s, 0x60)] = 0;
    resource[rsc_field(s, 0x61)] = 2;
    stl_le_p(resource + rsc_field(s, 0x64), c->vring);
    stl_le_p(resource + rsc_field(s, 0x68), 8);
    stl_le_p(resource + rsc_field(s, 0x6c), c->vring_num);
    stl_le_p(resource + rsc_field(s, 0x70), UINT32_MAX);
    stl_le_p(resource + rsc_field(s, 0x90), c->buffer_size);
    if (s->v2) {
        /* 4.x config names each side's buffer area: ring, then buffers. */
        stl_le_p(resource + rsc_field(s, 0x9c),
                 c->vring + QEMU_ALIGN_UP(ring_bytes(c->vring_num), 8));
        stl_le_p(resource + rsc_field(s, 0xa0), 0);
        published = publish_rmt_v2(s, rsc, zero, buffer_bytes);
    } else {
        published =
            write_mem(s, c->vring, zero, buffer_bytes) &&
            write_mem(s, c->peer_config, config,
                      s->p65 ? P65_CFG_SIZE : CFG_SIZE) &&
            write_mem(s, c->peer_channels, channels,
                      s->p65 ? P65_CHANNEL_SIZE * 2 : sizeof(channels)) &&
            write_mem(s, c->resource_table, rsc, c->resource_size) &&
            write32(s, c->mailbox_dsp, c->peer_config);
    }
    if (!published) {
        return false;
    }
    s->published = true;
    queue_token(s, c->start_token);
    return true;
}

typedef struct PeerDescriptor {
    uint32_t ring, used, data, length;
    uint16_t id;
} PeerDescriptor;

/* A remote virtio peer consumes the AP-owned available ring and produces
 * used entries.  No descriptor is completed without reading its contents. */
static int get_descriptor(Best1700Hifi4Endpoint *s, unsigned ring,
                          PeerDescriptor *desc)
{
    uint8_t rsc[20], avail[4], index[2], raw[16];
    uint32_t base, num, align;
    uint16_t count;
    uint64_t data;
    if (!read_mem(s, s->rsc + rsc_field(s, 0x64) + ring * 20,
                  rsc, sizeof(rsc))) {
        return -1;
    }
    base = ldl_le_p(rsc);
    align = ldl_le_p(rsc + 4);
    num = ldl_le_p(rsc + 8);
    if (!base || (base & 3) || num != s->cfg.vring_num || align != 8 ||
        (uint64_t)base + ring_bytes(num) > UINT32_MAX) {
        fail(s, "invalid guest virtqueue layout");
        return -1;
    }
    if (!read_mem(s, base + 16 * num, avail, sizeof(avail))) {
        return -1;
    }
    count = lduw_le_p(avail + 2) - s->next_avail[ring];
    if (!count) {
        return 0;
    }
    if (count > num) {
        fail(s, "guest virtqueue available index overrun");
        return -1;
    }
    if (!read_mem(s, base + 16 * num + 4 +
                  2 * (s->next_avail[ring] % num), index, sizeof(index))) {
        return -1;
    }
    desc->id = lduw_le_p(index);
    if (desc->id >= num ||
        !read_mem(s, base + 16 * desc->id, raw, sizeof(raw))) {
        fail(s, "guest virtqueue descriptor index invalid");
        return -1;
    }
    data = ldq_le_p(raw);
    desc->length = ldl_le_p(raw + 8);
    if (!data || data > UINT32_MAX || desc->length > s->cfg.buffer_size ||
        desc->length < RPMSG_HEADER_SIZE ||
        data + desc->length > (1ULL << 32) ||
        lduw_le_p(raw + 12) != (ring == 0 ? 2 : 0)) {
        fail(s, "unsupported or invalid RPMsg descriptor");
        return -1;
    }
    desc->data = data;
    desc->ring = base;
    desc->used = base + QEMU_ALIGN_UP(16 * num + 2 * (num + 3), align);
    return 1;
}

static bool complete_descriptor(Best1700Hifi4Endpoint *s, unsigned ring,
                                 PeerDescriptor *desc, uint32_t length)
{
    uint8_t raw[4], used[8];
    uint16_t index;
    if (!read_mem(s, desc->used, raw, sizeof(raw))) {
        return false;
    }
    index = lduw_le_p(raw + 2);
    stl_le_p(used, desc->id);
    stl_le_p(used + 4, length);
    if (!write_mem(s, desc->used + 4 + 8 * (index % s->cfg.vring_num),
                   used, sizeof(used)) ||
        !write16(s, desc->used + 2, index + 1)) {
        return false;
    }
    s->next_avail[ring]++;
    return true;
}

static bool send_rpmsg(Best1700Hifi4Endpoint *s, uint32_t src, uint32_t dst,
                       const uint8_t *payload, size_t size)
{
    PeerDescriptor desc;
    g_autofree uint8_t *message = NULL;
    int ready = get_descriptor(s, 0, &desc);
    if (ready <= 0) {
        return false;
    }
    if (size + RPMSG_HEADER_SIZE > desc.length) {
        fail(s, "guest RPMsg receive buffer is too small");
        return false;
    }
    message = g_malloc0(RPMSG_HEADER_SIZE + size);
    stl_le_p(message, src);
    stl_le_p(message + 4, dst);
    stw_le_p(message + 12, size);
    memcpy(message + RPMSG_HEADER_SIZE, payload, size);
    if (!write_mem(s, desc.data, message, RPMSG_HEADER_SIZE + size) ||
        !complete_descriptor(s, 0, &desc, RPMSG_HEADER_SIZE + size)) {
        return false;
    }
    s->rpmsg_tx++;
    notify_ring(s, 0);
    return true;
}

static void clear_replies(Best1700Hifi4Endpoint *s)
{
    for (unsigned i = 0; i < REPLY_LIMIT; i++) {
        g_free(s->replies[i].payload);
        memset(&s->replies[i], 0, sizeof(s->replies[i]));
    }
    s->reply_head = s->reply_count = 0;
}

static bool queue_reply(Best1700Hifi4Endpoint *s, uint32_t src, uint32_t dst,
                        const uint8_t *payload, size_t size)
{
    PeerReply *reply;
    if (s->reply_count == REPLY_LIMIT) {
        fail(s, "RPMsg reply queue overflow");
        return false;
    }
    reply = &s->replies[(s->reply_head + s->reply_count) % REPLY_LIMIT];
    *reply = (PeerReply) { src, dst, g_memdup2(payload, size), size };
    s->reply_count++;
    return true;
}

/* Optional host service peer. Frames are little-endian {kind,len,src,dst}.
 * Kind 1 carries an unmodified RPMsg payload; kind 2 resets the peer. This
 * transport contains no media RPC semantics or firmware addresses. Writes
 * never block the emulation thread; bounded queues provide backpressure. */
static void rpc_flush(Best1700Hifi4Endpoint *s)
{
    if (s->rpc_connected && s->rpc_out->len) {
        int n = qemu_chr_fe_write(&s->rpc, s->rpc_out->data, s->rpc_out->len);
        if (n > 0) {
            g_byte_array_remove_range(s->rpc_out, 0, n);
        }
    }
}

static bool rpc_frame(Best1700Hifi4Endpoint *s, uint32_t kind,
                      uint32_t src, uint32_t dst,
                      const uint8_t *payload, size_t size)
{
    uint8_t header[RPC_FRAME_HEADER];
    if (!s->rpc_connected || size > RPC_FRAME_LIMIT ||
        s->rpc_out->len + sizeof(header) + size > RPC_QUEUE_LIMIT) {
        return false;
    }
    stl_le_p(header, kind | (s->rpc_generation << 8));
    stl_le_p(header + 4, size);
    stl_le_p(header + 8, src);
    stl_le_p(header + 12, dst);
    g_byte_array_append(s->rpc_out, header, sizeof(header));
    if (size) {
        g_byte_array_append(s->rpc_out, payload, size);
    }
    rpc_flush(s);
    return true;
}

static void rpc_receive_frames(Best1700Hifi4Endpoint *s)
{
    while (s->rpc_in->len >= RPC_FRAME_HEADER && s->reply_count < REPLY_LIMIT) {
        uint8_t *data = s->rpc_in->data;
        uint32_t kind = ldl_le_p(data), size = ldl_le_p(data + 4);
        uint32_t src = ldl_le_p(data + 8), dst = ldl_le_p(data + 12);
        if ((kind & 255) != 1 || size > s->cfg.buffer_size - RPMSG_HEADER_SIZE ||
            src < 1024 || src >= 0xffffff00u ||
            (dst != RPMSG_NS_ADDRESS && (dst < 1024 || dst >= 0xffffff00u)) ||
            src == s->cfg.service_address || src == s->cfg.fs_address) {
            fail(s, "invalid host RPMsg service frame");
            g_byte_array_set_size(s->rpc_in, 0);
            return;
        }
        if (s->rpc_in->len < RPC_FRAME_HEADER + size) {
            break;
        }
        if ((kind >> 8) != s->rpc_generation) {
            g_byte_array_remove_range(s->rpc_in, 0, RPC_FRAME_HEADER + size);
            continue; /* Never inject a pre-reset peer reply into a new guest. */
        }
        queue_reply(s, src, dst, data + RPC_FRAME_HEADER, size);
        s->rpc_rx++;
        g_byte_array_remove_range(s->rpc_in, 0, RPC_FRAME_HEADER + size);
    }
}

static int rpc_can_read(void *opaque)
{
    Best1700Hifi4Endpoint *s = opaque;
    return s->error || s->paused || !s->transport_ready ? 0 :
           RPC_QUEUE_LIMIT - s->rpc_in->len;
}

static void rpc_read(void *opaque, const uint8_t *data, int size)
{
    Best1700Hifi4Endpoint *s = opaque;
    g_byte_array_append(s->rpc_in, data, size);
    rpc_receive_frames(s);
}

static void rpc_event(void *opaque, QEMUChrEvent event)
{
    Best1700Hifi4Endpoint *s = opaque;
    if (event == CHR_EVENT_OPENED) {
        s->rpc_connected = true;
        rpc_frame(s, 2, 0, 0, NULL, 0);
    } else if (event == CHR_EVENT_CLOSED) {
        s->rpc_connected = false;
        g_byte_array_set_size(s->rpc_in, 0);
        g_byte_array_set_size(s->rpc_out, 0);
        /* Losing the peer must not leave guest connect/read waiters hung. */
        if (s->started) {
            fail(s, "host RPMsg service disconnected");
        }
    }
}

static void send_replies(Best1700Hifi4Endpoint *s)
{
    while (s->reply_count && !s->error) {
        PeerReply *reply = &s->replies[s->reply_head];
        if (!send_rpmsg(s, reply->src, reply->dst, reply->payload, reply->size)) {
            return; /* Retain the reply until the AP supplies an RX buffer. */
        }
        g_free(reply->payload);
        memset(reply, 0, sizeof(*reply));
        s->reply_head = (s->reply_head + 1) % REPLY_LIMIT;
        s->reply_count--;
    }
}

/* Optional explicit unavailable or empty filesystem peer. It binds the
 * client's NS announcement and replies through the normal rings. Empty mode
 * has exactly one configured directory and no files. No guest cookie is ever
 * dereferenced by the host.
 * Protocol: Apache NuttX fs/rpmsgfs/rpmsgfs.h, 16-byte LE header and NS prefix.
 */
static bool receive_fs(Best1700Hifi4Endpoint *s, uint32_t src, uint32_t dst,
                       const uint8_t *payload, size_t size)
{
    unsigned slot;
    if (!s->cfg.fs_address || src < 1024 || src >= 0xffffff00u) {
        return false;
    }
    for (slot = 0; slot < FS_ENDPOINT_LIMIT; slot++) {
        if (s->fs_clients[slot] == src) {
            break;
        }
    }
    if (dst == RPMSG_NS_ADDRESS && size == RPMSG_NS_SIZE &&
        !memcmp(payload, "rpmsgfs-", 8) && payload[8] &&
        memchr(payload, 0, 32) && ldl_le_p(payload + 32) == src) {
        uint32_t flag = ldl_le_p(payload + 36);
        if (flag == 1) {
            if (slot < FS_ENDPOINT_LIMIT) {
                s->fs_clients[slot] = 0;
            }
            return true;
        }
        if (flag != 0) {
            return false;
        }
        if (slot == FS_ENDPOINT_LIMIT) {
            for (slot = 0; slot < FS_ENDPOINT_LIMIT; slot++) {
                if (!s->fs_clients[slot]) {
                    break;
                }
            }
        }
        if (slot == FS_ENDPOINT_LIMIT) {
            fail(s, "RPMsgFS endpoint limit exceeded");
        } else {
            uint8_t ack[RPMSG_NS_SIZE];
            memcpy(ack, payload, sizeof(ack));
            stl_le_p(ack + 32, s->cfg.fs_address);
            stl_le_p(ack + 36, 2); /* NS CREATE_ACK binds the remote address. */
            if (queue_reply(s, s->cfg.fs_address, RPMSG_NS_ADDRESS,
                            ack, sizeof(ack))) {
                s->fs_clients[slot] = src;
            }
        }
        return true;
    }
    if (dst == s->cfg.fs_address && slot < FS_ENDPOINT_LIMIT &&
        size >= RPMSGFS_HEADER_SIZE && size + RPMSG_HEADER_SIZE <= s->cfg.buffer_size &&
        ldl_le_p(payload) >= 1 && ldl_le_p(payload) <= 26 &&
        ldq_le_p(payload + 8)) {
        g_autofree uint8_t *reply = g_memdup2(payload, size);
        bool root_stat = false;
        if (s->cfg.fs_root[0] && ldl_le_p(payload) == RPMSGFS_STAT &&
            size > RPMSGFS_STAT_PATH_OFFSET) {
            const uint8_t *path = payload + RPMSGFS_STAT_PATH_OFFSET;
            const uint8_t *end = memchr(path, 0, size - RPMSGFS_STAT_PATH_OFFSET);
            if (end) {
                size_t len = end - path;
                while (len > 1 && path[len - 1] == '/') {
                    len--;
                }
                root_stat = len == strlen(s->cfg.fs_root) &&
                            !memcmp(path, s->cfg.fs_root, len);
            }
        }
        if (root_stat) {
            memset(reply + RPMSGFS_HEADER_SIZE, 0,
                   RPMSGFS_STAT_PATH_OFFSET - RPMSGFS_HEADER_SIZE);
            stl_le_p(reply + 20, 0040000 | 0555); /* Wire S_IFDIR, read-only. */
            stw_le_p(reply + 102, 2); /* Wire st_nlink. */
            stl_le_p(reply + 4, 0);
        } else {
            /* Preserve command/cookie/layout. No file handles or contents. */
            stl_le_p(reply + 4, (uint32_t)-(s->cfg.fs_root[0] ?
                                         RPMSGFS_ENOENT : RPMSGFS_ENOSYS));
        }
        if (queue_reply(s, s->cfg.fs_address, src, reply, size)) {
            if (root_stat) {
                s->fs_root_stats++;
            } else {
                s->fs_rejected++;
            }
        }
        return true;
    }
    return false;
}

static void receive_rpmsg(Best1700Hifi4Endpoint *s)
{
    for (unsigned i = 0; i < s->cfg.vring_num && !s->error; i++) {
        PeerDescriptor desc;
        uint32_t src, dst;
        uint16_t size;
        g_autofree uint8_t *message = NULL;
        const uint8_t *payload;
        if (get_descriptor(s, 1, &desc) <= 0) {
            break;
        }
        if (s->rpc_attached && s->rpc_out->len + RPC_FRAME_HEADER +
            desc.length > RPC_QUEUE_LIMIT) {
            break; /* Leave the descriptor owned by the AP until drained. */
        }
        message = g_malloc(desc.length);
        if (!read_mem(s, desc.data, message, desc.length)) {
            break;
        }
        src = ldl_le_p(message);
        dst = ldl_le_p(message + 4);
        size = lduw_le_p(message + 12);
        payload = message + RPMSG_HEADER_SIZE;
        if (size > desc.length - RPMSG_HEADER_SIZE) {
            fail(s, "guest RPMsg payload exceeds descriptor");
            break;
        }
        if (receive_fs(s, src, dst, payload, size)) {
            /* Only the explicitly configured unavailable service is bound. */
        } else if (dst == RPMSG_NS_ADDRESS && size == RPMSG_NS_SIZE &&
            !memcmp(payload, s->cfg.service_name, sizeof(s->cfg.service_name))) {
            uint32_t flag = ldl_le_p(payload + 36);
            if (flag == 2 && s->ns_sent && src >= 1024 &&
                src < 0xffffff00u && src == ldl_le_p(payload + 32)) {
                s->remote_service = src;
                s->ns_bound = true;
            } else if (flag == 1) {
                fail(s, "guest audio service was removed");
            } else {
                s->unsupported++;
            }
        } else if (dst == s->cfg.service_address && s->ns_bound &&
                   src == s->remote_service && s->request_sent) {
            if (size == s->cfg.response_size &&
                !memcmp(payload, s->cfg.response, size)) {
                s->service_ready = true;
            } else {
                fail(s, "guest audio capability response did not match profile");
            }
        } else {
            if (rpc_frame(s, 1, src, dst, payload, size)) {
                s->rpc_tx++;
            } else {
                /* No host service configured: never invent an RPC result. */
                s->unsupported++;
            }
        }
        if (!complete_descriptor(s, 1, &desc, desc.length)) {
            break;
        }
        s->rpmsg_rx++;
        notify_ring(s, 1);
    }
}

/* Returns false once a control token has ended this transport instance. */
static bool receive_token(Best1700Hifi4Endpoint *s, uint32_t length,
                          uint32_t token)
{
    if (length != 0 || (token & 0xffffff00u) != s->cfg.notify_mask) {
        s->unsupported++;
    } else if (token == s->cfg.panic_token) {
        fail(s, "guest reported a peer panic");
        return false;
    } else if (token == s->cfg.reset_token) {
        /* A reset request invalidates the transport until reset release. */
        best1700_hifi4_reset(s);
        return false;
    }
    s->ipc_rx++;
    return true;
}

/* 4.x: consume the AP's channel 0 ring and publish the DSP read index. */
static bool receive_rmt_v2(Best1700Hifi4Endpoint *s, uint32_t state)
{
    uint8_t raw[RMT_V2_MSG_SIZE];
    uint32_t list;
    uint16_t rd, wr, count;
    if ((state & 3) || state > UINT32_MAX - RMT_V2_STATE_SIZE ||
        !read_mem(s, state, raw, sizeof(raw))) {
        fail(s, "guest IPC configuration pointer is invalid");
        return false;
    }
    rd = lduw_le_p(raw);
    wr = lduw_le_p(raw + 2);
    count = lduw_le_p(raw + 6);
    list = ldl_le_p(raw + 8);
    if (count < 2 || count > RMT_V2_MSG_LIMIT || rd >= count || wr >= count ||
        !list || (list & 3) ||
        (uint64_t)list + count * RMT_V2_MSG_SIZE > UINT32_MAX) {
        fail(s, "invalid guest IPC message list");
        return false;
    }
    while (rd != wr) {
        if (!read_mem(s, list + rd * RMT_V2_MSG_SIZE, raw, sizeof(raw)) ||
            !receive_token(s, ldl_le_p(raw + 4), ldl_le_p(raw + 8))) {
            return false;
        }
        rd = (rd + 1) % count;
        if (!write16(s, state, rd)) {
            return false;
        }
    }
    return true;
}

static void receive_ipc(Best1700Hifi4Endpoint *s)
{
    uint32_t cfg, channels, node;
    if (!read32(s, s->cfg.mailbox_ap, &cfg) || !cfg) {
        return;
    }
    if (s->v2) {
        if (!receive_rmt_v2(s, cfg)) {
            return;
        }
    } else {
        if ((cfg & 3) || cfg > UINT32_MAX - CFG_SIZE ||
            !read32(s, cfg + (s->p65 ? 0x38 : 0x3c), &channels) || !channels ||
            (channels & 3) || channels > UINT32_MAX - 2 * CHANNEL_SIZE ||
            !read32(s, channels + (s->p65 ? P65_CHANNEL_OFFSET : 0) + 4, &node)) {
            fail(s, "guest IPC configuration pointer is invalid");
            return;
        }
        for (unsigned i = 0; node; i++) {
            uint8_t raw[RECORD_SIZE];
            if (i == 32 || (node & 3) || !read_mem(s, node, raw, sizeof(raw))) {
                fail(s, "invalid guest IPC message list");
                return;
            }
            if (!receive_token(s, ldl_le_p(raw + 4), ldl_le_p(raw + 8))) {
                return;
            }
            node = ldl_le_p(raw);
        }
    }
    s->pending &= ~AP_IND;
    s->pending |= AP_DONE;
    update_irq(s);
}

static void peer_tick(void *opaque)
{
    Best1700Hifi4Endpoint *s = opaque;
    uint8_t status[2];
    uint32_t ring1;
    if (!s->started || s->paused || s->error) {
        return;
    }
    if (!s->published && !publish_peer(s)) {
        return;
    }
    if (s->pending & DSP_DONE) {
        s->pending &= ~DSP_DONE;
        s->tx_busy = false;
        /* 4.x: the AP advances the DSP ring's read index itself. */
        if (!s->v2 && !write32(s, peer_channel(s) + 4, 0)) {
            return;
        }
    }
    if (s->pending & AP_IND) {
        receive_ipc(s);
    }
    if (s->error || !s->started) {
        return;
    }
    if (!read_mem(s, s->rsc + rsc_field(s, 0x60), status, sizeof(status)) ||
        !read32(s, s->rsc + rsc_field(s, 0x78), &ring1)) {
        return;
    }
    if (status[0] & 0xc0) {
        fail(s, "guest virtio endpoint requested reset or reported failure");
        return;
    }
    if ((status[0] & 4) && ring1 && status[1] == 2) {
        s->transport_ready = true;
        if (s->rpc_attached) {
            rpc_flush(s);
            rpc_receive_frames(s);
            qemu_chr_fe_accept_input(&s->rpc);
        }
        receive_rpmsg(s);
        send_replies(s);
        if (s->p65) {
            s->service_ready = s->rpc_connected;
        } else if (!s->ns_sent && !s->error) {
            uint8_t ns[RPMSG_NS_SIZE] = { 0 };
            memcpy(ns, s->cfg.service_name, sizeof(s->cfg.service_name));
            stl_le_p(ns + 32, s->cfg.service_address);
            s->ns_sent = send_rpmsg(s, s->cfg.service_address,
                                   RPMSG_NS_ADDRESS, ns, sizeof(ns));
        }
        if (s->ns_bound && !s->request_sent && !s->error) {
            s->request_sent = send_rpmsg(s, s->cfg.service_address,
                                         s->remote_service,
                                         s->cfg.request, s->cfg.request_size);
        }
    }
    send_token(s);
    if (!s->service_ready &&
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->deadline) {
        fail(s, "guest IPC or audio service handshake timed out");
        return;
    }
    schedule(s);
}

static bool uint_field(QDict *dict, const char *name, uint32_t *value,
                        Error **errp)
{
    QNum *number = qobject_to(QNum, qdict_get(dict, name));
    int64_t integer;
    if (!number || !qnum_get_try_int(number, &integer) || integer < 0 ||
        integer > UINT32_MAX) {
        error_setg(errp, "HIFI4 endpoint %s must be uint32", name);
        return false;
    }
    *value = integer;
    return true;
}

static uint8_t *hex_bytes(const char *text, size_t *length, Error **errp)
{
    uint8_t *result;
    if (!text || !*text || strlen(text) % 2 || strlen(text) > 2048) {
        error_setg(errp, "HIFI4 endpoint requires a bounded hexadecimal message");
        return NULL;
    }
    *length = strlen(text) / 2;
    result = g_malloc(*length);
    for (size_t i = 0; i < *length; i++) {
        int hi = g_ascii_xdigit_value(text[i * 2]);
        int lo = g_ascii_xdigit_value(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            error_setg(errp, "HIFI4 endpoint message contains invalid hex");
            g_free(result);
            return NULL;
        }
        result[i] = hi * 16 + lo;
    }
    return result;
}

static bool digest_matches(const uint8_t *data, size_t size, const char *hash)
{
    g_autofree char *actual = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                        data, size);
    return hash && strlen(hash) == 64 && !strcmp(actual, hash);
}

static bool in_range(uint32_t address, uint64_t length,
                     uint32_t base, uint32_t size)
{
    return address >= base && (uint64_t)address + length <= (uint64_t)base + size;
}

static bool layout_disjoint(const Best1700Hifi4Endpoint *s)
{
    const Hifi4Config *c = &s->cfg;
    struct { uint32_t address; uint64_t size; } regions[] = {
        { c->mailbox_ap, 4 }, { c->mailbox_dsp, 4 },
        /* 4.x publishes no configuration copy; peer_config must be zero. */
        { c->peer_config, s->v2 ? 0 : CFG_SIZE },
        { c->peer_channels, s->v2 ? 2 * RMT_V2_STATE_SIZE : 2 * CHANNEL_SIZE },
        { c->peer_records, s->records_size },
        { c->resource_table, c->resource_size },
        { c->vring, QEMU_ALIGN_UP(ring_bytes(c->vring_num), 8) +
                     c->vring_num * c->buffer_size },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(regions); i++) {
        if (regions[i].address & 3) {
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            if (regions[i].address < regions[j].address + regions[j].size &&
                regions[j].address < regions[i].address + regions[i].size) {
                return false;
            }
        }
    }
    return !(c->vring & 7);
}

static bool valid_capability_message(const uint8_t *data, size_t size,
                                      bool response)
{
    return size == 20 && data[0] == 1 && data[1] == (response ? 16 : 0) &&
           lduw_le_p(data + 2) == size && data[4] == 16 &&
           data[5] == 0 && data[6] == 0;
}

/* The image's own hal_rmt_ipc_cfg selects its layout: 3.x keeps 0x00200002
 * at +0x38; 4.x packs {wake lock, two channels, message total} at +0x0c. */
static bool template_is_v2(const uint8_t *config)
{
    return ldl_le_p(config + 0x38) != 0x00200002 && config[0x0d] == 2 &&
           lduw_le_p(config + 0x0e) >= 2;
}

/* 4.x template: +0x14 ring states, +0x18 message pool, +0x1c per-channel
 * message counts (in the image), +0x28/+0x2c resource tables. */
static bool load_rmt_v2(Best1700Hifi4Endpoint *s, const uint8_t *payload,
                        size_t image_size, int64_t alias_delta,
                        uint32_t dtcm_base, uint32_t dtcm_size)
{
    const uint8_t *t = s->config_template;
    Hifi4Config *c = &s->cfg;
    /* Loader section 0 starts right after the fixed header: image base. */
    uint32_t counts = ldl_le_p(t + 0x1c) -
                      (ldl_le_p(payload + 0x34) - LOADER_HEADER_SIZE);

    if (ldl_le_p(t + 4) != c->mailbox_ap || ldl_le_p(t + 8) != c->mailbox_dsp ||
        !ldl_le_p(t + 0x10) ||
        (int64_t)ldl_le_p(t + 0x14) + alias_delta != c->peer_channels ||
        (int64_t)ldl_le_p(t + 0x18) + alias_delta != c->peer_records ||
        (int64_t)ldl_le_p(t + 0x28) + alias_delta != c->resource_table ||
        (int64_t)ldl_le_p(t + 0x2c) + alias_delta !=
            (int64_t)c->resource_table + c->resource_size ||
        (counts & 1) || (uint64_t)counts + 4 > image_size) {
        return false;
    }
    s->v2_messages = lduw_le_p(payload + counts);
    s->records_size = s->v2_messages * RMT_V2_MSG_SIZE;
    return s->v2_messages >= 2 && s->v2_messages <= RMT_V2_MSG_LIMIT &&
           s->v2_messages <= lduw_le_p(t + 0x0e) &&
           in_range(c->peer_records, s->records_size, dtcm_base, dtcm_size) &&
           layout_disjoint(s);
}

static bool load_profile(Best1700Hifi4Endpoint *s, const char *profile,
                          const char *image, Error **errp)
{
    g_autofree char *json = NULL;
    g_autofree char *binary = NULL;
    g_autoptr(QObject) root_object = NULL;
    QDict *root, *ipc, *dict, *images, *audio, *memory;
    const char *name, *schema;
    const uint8_t *payload;
    size_t image_size;
    uint32_t dtcm_base, dtcm_size, itcm_size;
    int64_t alias_delta;
    Hifi4Config *c = &s->cfg;
    GError *error = NULL;
    unsigned numeric_fields = 0;

    if (!g_file_get_contents(profile, &json, NULL, &error)) {
        error_setg(errp, "cannot read HIFI4 profile: %s", error->message);
        g_error_free(error);
        return false;
    }
    root_object = qobject_from_json(json, errp);
    root = qobject_to(QDict, root_object);
    ipc = root ? qobject_to(QDict, qdict_get(root, "ipc")) : NULL;
    dict = ipc ? qobject_to(QDict, qdict_get(ipc, "audio_endpoint")) : NULL;
    images = root ? qobject_to(QDict, qdict_get(root, "images")) : NULL;
    audio = images ? qobject_to(QDict, qdict_get(images, "audio")) : NULL;
    memory = audio ? qobject_to(QDict, qdict_get(audio, "memory")) : NULL;
    if (!dict || !audio || !memory) {
        if (!errp || !*errp) {
            error_setg(errp, "profile lacks HIFI4 endpoint or audio image metadata");
        }
        return false;
    }
    schema = qdict_get_try_str(dict, "schema");
    name = qdict_get_try_str(dict, "service_name");
    if (!schema || strcmp(schema, "bes.hifi4.endpoint.v1") ||
        !name || !*name || strlen(name) >= sizeof(c->service_name)) {
        error_setg(errp, "invalid HIFI4 endpoint schema or service name");
        return false;
    }
    g_strlcpy(c->service_name, name, sizeof(c->service_name));
    if (qdict_haskey(dict, "layout")) {
        const char *layout = qdict_get_try_str(dict, "layout");
        if (!layout || strcmp(layout, RMT_V2_LAYOUT)) {
            error_setg(errp, "unsupported HIFI4 endpoint layout");
            return false;
        }
        s->v2 = true;
        numeric_fields++;
    }
    /* 4.x message count comes from the image; two is the bound used until
     * the template is parsed. */
    s->records_size = s->v2 ? 2 * RMT_V2_MSG_SIZE : 2 * 32 * RECORD_SIZE;
#define LOAD_FIELD(field) \
    if (!uint_field(dict, #field, &c->field, errp)) { return false; } \
    numeric_fields++;
    CONFIG_NUMBERS(LOAD_FIELD)
#undef LOAD_FIELD
    if (qdict_haskey(dict, "rpmsgfs")) {
        QDict *fs = qobject_to(QDict, qdict_get(dict, "rpmsgfs"));
        const char *mode = fs ? qdict_get_try_str(fs, "mode") : NULL;
        const char *dir = fs ? qdict_get_try_str(fs, "root") : NULL;
        bool empty = mode && !strcmp(mode, "empty");
        if (!fs || !mode || (!empty && strcmp(mode, "unavailable")) ||
            qdict_size(fs) != (empty ? 3 : 2) ||
            (empty && (!dir || dir[0] != '/' || strlen(dir) >= sizeof(c->fs_root) ||
                       strspn(dir, "/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != strlen(dir) ||
                       (strlen(dir) > 1 && dir[strlen(dir) - 1] == '/') ||
                       strstr(dir, "//") || strstr(dir, "/../") ||
                       g_str_has_suffix(dir, "/..") || strstr(dir, "/./") ||
                       g_str_has_suffix(dir, "/."))) ||
            !uint_field(fs, "service_address", &c->fs_address, errp) ||
            c->fs_address < 1024 || c->fs_address >= 0xffffff00u ||
            c->fs_address == c->service_address) {
            if (!errp || !*errp) {
                error_setg(errp, "invalid RPMsgFS endpoint");
            }
            return false;
        }
        if (empty) {
            g_strlcpy(c->fs_root, dir, sizeof(c->fs_root));
        }
        numeric_fields++;
    }
    if (qdict_haskey(dict, "media_rpc")) {
        QDict *rpc = qobject_to(QDict, qdict_get(dict, "media_rpc"));
        const char *id = rpc ? qdict_get_try_str(rpc, "chardev") : NULL;
        Chardev *chr = id ? qemu_chr_find(id) : NULL;
        if (!rpc || qdict_size(rpc) != 1 || !chr) {
            error_setg(errp, "media_rpc requires an existing chardev");
            return false;
        }
        if (!qemu_chr_fe_init(&s->rpc, chr, errp)) {
            return false;
        }
        s->rpc_attached = true;
        numeric_fields++;
    }
    if (qdict_size(dict) != numeric_fields + 5 ||
        !uint_field(memory, "dtcm_base", &dtcm_base, errp) ||
        !uint_field(memory, "dtcm_size", &dtcm_size, errp) ||
        !uint_field(memory, "itcm_size", &itcm_size, errp)) {
        if (!errp || !*errp) {
            error_setg(errp, "unknown HIFI4 endpoint fields");
        }
        return false;
    }
    c->request = hex_bytes(qdict_get_try_str(dict, "request_hex"),
                            &c->request_size, errp);
    if (!c->request) {
        return false;
    }
    c->response = hex_bytes(qdict_get_try_str(dict, "response_hex"),
                             &c->response_size, errp);
    if (!c->response) {
        return false;
    }
    if (c->vring_num < 2 || c->vring_num > 256 ||
        (c->vring_num & (c->vring_num - 1)) ||
        c->buffer_size < 64 || c->buffer_size > 4096 ||
        (c->buffer_size & 3) ||
        c->resource_size != (s->v2 ? RMT_V2_RSC_SIZE : RSC_SIZE) * 2 ||
        c->timeout_ms < 100 || c->timeout_ms > 120000 ||
        !c->notify_mask || (c->notify_mask & 0xff) ||
        (c->start_token & 0xffffff00u) != c->notify_mask ||
        (c->reset_token & 0xffffff00u) != c->notify_mask ||
        (c->panic_token & 0xffffff00u) != c->notify_mask ||
        c->start_token == c->reset_token || c->start_token == c->panic_token ||
        c->reset_token == c->panic_token ||
        (c->start_token & 0xff) < 2 || (c->reset_token & 0xff) < 2 ||
        (c->panic_token & 0xff) < 2 ||
        c->service_address < 1024 || c->service_address >= 0xffffff00u ||
        !valid_capability_message(c->request, c->request_size, false) ||
        !valid_capability_message(c->response, c->response_size, true) ||
        c->request_size + RPMSG_HEADER_SIZE > c->buffer_size ||
        c->response_size + RPMSG_HEADER_SIZE > c->buffer_size ||
        (s->v2 ? c->peer_config != 0 :
         !in_range(c->peer_config, CFG_SIZE, dtcm_base, dtcm_size)) ||
        !in_range(c->peer_channels, s->v2 ? 2 * RMT_V2_STATE_SIZE :
                  CHANNEL_SIZE * 2, dtcm_base, dtcm_size) ||
        !in_range(c->peer_records, s->records_size, dtcm_base, dtcm_size) ||
        !in_range(c->resource_table, c->resource_size, dtcm_base, dtcm_size) ||
        !in_range(c->vring, QEMU_ALIGN_UP(ring_bytes(c->vring_num), 8) +
                   c->vring_num * c->buffer_size, dtcm_base, dtcm_size) ||
        !in_range(c->mailbox_ap, 4, dtcm_base, dtcm_size) ||
        !in_range(c->mailbox_dsp, 4, dtcm_base, dtcm_size) ||
        !layout_disjoint(s)) {
        error_setg(errp, "HIFI4 endpoint memory layout or protocol bounds invalid");
        return false;
    }
    if (!image || !g_file_get_contents(image, &binary, &image_size, &error)) {
        error_setg(errp, "cannot read HIFI4 audio image%s%s",
                   error ? ": " : "", error ? error->message : "");
        g_clear_error(&error);
        return false;
    }
    payload = (const uint8_t *)binary;
    if (image_size >= 8 && !memcmp(payload, "-rom1fs-", 8)) {
        if (!digest_matches(payload, image_size,
                            qdict_get_try_str(audio, "sha256")) ||
            (uint64_t)c->payload_offset + c->payload_size > image_size) {
            error_setg(errp, "HIFI4 ROMFS identity or payload bounds mismatch");
            return false;
        }
        payload += c->payload_offset;
        image_size = c->payload_size;
    }
    if (image_size != c->payload_size || image_size < 0xc8 ||
        (c->image_config_offset & 3) || (c->image_resource_offset & 3) ||
        (c->expected_reset_vector & 3) ||
        !digest_matches(payload, image_size,
                        qdict_get_try_str(dict, "payload_sha256")) ||
        (uint64_t)c->image_config_offset +
            (s->v2 ? RMT_V2_CFG_SIZE : CFG_SIZE) > image_size ||
        (uint64_t)c->image_resource_offset + c->resource_size > image_size ||
        ldl_le_p(payload + 0x10) != c->expected_reset_vector ||
        ldl_le_p(payload + 0x18) - ldl_le_p(payload + 0x14) != itcm_size ||
        ldl_le_p(payload + 0x20) - ldl_le_p(payload + 0x1c) != dtcm_size) {
        error_setg(errp, "HIFI4 payload identity, reset vector or layout mismatch");
        return false;
    }
    memcpy(s->config_template, payload + c->image_config_offset,
           s->v2 ? RMT_V2_CFG_SIZE : CFG_SIZE);
    alias_delta = (int64_t)dtcm_base - ldl_le_p(payload + 0x1c);
    if (template_is_v2(s->config_template) != s->v2) {
        error_setg(errp, "HIFI4 image IPC layout differs from the endpoint profile");
        return false;
    }
    if (s->v2) {
        if (!load_rmt_v2(s, payload, image_size, alias_delta,
                         dtcm_base, dtcm_size)) {
            error_setg(errp, "HIFI4 image IPC configuration format mismatch");
            return false;
        }
    } else if (ldl_le_p(s->config_template + 0x38) != 0x00200002 ||
        ldl_le_p(s->config_template + 4) != c->mailbox_ap ||
        ldl_le_p(s->config_template + 8) != c->mailbox_dsp ||
        (int64_t)ldl_le_p(s->config_template + 0x3c) + alias_delta != c->peer_channels ||
        (int64_t)ldl_le_p(s->config_template + 0x40) + alias_delta != c->peer_records ||
        (int64_t)ldl_le_p(s->config_template + 0x50) + alias_delta != c->resource_table ||
        (int64_t)ldl_le_p(s->config_template + 0x54) + alias_delta !=
            (int64_t)c->resource_table + c->resource_size) {
        error_setg(errp, "HIFI4 image IPC configuration format mismatch");
        return false;
    }
    s->resource_template = g_memdup2(payload + c->image_resource_offset,
                                    c->resource_size);
    for (uint32_t i = 0; i < c->resource_size;
         i += s->v2 ? RMT_V2_RSC_SIZE : RSC_SIZE) {
        uint8_t *table = s->resource_template + i;
        uint8_t zero[RMT_V2_RSC_CHANNEL - 1 - RMT_V2_RSC_VDEV] = { 0 };
        uint32_t channel;
        if (s->v2) {
            /* Version/channel words follow the vdev, vrings and buffer config;
             * the ver-1 header already lists the vdev at offset[0]. */
            channel = table[RMT_V2_RSC_CHANNEL];
            if (ldl_le_p(table + RMT_V2_RSC_VERSION) != c->version ||
                ldl_le_p(table) != 1 || !ldl_le_p(table + 4) ||
                ldl_le_p(table + 0x10) != RMT_V2_RSC_VDEV || !channel ||
                memcmp(table + RMT_V2_RSC_VDEV, zero, sizeof(zero))) {
                error_setg(errp, "audio image RPTUN template format mismatch");
                return false;
            }
        } else {
            channel = ldl_le_p(table + 0x94);
            if (ldl_le_p(table + 0x98) != c->version ||
                ldl_le_p(table) != 1 || ldl_le_p(table + 4) != 1 ||
                !channel || memcmp(table + 0x48, zero, 0x4c)) {
                error_setg(errp, "audio image RPTUN template format mismatch");
                return false;
            }
        }
        if (channel == c->channel_id) {
            if (s->rsc) {
                error_setg(errp, "audio image repeats the RPTUN channel id");
                return false;
            }
            s->rsc = c->resource_table + i;
        }
    }
    if (s->rsc) {
        return true;
    }
    error_setg(errp, "audio image lacks the configured RPTUN resource table");
    return false;
}

Best1700Hifi4Endpoint *best1700_hifi4_new(AddressSpace *as,
                                        const char *profile_path,
                                        const char *audio_image,
                                        qemu_irq rx_irq, qemu_irq done_irq,
                                        Error **errp)
{
    Best1700Hifi4Endpoint *s;
    if (!profile_path || !*profile_path) {
        return NULL;
    }
    s = g_new0(Best1700Hifi4Endpoint, 1);
    s->as = as;
    s->rx_irq = rx_irq;
    s->done_irq = done_irq;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, peer_tick, s);
    s->rpc_in = g_byte_array_new();
    s->rpc_out = g_byte_array_new();
    if (!load_profile(s, profile_path, audio_image, errp)) {
        best1700_hifi4_free(s);
        return NULL;
    }
    if (s->rpc_attached) {
        qemu_chr_fe_set_handlers(&s->rpc, rpc_can_read, rpc_read, rpc_event,
                                 NULL, s, NULL, true);
    }
    return s;
}

Best1700Hifi4Endpoint *best1502p_media_new(AddressSpace *as,
                                          const char *chardev,
                                          qemu_irq rx_irq, qemu_irq done_irq,
                                          Error **errp)
{
    Chardev *chr = qemu_chr_find(chardev);
    Best1700Hifi4Endpoint *s;

    if (!chr) {
        error_setg(errp, "P65 media requires an existing chardev");
        return NULL;
    }
    s = g_new0(Best1700Hifi4Endpoint, 1);
    s->p65 = true;
    s->as = as;
    s->rx_irq = rx_irq;
    s->done_irq = done_irq;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, peer_tick, s);
    s->rpc_in = g_byte_array_new();
    s->rpc_out = g_byte_array_new();
    s->cfg = (Hifi4Config) {
        /* MCU C1 channel configuration and RPTUN RAM from P65 3.100.043. */
        .mailbox_ap = 0x2019ffa0,
        .mailbox_dsp = 0x2019ffa4,
        .peer_config = 0x2000d4f8,
        .peer_channels = 0x2000d558,
        .peer_records = 0x2000d5b8,
        .resource_table = 0x200001c0,
        .resource_size = RSC_SIZE,
        .vring = 0x20008d40,
        .vring_num = 16,
        .buffer_size = 512,
        .features = 7,
        .notify_mask = 0xffffff00u,
        .start_token = 0xffffff11u,
        .panic_token = 0xffffff10u,
        .timeout_ms = 20000,
        .service_name = "md:audio",
    };
    s->rsc = s->cfg.resource_table;
    s->resource_template = g_malloc0(RSC_SIZE);
    stl_le_p(s->resource_template, 1);
    stl_le_p(s->resource_template + 4, 1);
    stl_le_p(s->resource_template + 0x1c, s->cfg.vring);
    stl_le_p(s->resource_template + 0x20, 0x4000);
    stl_le_p(s->resource_template + 0x98, 0x01010100);
    if (!qemu_chr_fe_init(&s->rpc, chr, errp)) {
        best1700_hifi4_free(s);
        return NULL;
    }
    s->rpc_attached = true;
    qemu_chr_fe_set_handlers(&s->rpc, rpc_can_read, rpc_read, rpc_event,
                             NULL, s, NULL, true);
    return s;
}

void best1700_hifi4_start(Best1700Hifi4Endpoint *s, uint32_t vector)
{
    if (!s || s->started) {
        return;
    }
    if (vector != s->cfg.expected_reset_vector) {
        fail(s, "guest DSP reset vector does not match the image");
        return;
    }
    if (s->error) {
        return;
    }
    s->started = true;
    s->deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)s->cfg.timeout_ms * 1000000;
    schedule(s);
}

void best1700_hifi4_reset(Best1700Hifi4Endpoint *s)
{
    if (!s) {
        return;
    }
    timer_del(s->timer);
    s->started = s->published = s->transport_ready = false;
    s->ns_sent = s->ns_bound = s->request_sent = s->service_ready = false;
    s->tx_busy = false;
    s->paused = false;
    s->error = NULL;
    s->pending = 0;
    s->token_head = s->token_count = 0;
    s->next_avail[0] = s->next_avail[1] = 0;
    s->remote_service = 0;
    memset(s->fs_clients, 0, sizeof(s->fs_clients));
    clear_replies(s);
    g_byte_array_set_size(s->rpc_in, 0);
    g_byte_array_set_size(s->rpc_out, 0);
    s->rpc_generation = (s->rpc_generation + 1) & 0xffffff;
    rpc_frame(s, 2, 0, 0, NULL, 0);
    s->resets++;
    write32(s, s->cfg.mailbox_dsp, 0);
    if (s->v2) {
        write32(s, s->cfg.peer_channels, 0); /* Ring indices restart at 0. */
    } else {
        write32(s, peer_channel(s) + 4, 0);
    }
    update_irq(s);
}

void best1700_hifi4_pause(Best1700Hifi4Endpoint *s, bool paused)
{
    int64_t now;
    if (!s || !s->started || s->paused == paused) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->paused = paused;
    if (paused) {
        s->paused_at = now;
        timer_del(s->timer);
    } else {
        s->deadline += now - s->paused_at;
        schedule(s);
    }
}

void best1700_hifi4_free(Best1700Hifi4Endpoint *s)
{
    if (!s) {
        return;
    }
    timer_free(s->timer);
    if (s->rpc_attached) {
        qemu_chr_fe_deinit(&s->rpc, false);
    }
    g_byte_array_unref(s->rpc_in);
    g_byte_array_unref(s->rpc_out);
    g_free(s->resource_template);
    g_free(s->cfg.request);
    g_free(s->cfg.response);
    clear_replies(s);
    g_free(s);
}

uint32_t best1700_hifi4_pending(const Best1700Hifi4Endpoint *s)
{
    return s ? s->pending : 0;
}

void best1700_hifi4_set(Best1700Hifi4Endpoint *s, uint32_t bits)
{
    if (s) {
        s->pending |= bits & BEST1700_HIFI4_IRQ_MASK;
        update_irq(s);
        schedule(s);
    }
}

void best1700_hifi4_clear(Best1700Hifi4Endpoint *s, uint32_t bits)
{
    if (s) {
        s->pending &= ~(bits & BEST1700_HIFI4_IRQ_MASK);
        update_irq(s);
    }
}

bool best1700_hifi4_service_ready(const Best1700Hifi4Endpoint *s)
{
    return s && s->service_ready && !s->error;
}

char *best1700_hifi4_status_json(const Best1700Hifi4Endpoint *s)
{
    const char *state;
    QDict *status = qdict_new();
    GString *json;
    if (!s) {
        qdict_put_str(status, "state", "disabled");
    } else {
        state = s->error ? "failed" : s->service_ready ? "service-ready" :
                s->ns_bound ? "service-bound" : s->transport_ready ?
                "transport-ready" : s->published ? "ipc-open" :
                s->started ? "starting" : "reset";
        qdict_put_str(status, "state", state);
        qdict_put_bool(status, "ready", best1700_hifi4_service_ready(s));
        qdict_put_bool(status, "transport_ready", s->transport_ready);
        qdict_put_bool(status, "registered", s->ns_bound);
        qdict_put_bool(status, "paused", s->paused);
        qdict_put_str(status, "service", s->cfg.service_name);
        qdict_put_int(status, "ipc_tx", s->ipc_tx);
        qdict_put_int(status, "ipc_rx", s->ipc_rx);
        qdict_put_int(status, "rpmsg_tx", s->rpmsg_tx);
        qdict_put_int(status, "rpmsg_rx", s->rpmsg_rx);
        qdict_put_int(status, "resets", s->resets);
        qdict_put_int(status, "unsupported", s->unsupported);
        qdict_put_bool(status, "media_rpc_connected", s->rpc_connected);
        qdict_put_int(status, "media_rpc_tx", s->rpc_tx);
        qdict_put_int(status, "media_rpc_rx", s->rpc_rx);
        if (s->cfg.fs_address) {
            unsigned count = 0;
            for (unsigned i = 0; i < FS_ENDPOINT_LIMIT; i++) {
                count += s->fs_clients[i] != 0;
            }
            qdict_put_str(status, "filesystem_mode", s->cfg.fs_root[0] ? "empty" : "unavailable");
            qdict_put_int(status, "filesystem_bound", count);
            qdict_put_int(status, "filesystem_rejected", s->fs_rejected);
            qdict_put_int(status, "filesystem_root_stats", s->fs_root_stats);
            qdict_put_int(status, "pending_replies", s->reply_count);
        }
        if (s->error) {
            qdict_put_str(status, "error", s->error);
        }
    }
    json = qobject_to_json(QOBJECT(status));
    qobject_unref(status);
    return g_string_free(json, false);
}
