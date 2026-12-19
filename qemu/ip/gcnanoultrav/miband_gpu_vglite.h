/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * VeriSilicon VGLite 2D vector GPU (GCNanoUltraV / GC355 family)
 *
 * Adapted from AstralSightStudios/qemu-miwear, hw/misc/vsi_vglite.c
 * and include/hw/misc/vsi_vglite.h, 492a2fb92ba83d324858a5c85f732f268d4532fb.
 * This code is licensed under the GPL version 2 or later.
 *
 * BES integration: synchronous spans, per-thread scratch, checked DMA
 * windows, per-run dirty tracking, programmable Gaussian weights and CLUT
 * compatibility. Included only by miband_gpu.c, which tries its own
 * verified paths first and calls gpu_vgl_draw() only for states those
 * paths reject. The machine still owns register access, command bounds,
 * interrupt delivery and replay fences.
 */
#ifndef MIBAND_GPU_VGLITE_H
#define MIBAND_GPU_VGLITE_H

#define VGL_TEXEL_LUTS 4

/* SKIPPED marks a state this engine does not model either. The caller
 * treats it exactly like INVALID: the draw is rejected, never dropped. */
typedef enum GpuDrawResult {
    GPU_DRAW_INVALID,
    GPU_DRAW_RENDERED,
    GPU_DRAW_SKIPPED,
} GpuDrawResult;

typedef struct VsiVgliteState {
    MiBandGpu *gpu;
    const uint32_t *state;
    bool unnormalized;
    GpuDrawResult failure;
    /* scratch kept across draw operations */
    GArray *edges;                      /* flattened path edges */
    void *scratch;                      /* rasterizer work arrays */
    size_t scratch_size;
    uint64_t *texel_lut[VGL_TEXEL_LUTS];  /* decoded 16-bit pixels */
    uint64_t texel_lut_key[VGL_TEXEL_LUTS];
    uint64_t texel_lut_op[VGL_TEXEL_LUTS];  /* last operation using it */
    uint64_t lut_op;
    unsigned texel_lut_next;
    uint64_t clut_lanes[256];           /* image CLUT, decoded */
    uint32_t clut_lanes_src[256];       /* ... from these entries */
    bool clut_lanes_premul;
    bool clut_lanes_valid;
    void *band_scratch;                 /* the vCPU thread's band scratch */
    size_t band_scratch_size;
} VsiVgliteState;

static void vgl_scratch_free(gpointer opaque)
{
    VsiVgliteState *s = opaque;

    for (unsigned i = 0; i < VGL_TEXEL_LUTS; i++) {
        g_free(s->texel_lut[i]);
    }
    g_array_free(s->edges, true);
    g_free(s->scratch);
    g_free(s->band_scratch);
    g_free(s);
}

/* state registers (offset from 0x0A00) */
#define ST_CONTROL          0x00
#define ST_COLOR            0x02
#define ST_GRAD_RXX         0x03
#define ST_PAINT_C0         0x04    /* .. 0x09: c0 c1 x0 x1 y0 y1 */
#define ST_GRAD_RYY         0x0A
#define ST_GRAD_RXY         0x0B
#define ST_TARGET_CONFIG    0x10
#define ST_TARGET_ADDR      0x11
#define ST_TARGET_STRIDE    0x12
#define ST_TARGET_SIZE      0x13
#define ST_IMAGE_C0         0x18    /* c0 c1 c2 */
#define ST_IMAGE_X0         0x1C    /* x0 x1 x2 */
#define ST_IMAGE_Y0         0x20    /* y0 y1 y2 */
#define ST_PAINT_CONFIG     0x24
#define ST_IMAGE_CONFIG     0x25
#define ST_PAINT_BORDER     0x26
#define ST_IMAGE_BORDER     0x27
#define ST_PAINT_ADDR       0x28
#define ST_IMAGE_ADDR       0x29
#define ST_PAINT_STRIDE     0x2A
#define ST_IMAGE_STRIDE     0x2B
#define ST_IMAGE_ORIGIN     0x2D    /* x | y << 16 */
#define ST_PAINT_SIZE       0x2E
#define ST_IMAGE_SIZE       0x2F
#define ST_PATH_CONTROL     0x34
#define ST_TESS_ORIGIN      0x39
#define ST_TESS_SIZE        0x3A
#define ST_PATH_SCALE       0x3B
#define ST_PATH_BIAS        0x3C
#define ST_PATH_MATRIX      0x40    /* .. 0x45 */
#define ST_CLUT2            0x98
#define ST_CLUT4            0x9C
#define ST_CLUT16           0xA0
#define ST_CLUT256          0x100

#define CTRL_OP(c)          ((c) & 7)
#define CTRL_IMAGE_MODE(c)  (((c) >> 12) & 7)
#define CTRL_BLEND(c)       (((c) >> 8) & 0xF)
#define CTRL_PAINT(c)       (((c) >> 24) & 3)
#define CTRL_IN_PREMULT     (1u << 28)
#define CTRL_UNMODELLED     ((1u << 16) | (7u << 17) | (1u << 20))

#define PATH_TESS_ENABLE    (1u << 24)
#define PATH_EVEN_ODD       (1u << 4)

enum { OP_RECT = 1, OP_CLEAR = 4 };
enum { PAINT_COLOR, PAINT_LINEAR, PAINT_RADIAL, PAINT_PATTERN };
enum { IM_NONE = 0, IM_NORMAL = 1, IM_MULTIPLY = 2, IM_STENCIL = 3,
       IM_RECOLOR = 6 };
enum { TILE_COLOR, TILE_PAD, TILE_REPEAT, TILE_REFLECT };
enum { CH_R, CH_G, CH_B, CH_A };

static uint32_t vgl_st(VsiVgliteState *s, unsigned reg)
{
    return s->state[reg];
}

static float vgl_stf(VsiVgliteState *s, unsigned reg)
{
    return gpu_float(s->state[reg]);
}

/* ---- pixel formats ---- */

typedef struct {
    bool valid;
    uint8_t bytes;          /* bytes per pixel; 0 = sub-byte */
    uint8_t bits;           /* bits per pixel for sub-byte formats */
    uint8_t width[4];       /* bits per channel, R G B A */
    uint8_t order[4];       /* channel in each slot, from the LSB */
    bool alpha;             /* the A slot is alpha (else padding) */
    bool lum;               /* L8 */
    bool alpha_only;        /* A8 / A4 */
    bool index;             /* CLUT index */
    bool wide_stride;       /* 24-bit: stride programmed as stride / 3 * 4 */
} VglFormat;

/* component order from the LSB, selected by format bits [5:4] */
static const uint8_t vgl_swizzle[4][4] = {
    { CH_B, CH_G, CH_R, CH_A },
    { CH_A, CH_B, CH_G, CH_R },
    { CH_R, CH_G, CH_B, CH_A },
    { CH_A, CH_R, CH_G, CH_B },
};

static void vgl_fmt_rgba(VglFormat *f, unsigned bytes, unsigned swz,
                         unsigned r, unsigned g, unsigned b, unsigned a,
                         bool alpha)
{
    f->valid = true;
    f->bytes = bytes;
    f->width[CH_R] = r;
    f->width[CH_G] = g;
    f->width[CH_B] = b;
    f->width[CH_A] = a;
    memcpy(f->order, vgl_swizzle[swz & 3], 4);
    f->alpha = alpha;
}

/* render target formats (convert_target_format) */
static VglFormat vgl_target_format(uint32_t cfg)
{
    VglFormat f = { 0 };
    unsigned swz = (cfg >> 4) & 3;

    switch (cfg & 0xF) {
    case 0x0:
        f.valid = f.alpha_only = true;
        f.bytes = 1;
        break;
    case 0x1:
        vgl_fmt_rgba(&f, 2, swz, 5, 6, 5, 0, false);
        break;
    case 0x2:
        vgl_fmt_rgba(&f, 4, swz, 8, 8, 8, 8, false);
        break;
    case 0x3:
        vgl_fmt_rgba(&f, 4, swz, 8, 8, 8, 8, true);
        break;
    case 0x4:
        vgl_fmt_rgba(&f, 2, swz, 4, 4, 4, 4, true);
        break;
    case 0x5:
        vgl_fmt_rgba(&f, 2, swz, 5, 5, 5, 1, true);
        break;
    case 0x6:
        f.valid = f.lum = true;
        f.bytes = 1;
        break;
    case 0x7:
        vgl_fmt_rgba(&f, 1, swz, 2, 2, 2, 2, true);
        break;
    case 0x9:
        vgl_fmt_rgba(&f, 3, swz, 8, 8, 8, 0, false);
        f.wide_stride = true;
        break;
    case 0xA:
        vgl_fmt_rgba(&f, 3, swz, 5, 6, 5, 8, true);
        f.wide_stride = true;
        break;
    }
    return f;
}

/* image formats (convert_source_format) */
static VglFormat vgl_source_format(uint32_t cfg)
{
    VglFormat f = { 0 };
    unsigned swz = (cfg >> 4) & 3;

    switch ((cfg >> 29) & 3) {
    case 1:
        vgl_fmt_rgba(&f, 3, swz, 8, 8, 8, 0, false);
        f.wide_stride = true;
        return f;
    case 2:
        vgl_fmt_rgba(&f, 3, swz, 5, 6, 5, 8, true);
        f.wide_stride = true;
        return f;
    case 3:
        return f;                       /* planar 8565: not modelled */
    }
    switch ((cfg >> 9) & 7) {
    case 1: case 2: case 3: case 4:     /* index 1 / 2 / 4 / 8 */
        f.valid = f.index = true;
        f.bits = 1 << (((cfg >> 9) & 7) - 1);
        return f;
    case 5:
        vgl_fmt_rgba(&f, 1, swz, 2, 2, 2, 2, true);
        return f;
    case 0:
        break;
    default:
        return f;                       /* ETC2 and others: not modelled */
    }
    switch (cfg & 0xF) {
    case 0x0:
        f.valid = f.lum = true;
        f.bytes = 1;
        break;
    case 0x1:
        f.valid = f.alpha_only = true;
        f.bits = 4;
        break;
    case 0x2:
        f.valid = f.alpha_only = true;
        f.bytes = 1;
        break;
    case 0x3:
        vgl_fmt_rgba(&f, 2, swz, 4, 4, 4, 4, true);
        break;
    case 0x4:
        vgl_fmt_rgba(&f, 2, swz, 5, 5, 5, 1, true);
        break;
    case 0x5:
        vgl_fmt_rgba(&f, 2, swz, 5, 6, 5, 0, false);
        break;
    case 0x6:
        vgl_fmt_rgba(&f, 4, swz, 8, 8, 8, 8, false);
        break;
    case 0x7:
        vgl_fmt_rgba(&f, 4, swz, 8, 8, 8, 8, true);
        break;
    }
    return f;
}

static int vgl_expand(uint32_t v, unsigned bits)
{
    uint32_t max = (1u << bits) - 1;

    v &= max;
    return bits >= 8 ? (int)v : (int)((v * 255 + max / 2) / max);
}

/* raw packed pixel -> RGBA 0..255 as stored */
static void vgl_unpack(const VglFormat *f, uint32_t raw, int c[4])
{
    unsigned i, shift = 0;

    if (f->alpha_only) {
        int a = f->bits == 4 ? vgl_expand(raw, 4) : (int)(raw & 0xFF);

        c[CH_R] = c[CH_G] = c[CH_B] = 255;
        c[CH_A] = a;
        return;
    }
    if (f->lum) {
        c[CH_R] = c[CH_G] = c[CH_B] = raw & 0xFF;
        c[CH_A] = 255;
        return;
    }
    c[CH_A] = 255;
    for (i = 0; i < 4; i++) {
        unsigned ch = f->order[i], w = f->width[ch];

        if (!w) {
            continue;
        }
        if (ch != CH_A || f->alpha) {
            c[ch] = vgl_expand(raw >> shift, w);
        }
        shift += w;
    }
}

static uint32_t vgl_pack(const VglFormat *f, const int c[4])
{
    uint32_t raw = 0;
    unsigned i, shift = 0;

    if (f->alpha_only) {
        return c[CH_A];
    }
    if (f->lum) {
        return (c[CH_R] * 54 + c[CH_G] * 183 + c[CH_B] * 19 + 128) >> 8;
    }
    for (i = 0; i < 4; i++) {
        unsigned ch = f->order[i], w = f->width[ch];
        uint32_t v;

        if (!w) {
            continue;
        }
        v = (ch == CH_A && !f->alpha) ? 255 : (uint32_t)c[ch];
        raw |= ((v * ((1u << w) - 1) + 127) / 255) << shift;
        shift += w;
    }
    return raw;
}

static inline QEMU_ALWAYS_INLINE void vgl_premultiply(int c[4])
{
    c[CH_R] = (c[CH_R] * c[CH_A] + 127) / 255;
    c[CH_G] = (c[CH_G] * c[CH_A] + 127) / 255;
    c[CH_B] = (c[CH_B] * c[CH_A] + 127) / 255;
}

static void vgl_abgr(uint32_t v, int c[4])
{
    c[CH_R] = v & 0xFF;
    c[CH_G] = (v >> 8) & 0xFF;
    c[CH_B] = (v >> 16) & 0xFF;
    c[CH_A] = v >> 24;
}

/*
 * Fast pixel access for the formats made of channels of at most 8 bits
 * (everything but A4 / A8 / L8 and CLUT indices): the position and width
 * of each channel, and tables holding exactly what vgl_expand() and the
 * rounding in vgl_pack() compute, so both paths produce the same values.
 */
typedef struct {
    uint8_t shift[4];           /* R G B A */
    uint8_t bits[4];            /* 0: not stored, reads as 255 (alpha) */
    uint32_t fixed;             /* padding alpha bits, stored as ones */
} VglLayout;

static uint8_t vgl_expand_lut[9][256];  /* [bits][v] = vgl_expand(v, bits) */
static uint8_t vgl_reduce_lut[9][256];  /* [bits][c]: c * max / 255, rounded */

static void vgl_init_luts(void)
{
    unsigned bits, v;

    for (bits = 1; bits <= 8; bits++) {
        for (v = 0; v < 256; v++) {
            vgl_expand_lut[bits][v] = vgl_expand(v, bits);
            vgl_reduce_lut[bits][v] = (v * ((1u << bits) - 1) + 127) / 255;
        }
    }
}

static bool vgl_layout(const VglFormat *f, VglLayout *l)
{
    unsigned i, shift = 0;

    memset(l, 0, sizeof(*l));
    if (!f->valid || !f->bytes || f->alpha_only || f->lum || f->index) {
        return false;
    }
    for (i = 0; i < 4; i++) {
        unsigned ch = f->order[i], w = f->width[ch];

        if (!w) {
            continue;
        }
        if (ch != CH_A || f->alpha) {
            l->shift[ch] = shift;
            l->bits[ch] = w;
        } else {
            l->fixed |= ((1u << w) - 1) << shift;
        }
        shift += w;
    }
    return true;
}

/* vgl_unpack() for a format with a layout */
static inline QEMU_ALWAYS_INLINE void vgl_unpack_fast(const VglLayout *l,
                                                   uint32_t raw, int c[4])
{
    int k;

    for (k = 0; k < 4; k++) {
        unsigned b = l->bits[k];

        c[k] = b ? vgl_expand_lut[b][(raw >> l->shift[k]) & ((1u << b) - 1)]
                 : 255;
    }
}

/* vgl_pack() for a format with a layout; c[] must be 0..255 */
static inline QEMU_ALWAYS_INLINE uint32_t vgl_pack_fast(const VglLayout *l,
                                                     const int c[4])
{
    uint32_t raw = l->fixed;
    int k;

    for (k = 0; k < 4; k++) {
        if (l->bits[k]) {
            raw |= (uint32_t)vgl_reduce_lut[l->bits[k]][c[k]] << l->shift[k];
        }
    }
    return raw;
}

static inline QEMU_ALWAYS_INLINE uint32_t vgl_ld_px(const uint8_t *p,
                                                 unsigned bytes)
{
    switch (bytes) {
    case 1:
        return p[0];
    case 2:
        return lduw_le_p(p);
    case 3:
        return p[0] | p[1] << 8 | p[2] << 16;
    default:
        return ldl_le_p(p);
    }
}

static inline QEMU_ALWAYS_INLINE void vgl_st_px(uint8_t *p, unsigned bytes,
                                             uint32_t v)
{
    switch (bytes) {
    case 1:
        p[0] = v;
        break;
    case 2:
        stw_le_p(p, v);
        break;
    case 3:
        p[0] = v;
        p[1] = v >> 8;
        p[2] = v >> 16;
        break;
    default:
        stl_le_p(p, v);
        break;
    }
}

/*
 * A pixel as four 16-bit lanes, R | G << 16 | B << 32 | A << 48: the hot
 * paths work on all four channels at once where no lane can overflow.
 */
#define LANES_1     0x0001000100010001ull
#define LANES_FF    0x00FF00FF00FF00FFull

static inline QEMU_ALWAYS_INLINE uint64_t vgl_lanes(const int c[4])
{
    return (uint64_t)c[CH_R] | (uint64_t)c[CH_G] << 16 |
           (uint64_t)c[CH_B] << 32 | (uint64_t)c[CH_A] << 48;
}

static inline QEMU_ALWAYS_INLINE void vgl_unlanes(uint64_t v, int c[4])
{
    c[CH_R] = v & 0xFFFF;
    c[CH_G] = (v >> 16) & 0xFFFF;
    c[CH_B] = (v >> 32) & 0xFFFF;
    c[CH_A] = v >> 48;
}

/*
 * x / 255 in every lane, for lanes up to 65534 (checked for each value:
 * (x + 1 + (x >> 8)) >> 8 == x / 255 for 0 <= x <= 65534); intermediate
 * lanes stay below 65536. vgl_mul() of 0..255 values is
 * vgl_lanes_div255(a * b + 127), at most 65152.
 */
static inline QEMU_ALWAYS_INLINE uint64_t vgl_lanes_div255(uint64_t x)
{
    return ((x + LANES_1 + ((x >> 8) & LANES_FF)) >> 8) & LANES_FF;
}

/* MIN(v, 255) in every lane, for lanes up to 1023 */
static inline QEMU_ALWAYS_INLINE uint64_t vgl_lanes_sat(uint64_t v)
{
    uint64_t over = (v >> 8) & (3 * LANES_1);

    return (v | ((over | over >> 1) & LANES_1) * 0xFF) & LANES_FF;
}

/* a * b in every lane, for lanes up to 255 */
static inline QEMU_ALWAYS_INLINE uint64_t vgl_lanes_mul(uint64_t a, uint64_t b)
{
    return (a & 0xFFFF) * (b & 0xFFFF) |
           ((a >> 16) & 0xFFFF) * ((b >> 16) & 0xFFFF) << 16 |
           ((a >> 32) & 0xFFFF) * ((b >> 32) & 0xFFFF) << 32 |
           (a >> 48) * (b >> 48) << 48;
}

static inline QEMU_ALWAYS_INLINE uint32_t vgl_pack_lanes(const VglLayout *l,
                                                      uint64_t v)
{
    uint32_t raw = l->fixed;
    int k;

    for (k = 0; k < 4; k++) {
        if (l->bits[k]) {
            raw |= (uint32_t)vgl_reduce_lut[l->bits[k]][(v >> 16 * k) & 0xFF]
                   << l->shift[k];
        }
    }
    return raw;
}

/*
 * Every 16-bit pixel of a layout decoded to lanes (and premultiplied, for
 * images the sampler premultiplies), kept for the last few layouts: a
 * 16-bit texel or render target pixel read is then one table lookup.
 * Building a table costs about as much as decoding a few ten thousand
 * pixels: for a smaller operation (area pixels) only a kept table is
 * used, else NULL. An operation uses up to three tables (pattern, image,
 * target), all valid until its end: a table it got is never replaced
 * (s->lut_op counts operations, see vgl_pe_open()).
 */
#define VGL_LUT16_AREA      16384

static const uint64_t *vgl_lut16(VsiVgliteState *s, const VglLayout *l,
                                 bool premul, uint64_t area)
{
    uint64_t key = premul;
    uint64_t *lut;
    uint32_t raw;
    unsigned i;

    for (i = 0; i < 4; i++) {
        key = key << 9 | l->shift[i] << 4 | l->bits[i];
    }
    for (i = 0; i < VGL_TEXEL_LUTS; i++) {
        if (s->texel_lut[i] && s->texel_lut_key[i] == key) {
            s->texel_lut_op[i] = s->lut_op;
            return s->texel_lut[i];
        }
    }
    if (area < VGL_LUT16_AREA) {
        return NULL;
    }
    do {
        i = s->texel_lut_next++ % VGL_TEXEL_LUTS;
    } while (s->texel_lut[i] && s->texel_lut_op[i] == s->lut_op);
    s->texel_lut_op[i] = s->lut_op;
    if (!s->texel_lut[i]) {
        s->texel_lut[i] = g_new(uint64_t, 0x10000);
    }
    lut = s->texel_lut[i];
    s->texel_lut_key[i] = key;
    for (raw = 0; raw < 0x10000; raw++) {
        int c[4];

        vgl_unpack_fast(l, raw, c);
        if (premul) {
            vgl_premultiply(c);
        }
        lut[raw] = vgl_lanes(c);
    }
    return lut;
}

/* ---- guest memory windows ---- */

typedef struct {
    uint64_t len;
    uint8_t *host;
} VglMem;

/* Never fall back to address_space_read/write: the SoC bus resolver must
 * authorize the entire window, including alias and security checks. */
static bool vgl_mem_open(VsiVgliteState *s, VglMem *m, uint64_t addr,
                         uint64_t len, bool write)
{
    if (!len || len > 16u * 1024u * 1024u || addr > UINT32_MAX ||
        len - 1 > UINT32_MAX - addr) {
        return false;
    }
    m->len = len;
    m->host = write ? gpu_target_ptr(s->gpu, addr, len) :
                      gpu_psram_ptr(s->gpu, addr, len);
    return m->host != NULL;
}

static void vgl_mem_read(VglMem *m, uint64_t off, void *buf, unsigned n)
{
    memcpy(buf, m->host + off, n);
}

static void vgl_mem_write(VglMem *m, uint64_t off, const void *buf, unsigned n)
{
    memcpy(m->host + off, buf, n);
}

static uint32_t vgl_mem_pixel(VglMem *m, uint64_t off, unsigned bytes)
{
    uint8_t b[4] = { 0 };

    vgl_mem_read(m, off, b, bytes);
    return ldl_le_p(b);
}

/* ---- image sampler ---- */

/* how vgl_texel() reads texels inside a host-mapped image */
enum {
    TEX_SLOW,                   /* vgl_mem_read() and vgl_unpack() */
    TEX_RGBA,                   /* VglLayout */
    TEX_LUT16,                  /* 16-bit texel -> decoded texel table */
    TEX_INDEX8,
    TEX_A8,
    TEX_L8,
};

typedef struct {
    VglFormat fmt;
    VglMem mem;
    uint32_t stride, w, h;
    unsigned tile, filter, bit_offset;
    unsigned weights[3];        /* centre, axial, corner, units of 1/256 */
    bool low_first;
    bool premul;
    bool perspective;
    bool unnormalized;          /* u, v already in texels */
    int border[4];
    float c[3], dx[3], dy[3];
    const uint32_t *clut;
    unsigned kind;              /* TEX_* */
    unsigned tbytes;            /* bytes per texel of the fast kinds */
    VglLayout layout;
    const uint64_t *lut;        /* TEX_LUT16: texel -> lanes */
    const uint64_t *clut_lanes; /* TEX_INDEX8 image: index -> lanes */
} VglSampler;

/* pick the fast texel reader for a host-mapped image (area: of the op) */
static void vgl_sampler_fast(VsiVgliteState *s, VglSampler *sm, uint64_t area)
{
    const VglFormat *f = &sm->fmt;

    if (vgl_layout(f, &sm->layout)) {
        sm->tbytes = f->bytes;
        if (f->bytes == 2) {
            sm->lut = vgl_lut16(s, &sm->layout, sm->premul, area);
        }
        sm->kind = sm->lut ? TEX_LUT16 : TEX_RGBA;
    } else if (f->index && f->bits == 8) {
        sm->tbytes = 1;
        sm->kind = TEX_INDEX8;
    } else if (f->alpha_only && f->bytes == 1) {
        sm->tbytes = 1;
        sm->kind = TEX_A8;
    } else if (f->lum) {
        sm->tbytes = 1;
        sm->kind = TEX_L8;
    }
}

static bool vgl_sampler_open(VsiVgliteState *s, VglSampler *sm, bool paint,
                             uint64_t area)
{
    uint32_t cfg = vgl_st(s, paint ? ST_PAINT_CONFIG : ST_IMAGE_CONFIG);
    uint32_t size = vgl_st(s, paint ? ST_PAINT_SIZE : ST_IMAGE_SIZE);
    uint32_t stride = vgl_st(s, paint ? ST_PAINT_STRIDE : ST_IMAGE_STRIDE);
    uint64_t addr = vgl_st(s, paint ? ST_PAINT_ADDR : ST_IMAGE_ADDR);
    uint64_t row_bytes;
    int i;

    memset(sm, 0, sizeof(*sm));
    sm->fmt = vgl_source_format(cfg);
    if (!sm->fmt.valid || (stride & 0xf0000000)) {
        s->failure = GPU_DRAW_SKIPPED;
        return false;
    }
    if (sm->fmt.wide_stride && stride % 4) {
        return false;
    }
    sm->stride = stride & 0x0FFFFFFF;
    if (sm->fmt.wide_stride) {
        sm->stride = sm->stride / 4 * 3;
    }
    sm->w = size & 0xFFFF;
    sm->h = size >> 16;
    sm->tile = (cfg >> 12) & 3;
    sm->filter = (cfg >> 16) & 3;
    sm->premul = !paint && !(cfg & (1u << 24));
    vgl_abgr(vgl_st(s, paint ? ST_PAINT_BORDER : ST_IMAGE_BORDER),
             sm->border);
    vgl_premultiply(sm->border);
    if (paint) {
        sm->c[0] = vgl_stf(s, ST_PAINT_C0);
        sm->c[1] = vgl_stf(s, ST_PAINT_C0 + 1);
        sm->dx[0] = vgl_stf(s, ST_PAINT_C0 + 2);
        sm->dx[1] = vgl_stf(s, ST_PAINT_C0 + 3);
        sm->dy[0] = vgl_stf(s, ST_PAINT_C0 + 4);
        sm->dy[1] = vgl_stf(s, ST_PAINT_C0 + 5);
        sm->c[2] = 1.0f;
    } else {
        for (i = 0; i < 3; i++) {
            sm->c[i] = vgl_stf(s, ST_IMAGE_C0 + i);
            sm->dx[i] = vgl_stf(s, ST_IMAGE_X0 + i);
            sm->dy[i] = vgl_stf(s, ST_IMAGE_Y0 + i);
        }
        sm->perspective = sm->dx[2] != 0.0f || sm->dy[2] != 0.0f ||
                          sm->c[2] != 1.0f;
        sm->unnormalized = s->unnormalized;
    }
    if (sm->fmt.index) {
        unsigned base = sm->fmt.bits == 8 ? ST_CLUT256 :
                        sm->fmt.bits == 4 ? ST_CLUT16 :
                        sm->fmt.bits == 2 ? ST_CLUT4 : ST_CLUT2;

        /* Older BES drivers program even INDEX1/4 at B00, LSB first.
         * The native small palette banks use MSB-first ordering. */
        sm->low_first = sm->fmt.bits < 8 &&
                        s->gpu->clut_base != 0xa00 + base;
        sm->clut = &s->state[sm->low_first ? ST_CLUT256 : base];
    }
    if (!sm->w || !sm->h || sm->w > 4096 || sm->h > 4096) {
        return false;
    }
    if (!paint) {
        uint32_t origin = vgl_st(s, ST_IMAGE_ORIGIN);
        uint32_t ox = origin & 0xFFFF, oy = origin >> 16;

        if (sm->fmt.bytes) {
            addr += (uint64_t)oy * sm->stride + (uint64_t)ox * sm->fmt.bytes;
        } else if (origin) {
            addr += (uint64_t)oy * sm->stride + (uint64_t)ox * sm->fmt.bits / 8;
            sm->bit_offset = (ox * sm->fmt.bits) % 8;
        }
    }
    row_bytes = sm->fmt.bytes ? (uint64_t)sm->w * sm->fmt.bytes :
                ((uint64_t)sm->w * sm->fmt.bits + sm->bit_offset + 7) / 8;
    if ((sm->stride < row_bytes && (sm->h != 1 || sm->stride)) ||
        !vgl_mem_open(s, &sm->mem, addr,
                      (uint64_t)sm->stride * (sm->h - 1) + row_bytes, false)) {
        return false;
    }
    if (!paint || CTRL_PAINT(vgl_st(s, ST_CONTROL)) == PAINT_PATTERN) {
        for (i = 0; i < 3; i++) {
            if (!isfinite(sm->c[i]) || !isfinite(sm->dx[i]) ||
                !isfinite(sm->dy[i])) {
                return false;
            }
        }
    }
    if (sm->filter == 3) {
        uint64_t centre = s->state[0xd3], axial = s->state[0xd5];
        uint64_t corner = s->state[0xd7], sum = centre + 4 * (axial + corner);

        if (!sum && !s->gpu->kernel_written && cfg != 0x21030100) {
            centre = 64;
            axial = 32;
            corner = 16;
        } else if (!sum || sum > 256) {
            return false;
        }
        sm->weights[0] = centre;
        sm->weights[1] = axial;
        sm->weights[2] = corner;
    }
    if (!s->gpu->paint_reference) {
        vgl_sampler_fast(s, sm, area);
    }
    if (sm->kind == TEX_INDEX8 && !paint &&
        (!s->clut_lanes_valid || s->clut_lanes_premul != sm->premul ||
         memcmp(s->clut_lanes_src, sm->clut, sizeof(s->clut_lanes_src)))) {
        /* the CLUT entries as vgl_texel_kind() reads them, for the lanes */
        memcpy(s->clut_lanes_src, sm->clut, sizeof(s->clut_lanes_src));
        s->clut_lanes_premul = sm->premul;
        s->clut_lanes_valid = true;
        for (i = 0; i < 256; i++) {
            uint32_t e = sm->clut[i];   /* ARGB8888 */
            int c[4];

            c[CH_B] = e & 0xFF;
            c[CH_G] = (e >> 8) & 0xFF;
            c[CH_R] = (e >> 16) & 0xFF;
            c[CH_A] = e >> 24;
            if (sm->premul) {
                vgl_premultiply(c);
            }
            s->clut_lanes[i] = vgl_lanes(c);
        }
    }
    if (sm->kind == TEX_INDEX8 && !paint) {
        sm->clut_lanes = s->clut_lanes;
    }
    return true;
}

static int vgl_wrap(int i, int n, unsigned tile)
{
    switch (tile) {
    case TILE_PAD:
        return i < 0 ? 0 : i >= n ? n - 1 : i;
    case TILE_REPEAT:
        i %= n;
        return i < 0 ? i + n : i;
    case TILE_REFLECT: {
        int p = i % (2 * n);

        p = p < 0 ? p + 2 * n : p;
        return p < n ? p : 2 * n - 1 - p;
    }
    default:
        return (i < 0 || i >= n) ? -1 : i;
    }
}

/*
 * vgl_texel() for a texel at p inside a host-mapped image of the given
 * kind (sm->kind, or that value as a constant for the compiler to fold):
 * the window covers every texel of the image, see vgl_sampler_open().
 */
static inline QEMU_ALWAYS_INLINE void vgl_texel_kind(const VglSampler *sm,
                                                  unsigned kind,
                                                  const uint8_t *p, int c[4])
{
    uint32_t e;

    switch (kind) {
    case TEX_LUT16:
        vgl_unlanes(sm->lut[lduw_le_p(p)], c);
        return;
    case TEX_RGBA:
        vgl_unpack_fast(&sm->layout, vgl_ld_px(p, sm->tbytes), c);
        break;
    case TEX_INDEX8:
        e = sm->clut[p[0]];             /* ARGB8888 */
        c[CH_B] = e & 0xFF;
        c[CH_G] = (e >> 8) & 0xFF;
        c[CH_R] = (e >> 16) & 0xFF;
        c[CH_A] = e >> 24;
        break;
    case TEX_A8:
        c[CH_R] = c[CH_G] = c[CH_B] = c[CH_A] = p[0];
        return;
    default:                            /* TEX_L8 */
        c[CH_R] = c[CH_G] = c[CH_B] = p[0];
        c[CH_A] = 255;
        break;
    }
    if (sm->premul) {
        vgl_premultiply(c);
    }
}

static inline QEMU_ALWAYS_INLINE void vgl_texel_fast(const VglSampler *sm,
                                                  const uint8_t *p, int c[4])
{
    vgl_texel_kind(sm, sm->kind, p, c);
}

/* premultiplied texel at integer coordinates */
static void vgl_texel(VglSampler *sm, int i, int j, int c[4])
{
    const VglFormat *f = &sm->fmt;
    uint32_t raw;

    if (sm->kind != TEX_SLOW && (unsigned)i < sm->w && (unsigned)j < sm->h) {
        /* inside the image: no tiling mode moves the texel */
        vgl_texel_fast(sm, sm->mem.host + (uint64_t)j * sm->stride +
                           (uint64_t)i * sm->tbytes, c);
        return;
    }
    i = vgl_wrap(i, sm->w, sm->tile);
    j = vgl_wrap(j, sm->h, sm->tile);
    if (i < 0 || j < 0) {
        memcpy(c, sm->border, sizeof(sm->border));
        return;
    }
    if (sm->kind != TEX_SLOW) {
        /* tiling leaves i, j inside the image */
        vgl_texel_fast(sm, sm->mem.host + (uint64_t)j * sm->stride +
                           (uint64_t)i * sm->tbytes, c);
        return;
    }
    if (f->bits) {
        uint64_t bit = (uint64_t)i * f->bits + sm->bit_offset;
        uint8_t byte = 0;

        vgl_mem_read(&sm->mem, (uint64_t)j * sm->stride + bit / 8, &byte, 1);
        raw = (byte >> (sm->low_first ? bit % 8 : 8 - f->bits - bit % 8)) &
              ((1u << f->bits) - 1);
    } else {
        raw = vgl_mem_pixel(&sm->mem,
                            (uint64_t)j * sm->stride + (uint64_t)i * f->bytes,
                            f->bytes);
    }
    if (f->index) {
        uint32_t e = sm->clut[raw];     /* ARGB8888 */

        c[CH_B] = e & 0xFF;
        c[CH_G] = (e >> 8) & 0xFF;
        c[CH_R] = (e >> 16) & 0xFF;
        c[CH_A] = e >> 24;
    } else {
        vgl_unpack(f, raw, c);
    }
    if (f->alpha_only) {
        c[CH_R] = c[CH_G] = c[CH_B] = c[CH_A];
    } else if (sm->premul) {
        vgl_premultiply(c);
    }
}

/*
 * Image sample at pixel (x, y). sm may be a copy of the sampler that the
 * caller keeps in registers, kind is sm->kind (possibly as a constant);
 * texels vgl_texel() has to fetch (outside the image, or not host-mapped)
 * are read through orig, the sampler itself.
 */
static inline QEMU_ALWAYS_INLINE void vgl_sample_in(const VglSampler *sm,
                                                   unsigned kind,
                                                   VglSampler *orig,
                                                   int x, int y, int c[4])
{
    float u = sm->c[0] + sm->dx[0] * x + sm->dy[0] * y;
    float v = sm->c[1] + sm->dx[1] * x + sm->dy[1] * y;
    float s, t;
    int k;

    if (sm->perspective) {
        float w = sm->c[2] + sm->dx[2] * x + sm->dy[2] * y;

        if (w == 0.0f) {
            memcpy(c, sm->border, sizeof(sm->border));
            return;
        }
        u /= w;
        v /= w;
    }
    s = sm->unnormalized ? u : u * sm->w;
    t = sm->unnormalized ? v : v * sm->h;
    if (!(fabsf(s) < 0x1p30f && fabsf(t) < 0x1p30f)) {
        memcpy(c, sm->border, sizeof(sm->border));
        return;
    }
    /* BES glyph LINEAR interpolates horizontally, not across rows. */
    if (sm->fmt.alpha_only && sm->filter == 1) {
        t = floorf(t);
    }
    if (sm->filter == 0) {
        int i = (int)floorf(s), j = (int)floorf(t);

        if (kind != TEX_SLOW && (unsigned)i < sm->w && (unsigned)j < sm->h) {
            vgl_texel_kind(sm, kind, sm->mem.host + (uint64_t)j * sm->stride +
                                     (uint64_t)i * sm->tbytes, c);
            return;
        }
        vgl_texel(orig, i, j, c);
        return;
    }
    if (sm->filter == 3) {
        int i0 = (int)floorf(s), j0 = (int)floorf(t), acc[4] = { 0 };
        int tx[4], i, j;

        for (j = -1; j <= 1; j++) {
            for (i = -1; i <= 1; i++) {
                vgl_texel(orig, i0 + i, j0 + j, tx);
                for (k = 0; k < 4; k++) {
                    acc[k] += tx[k] * sm->weights[abs(i) + abs(j)];
                }
            }
        }
        for (k = 0; k < 4; k++) {
            c[k] = (acc[k] + 128) >> 8;
        }
        return;
    }
    {
        int i0 = (int)floorf(s), j0 = (int)floorf(t);
        int wx = (int)((s - i0) * 256.0f), wy = (int)((t - j0) * 256.0f);
        int t00[4], t10[4], t01[4], t11[4];

        if (kind != TEX_SLOW && (unsigned)i0 < sm->w - 1 &&
            (unsigned)j0 < sm->h - 1) {
            const uint8_t *p = sm->mem.host + (uint64_t)j0 * sm->stride +
                               (uint64_t)i0 * sm->tbytes;

            vgl_texel_kind(sm, kind, p, t00);
            vgl_texel_kind(sm, kind, p + sm->tbytes, t10);
            vgl_texel_kind(sm, kind, p + sm->stride, t01);
            vgl_texel_kind(sm, kind, p + sm->stride + sm->tbytes, t11);
        } else {
            vgl_texel(orig, i0, j0, t00);
            vgl_texel(orig, i0 + 1, j0, t10);
            vgl_texel(orig, i0, j0 + 1, t01);
            vgl_texel(orig, i0 + 1, j0 + 1, t11);
        }
        for (k = 0; k < 4; k++) {
            int top = t00[k] * (256 - wx) + t10[k] * wx;
            int bot = t01[k] * (256 - wx) + t11[k] * wx;

            c[k] = (top * (256 - wy) + bot * wy + 32768) >> 16;
        }
    }
}

static void vgl_sample(VglSampler *sm, int x, int y, int c[4])
{
    vgl_sample_in(sm, sm->kind, sm, x, y, c);
}

/*
 * The bilinear footprint (i0, j0) and weights (wx, wy) vgl_sample_in()
 * computes for pixels x..x+n-1 of row y of an affine sampler, in a loop
 * simple enough to be vectorized: the same operations on each lane.
 */
static inline QEMU_ALWAYS_INLINE void vgl_coords(const VglSampler *sm,
                                                int x, int y, int n,
                                                int *i0, int *j0,
                                                int *wx, int *wy)
{
    const float c0 = sm->c[0], c1 = sm->c[1];
    const float dx0 = sm->dx[0], dx1 = sm->dx[1];
    const float dy0 = sm->dy[0], dy1 = sm->dy[1];
    const uint32_t w = sm->w, h = sm->h;
    const bool unnormalized = sm->unnormalized;
    int i;

    for (i = 0; i < n; i++) {
        float u = c0 + dx0 * (x + i) + dy0 * y;
        float v = c1 + dx1 * (x + i) + dy1 * y;
        float s = unnormalized ? u : u * w;
        float t = unnormalized ? v : v * h;

        if (!(fabsf(s) < 0x1p30f && fabsf(t) < 0x1p30f)) {
            i0[i] = j0[i] = -1;
            wx[i] = wy[i] = 0;
            continue;
        }
        i0[i] = (int)floorf(s);
        j0[i] = (int)floorf(t);
        wx[i] = (int)((s - i0[i]) * 256.0f);
        wy[i] = sm->fmt.alpha_only && sm->filter == 1 ? 0 :
                (int)((t - j0[i]) * 256.0f);
    }
}

/* the texel at p of a fast kind as lanes, as vgl_texel_kind() reads it */
static inline QEMU_ALWAYS_INLINE uint64_t vgl_texel_lanes(const VglSampler *sm,
                                                       unsigned kind,
                                                       const uint8_t *p)
{
    int c[4];

    switch (kind) {
    case TEX_LUT16:
        return sm->lut[lduw_le_p(p)];
    case TEX_INDEX8:
        return sm->clut_lanes[p[0]];
    default:
        vgl_texel_kind(sm, kind, p, c);
        return vgl_lanes(c);
    }
}

/*
 * The point or (bi)linear sample of an affine sampler of a fast kind at
 * footprint (i0, j0) with weights (wx, wy) from vgl_coords(), when the
 * footprint lies inside the image; returns false, having computed
 * nothing, otherwise. Inside the image the weights are 0..255: the texel
 * coordinate s is small, so s - i0 is exact and below 1, or NaN, which
 * converts to 0 for both. The texels are then blended in lanes, two and
 * four channels at a time: no lane overflows (t * (256 - w) + t' * w <=
 * 255 * 256 in 16 bits, then below 2^25 in 32 bits), so each channel
 * gets the per-channel result.
 */
static inline QEMU_ALWAYS_INLINE bool vgl_fetch_lanes(const VglSampler *sm,
                                                     unsigned kind, bool point,
                                                     int i0, int j0,
                                                     int wx, int wy,
                                                     uint64_t *out)
{
    const uint64_t lo = 0x0000FFFF0000FFFFull, half = 0x0000800000008000ull;
    const unsigned tb = kind == TEX_LUT16 ? 2 : sm->tbytes;
    const uint8_t *p;
    uint64_t top, bot, rb, ga;

    if (point) {
        if ((unsigned)i0 >= sm->w || (unsigned)j0 >= sm->h) {
            return false;
        }
        *out = vgl_texel_lanes(sm, kind, sm->mem.host +
                                         (uint64_t)j0 * sm->stride +
                                         (uint64_t)i0 * tb);
        return true;
    }
    if ((unsigned)i0 >= sm->w - 1 || (unsigned)j0 >= sm->h - 1) {
        return false;
    }
    p = sm->mem.host + (uint64_t)j0 * sm->stride + (uint64_t)i0 * tb;
    top = vgl_texel_lanes(sm, kind, p) * (256 - wx) +
          vgl_texel_lanes(sm, kind, p + tb) * wx;
    p += sm->stride;
    bot = vgl_texel_lanes(sm, kind, p) * (256 - wx) +
          vgl_texel_lanes(sm, kind, p + tb) * wx;
    /* R and B, G and A in 32-bit lanes */
    rb = (top & lo) * (256 - wy) + (bot & lo) * wy + half;
    ga = ((top >> 16) & lo) * (256 - wy) + ((bot >> 16) & lo) * wy + half;
    *out = ((rb >> 16) & lo) | ((ga >> 16) & lo) << 16;
    return true;
}

/*
 * vgl_sample_in() for an affine, (bi)linear TEX_LUT16 sampler whose 2x2
 * footprint at (x, y) lies inside the image (else false, see above)
 */
static inline QEMU_ALWAYS_INLINE bool vgl_bilinear16(const VglSampler *sm,
                                                    int x, int y,
                                                    uint64_t *out)
{
    int i0, j0, wx, wy;

    vgl_coords(sm, x, y, 1, &i0, &j0, &wx, &wy);
    return vgl_fetch_lanes(sm, TEX_LUT16, false, i0, j0, wx, wy, out);
}

/* gradient colour ramp: image row 0, texel i holding position i / (w - 1) */
static void vgl_ramp(VglSampler *sm, double g, int c[4])
{
    float s;
    int i0, wx, t0[4], t1[4], k;

    if (!isfinite(g) || (sm->tile == TILE_COLOR && (g < 0.0 || g > 1.0))) {
        memcpy(c, sm->border, sizeof(sm->border));
        return;
    }
    if (sm->tile == TILE_PAD) {
        g = CLAMP(g, 0.0, 1.0);
    }
    s = g * (sm->w - 1);
    if (!(fabsf(s) < 0x1p30f)) {
        memcpy(c, sm->border, sizeof(sm->border));
        return;
    }
    if (sm->filter == 0) {
        vgl_texel(sm, (int)floorf(s + 0.5f), 0, c);
        return;
    }
    i0 = (int)floorf(s);
    wx = (int)((s - i0) * 256.0f);
    vgl_texel(sm, i0, 0, t0);
    vgl_texel(sm, i0 + 1, 0, t1);
    for (k = 0; k < 4; k++) {
        c[k] = (t0[k] * (256 - wx) + t1[k] * wx + 128) >> 8;
    }
}

/* ---- pixel engine ---- */

typedef struct {
    VsiVgliteState *s;
    uint32_t ctrl;
    unsigned image_mode, blend, paint;
    int color[4];               /* as programmed */
    int color_pm[4];            /* premultiplied when requested */
    VglFormat fmt;
    VglMem mem;
    uint32_t stride;
    int clip_w, clip_h;
    int win_y0;                 /* first row mapped in mem */
    bool fast;                  /* mem is host-mapped and fmt has a layout */
    VglLayout layout;
    const uint64_t *dlut;       /* fast 16-bit target: pixel -> lanes */
    bool exact;                 /* fast, every bit a channel: round trips */
    bool use_image, use_paint;
    VglSampler image, pattern;
    double grad[9];             /* c X Y rc rX rY rXX rYY rXY */
} VglPE;

static inline QEMU_ALWAYS_INLINE int vgl_mul(int a, int b)
{
    return (a * b + 127) / 255;
}

static void vgl_paint(VglPE *pe, int x, int y, int p[4])
{
    int t[4], k;

    if (pe->use_paint && pe->paint != PAINT_PATTERN) {
        const double *g = pe->grad;
        double pos = g[0] + g[1] * x + g[2] * y;

        if (pe->paint == PAINT_RADIAL) {
            double r = g[3] + g[4] * x + g[5] * y + g[6] * x * x +
                       g[7] * y * y + g[8] * x * y;

            pos += sqrt(MAX(r, 0.0));
        }
        vgl_ramp(&pe->pattern, pos, p);
        return;
    }
    if (pe->use_paint) {
        vgl_sample(&pe->pattern, x, y, p);
        if (pe->image_mode == IM_MULTIPLY) {
            for (k = 0; k < 4; k++) {
                p[k] = vgl_mul(p[k], pe->color[k]);
            }
        }
        return;
    }
    if (!pe->use_image) {
        memcpy(p, pe->color_pm, sizeof(pe->color_pm));
        return;
    }
    vgl_sample(&pe->image, x, y, t);
    switch (pe->image_mode) {
    case IM_MULTIPLY:
        for (k = 0; k < 4; k++) {
            p[k] = vgl_mul(t[k], pe->color[k]);
        }
        break;
    case IM_STENCIL:
    case IM_RECOLOR:
        for (k = 0; k < 4; k++) {
            p[k] = vgl_mul(pe->color_pm[k], t[CH_A]);
        }
        break;
    default:
        memcpy(p, t, sizeof(t));
        break;
    }
}

/* blend premultiplied source s (already scaled by coverage) onto d */
static inline QEMU_ALWAYS_INLINE void vgl_blend(unsigned mode, const int s[4],
                                             int d[4], int cov)
{
    int sa = s[CH_A], da = d[CH_A], r[4], k;

    for (k = 0; k < 4; k++) {
        int sc = s[k], dc = d[k], v;

        switch (mode) {
        case 0x1:                       /* src over */
            v = sc + vgl_mul(dc, 255 - sa);
            break;
        case 0x2:                       /* dst over */
            v = vgl_mul(sc, 255 - da) + dc;
            break;
        case 0x3:                       /* src in */
            v = vgl_mul(sc, da) + (dc * (256 - cov) >> 8);
            break;
        case 0x4:                       /* dst in: D * Sa (by coverage) */
            v = vgl_mul(dc, sa) + (dc * (256 - cov) >> 8);
            break;
        case 0x5:                       /* multiply */
            v = vgl_mul(sc, 255 - da) + vgl_mul(dc, 255 - sa) +
                vgl_mul(sc, dc);
            break;
        case 0x6:                       /* screen */
            v = sc + dc - vgl_mul(sc, dc);
            break;
        case 0x7:                       /* darken */
            v = MIN(sc + vgl_mul(dc, 255 - sa), dc + vgl_mul(sc, 255 - da));
            break;
        case 0x8:                       /* lighten */
            v = MAX(sc + vgl_mul(dc, 255 - sa), dc + vgl_mul(sc, 255 - da));
            break;
        case 0x9:                       /* additive */
            v = sc + dc;
            break;
        case 0xA:                       /* subtract: D * (1 - Sa) */
            v = vgl_mul(dc, 255 - sa);
            break;
        case 0xC:                       /* LVGL subtract */
            v = dc - sc;
            break;
        default:                        /* none: replace (by coverage) */
            v = sc + (dc * (256 - cov) >> 8);
            break;
        }
        r[k] = v < 0 ? 0 : v > 255 ? 255 : v;
    }
    memcpy(d, r, sizeof(r));
}

/* area: pixels the operation may cover, to weigh setup costs */
static bool vgl_pe_open(VsiVgliteState *s, VglPE *pe, int x1, int y0, int y1,
                        uint64_t area)
{
    uint32_t tcfg = vgl_st(s, ST_TARGET_CONFIG);
    uint32_t size = vgl_st(s, ST_TARGET_SIZE);
    uint32_t stride = vgl_st(s, ST_TARGET_STRIDE);

    memset(pe, 0, sizeof(*pe));
    pe->s = s;
    s->lut_op++;                /* a new user of the vgl_lut16() tables */
    pe->ctrl = vgl_st(s, ST_CONTROL);
    pe->image_mode = CTRL_IMAGE_MODE(pe->ctrl);
    pe->blend = CTRL_BLEND(pe->ctrl);
    pe->paint = CTRL_PAINT(pe->ctrl);
    vgl_abgr(vgl_st(s, ST_COLOR), pe->color);
    memcpy(pe->color_pm, pe->color, sizeof(pe->color));
    /*
     * Drivers set bit 28 (in_premult) when the render target is not
     * premultiplied; the pen colour from LVGL is already premultiplied.
     */
    if (CTRL_OP(pe->ctrl) == OP_CLEAR) {
        pe->blend = 0;
        pe->image_mode = IM_NONE;
        pe->paint = PAINT_COLOR;
    }
    /* BES uses 0x106 as an alpha-only target in addition to 0x100. */
    pe->fmt = vgl_target_format(tcfg == 0x106 ? 0x100 : tcfg);
    if (!pe->fmt.valid || (stride & 0xf0000000)) {
        s->failure = GPU_DRAW_SKIPPED;
        return false;
    }
    if (stride % (pe->fmt.wide_stride ? 4 : pe->fmt.bytes)) {
        return false;
    }
    pe->stride = stride & 0x0FFFFFFF;
    if (pe->fmt.wide_stride) {
        pe->stride = pe->stride / 4 * 3;
    }
    if ((uint64_t)x1 * pe->fmt.bytes > pe->stride) {
        return false;
    }
    pe->clip_w = size & 0xFFFF;
    pe->clip_h = size >> 16;
    if (pe->paint != PAINT_COLOR) {
        pe->use_paint = vgl_sampler_open(s, &pe->pattern, true, area);
        if (!pe->use_paint) {
            return false;
        }
    }
    if (pe->paint == PAINT_LINEAR || pe->paint == PAINT_RADIAL) {
        static const uint8_t reg[9] = {
            ST_PAINT_C0, ST_PAINT_C0 + 2, ST_PAINT_C0 + 4,
            ST_PAINT_C0 + 1, ST_PAINT_C0 + 3, ST_PAINT_C0 + 5,
            ST_GRAD_RXX, ST_GRAD_RYY, ST_GRAD_RXY,
        };
        int i;

        for (i = 0; i < (pe->paint == PAINT_LINEAR ? 3 : 9); i++) {
            pe->grad[i] = vgl_stf(s, reg[i]);
            if (!isfinite(pe->grad[i])) {
                return false;
            }
        }
    }
    if (pe->image_mode != IM_NONE && !pe->use_paint) {
        pe->use_image = vgl_sampler_open(s, &pe->image, false, area);
        if (!pe->use_image) {
            return false;
        }
    }
    pe->win_y0 = y0;
    if (!vgl_mem_open(s, &pe->mem,
                      vgl_st(s, ST_TARGET_ADDR) + (uint64_t)y0 * pe->stride,
                      (uint64_t)pe->stride * (y1 - y0), true)) {
        return false;
    }
    if ((pe->ctrl & CTRL_UNMODELLED) || s->state[0xd1] ||
        (pe->blend > 10 && pe->blend != 12) ||
        (pe->image_mode > IM_STENCIL && pe->image_mode != IM_RECOLOR)) {
        s->failure = GPU_DRAW_SKIPPED;
        return false;
    }
    pe->fast = !s->gpu->paint_reference && vgl_layout(&pe->fmt, &pe->layout);
    if (pe->fast) {
        const VglLayout *l = &pe->layout;

        if (pe->fmt.bytes == 2) {
            pe->dlut = vgl_lut16(s, l, false, area);
        }
        /* reduce(expand(v)) == v for every channel width (checked) */
        pe->exact = !l->fixed && l->bits[0] + l->bits[1] + l->bits[2] +
                                 l->bits[3] == 8 * pe->fmt.bytes;
    }
    return true;
}

/*
 * What the fast span loops read, copied to locals first: every pixel
 * store might alias the device state otherwise, and the compiler would
 * reload it all for each pixel.
 */
typedef struct {
    VglSampler im;
    VglLayout lay;
    unsigned bpp, mode;
    bool use_image;
    bool bilinear16;            /* vgl_bilinear16() applies to im */
    bool white;                 /* opaque white colour */
    int color[4], color_pm[4];
} VglSpan;

static inline QEMU_ALWAYS_INLINE void vgl_span_init(VglPE *pe, VglSpan *sp,
                                                   unsigned kind)
{
    sp->im = pe->image;
    sp->lay = pe->layout;
    sp->bpp = pe->fmt.bytes;
    sp->mode = pe->image_mode;
    sp->use_image = pe->use_image;
    sp->bilinear16 = kind == TEX_LUT16 && !sp->im.perspective &&
                     (sp->im.filter == 1 || sp->im.filter == 2);
    sp->white = vgl_st(pe->s, ST_COLOR) == 0xFFFFFFFF;
    memcpy(sp->color, pe->color, sizeof(sp->color));
    memcpy(sp->color_pm, pe->color_pm, sizeof(sp->color_pm));
}

/*
 * One pixel of vgl_pe_span() for a host-mapped target with a layout and
 * the fill colour or image paint (not a gradient or pattern paint): the
 * operations of the generic loop, with the image texel kind and the blend
 * mode possibly constants for the compiler to fold.
 */
static inline QEMU_ALWAYS_INLINE void vgl_pixel_fast(VglPE *pe,
                                                    const VglSpan *sp,
                                                    uint8_t *px, int x, int y,
                                                    int c, unsigned blend,
                                                    unsigned kind)
{
    int p[4], d[4], t[4], k;

    if (!sp->use_image) {
        memcpy(p, sp->color_pm, sizeof(p));
    } else {
        bool in_range = false;          /* 0 <= t[k] <= 255 for sure */
        uint64_t l;

        if (sp->bilinear16 && vgl_bilinear16(&sp->im, x, y, &l)) {
            vgl_unlanes(l, t);
            in_range = true;
        } else {
            vgl_sample_in(&sp->im, kind, &pe->image, x, y, t);
        }
        switch (sp->mode) {
        case IM_MULTIPLY:
            /* vgl_mul(t, 255) == t for t >= 0 */
            if (sp->white && in_range) {
                memcpy(p, t, sizeof(t));
                break;
            }
            for (k = 0; k < 4; k++) {
                p[k] = vgl_mul(t[k], sp->color[k]);
            }
            break;
        case IM_STENCIL:
        case IM_RECOLOR:
            for (k = 0; k < 4; k++) {
                p[k] = vgl_mul(sp->color_pm[k], t[CH_A]);
            }
            break;
        default:
            memcpy(p, t, sizeof(t));
            break;
        }
    }
    if (c < 256) {
        for (k = 0; k < 4; k++) {
            p[k] = (p[k] * c + 128) >> 8;
        }
    }
    vgl_unpack_fast(&sp->lay, vgl_ld_px(px, sp->bpp), d);
    vgl_blend(blend, p, d, c);
    vgl_st_px(px, sp->bpp, vgl_pack_fast(&sp->lay, d));
}

/* vgl_pe_span() through vgl_pixel_fast(); dst is row y */
static inline QEMU_ALWAYS_INLINE uint64_t vgl_span_fast(VglPE *pe,
                                                       uint8_t *dst,
                                                       int y, int x0, int x1,
                                                       const int *cov,
                                                       unsigned blend,
                                                       unsigned kind)
{
    VglSpan sp;
    uint64_t shaded = 0;
    int x;

    vgl_span_init(pe, &sp, kind);
    for (x = x0; x < x1; x++) {
        int c = cov ? cov[x - x0] : 256;

        if (c > 0) {
            vgl_pixel_fast(pe, &sp, dst + (uint64_t)x * sp.bpp, x, y, c,
                           blend, kind);
            shaded++;
        }
    }
    return shaded;
}

/* pixels sampled ahead of shading in vgl_span_lanes() */
#define VGL_BATCH   32

/*
 * vgl_pe_span() on four channels at once, for a target with a layout of
 * bpp bytes and the fill colour or an affine image of a fast kind read
 * with a point or (bi)linear filter, blend none / src-over / multiply /
 * screen / additive (kind, point, bpp and blend may be constants for the
 * compiler to fold; kind TEX_SLOW stands for the fill colour). These are
 * the steps of vgl_pixel_fast(), and every value is 0..255 here, so each
 * lane operation gives the per-channel result: tint and stencil products
 * and coverage scaling stay below 65536 per lane, vgl_mul() is
 * vgl_lanes_div255(), and the blend results (0 to 3 * 255) are clamped by
 * vgl_lanes_sat(). Pixels whose footprint leaves the image go through
 * vgl_pixel_fast().
 */
static inline QEMU_ALWAYS_INLINE uint64_t vgl_span_lanes(VglPE *pe,
                                                        uint8_t *dst,
                                                        int y, int x0, int x1,
                                                        const int *cov,
                                                        unsigned blend,
                                                        unsigned kind,
                                                        bool point,
                                                        unsigned bpp)
{
    const bool image = kind != TEX_SLOW;
    const uint64_t *dlut = pe->dlut;
    const bool exact = pe->exact;
    /*
     * When the image and the target do not share memory (host pointers:
     * aliased guest addresses map to the same host memory), sampling a
     * batch of pixels before shading any of them reads the same texels as
     * going pixel by pixel, and the samples no longer wait on the stores.
     */
    const bool batch = image &&
        ((uintptr_t)pe->image.mem.host + pe->image.mem.len <= (uintptr_t)pe->mem.host ||
         (uintptr_t)pe->mem.host + pe->mem.len <= (uintptr_t)pe->image.mem.host);
    uint64_t shaded = 0, cpm, color, lb[VGL_BATCH];
    int i0[VGL_BATCH], j0[VGL_BATCH], wx[VGL_BATCH], wy[VGL_BATCH];
    bool ok[VGL_BATCH];
    VglSpan sp;
    int x, i, n, grey = -1;

    vgl_span_init(pe, &sp, kind);
    cpm = vgl_lanes(sp.color_pm);
    color = vgl_lanes(sp.color);
    if (!sp.white && sp.color[0] == sp.color[1] && sp.color[0] == sp.color[2] &&
        sp.color[0] == sp.color[3]) {
        grey = sp.color[0];
    }
    for (x = x0; x < x1; x += n) {
        n = batch ? MIN(x1 - x, VGL_BATCH) : 1;
        if (image) {
            vgl_coords(&sp.im, x, y, n, i0, j0, wx, wy);
            for (i = 0; i < n; i++) {
                ok[i] = (!cov || cov[x + i - x0] > 0) &&
                        vgl_fetch_lanes(&sp.im, kind, point, i0[i], j0[i],
                                        wx[i], wy[i], &lb[i]);
            }
        }
        for (i = 0; i < n; i++) {
            int c = cov ? cov[x + i - x0] : 256;
            uint8_t *px = dst + (uint64_t)(x + i) * bpp;
            uint64_t l = cpm, d, v;
            unsigned sa;

            if (c <= 0) {
                continue;
            }
            shaded++;
            if (image) {
                if (!ok[i]) {
                    vgl_pixel_fast(pe, &sp, px, x + i, y, c, blend, kind);
                    continue;
                }
                l = lb[i];
                switch (sp.mode) {
                case IM_MULTIPLY:
                    if (grey >= 0) {
                        /* a grey tint (a faded white): one product */
                        l = vgl_lanes_div255(l * grey + 127 * LANES_1);
                    } else if (!sp.white) {
                        l = vgl_lanes_div255(vgl_lanes_mul(l, color) +
                                             127 * LANES_1);
                    }
                    break;
                case IM_STENCIL:
                case IM_RECOLOR:
                    l = vgl_lanes_div255(cpm * (l >> 48) + 127 * LANES_1);
                    break;
                }
            }
            if (c < 256) {
                l = ((l * c + 128 * LANES_1) >> 8) & LANES_FF;
            }
            /*
             * Nothing to add: src-over, additive and screen give the target
             * pixel back (vgl_mul(d, 255) == d), and it packs to what it was.
             */
            if (!l && exact && (blend == 0x1 || blend == 0x6 || blend == 0x9)) {
                continue;
            }
            sa = l >> 48;
            if (blend == 0x1 && sa == 255) {
                /* vgl_mul(d, 0) == 0 */
                vgl_st_px(px, bpp, vgl_pack_lanes(&sp.lay, l));
                continue;
            }
            if (bpp == 2 && dlut) {
                d = dlut[lduw_le_p(px)];
            } else {
                int dc[4];

                vgl_unpack_fast(&sp.lay, vgl_ld_px(px, bpp), dc);
                d = vgl_lanes(dc);
            }
            switch (blend) {
            case 0x1:                   /* src over */
                v = l + vgl_lanes_div255(d * (255 - sa) + 127 * LANES_1);
                break;
            case 0x5:                   /* multiply: at most 3 * 255 */
                v = vgl_lanes_div255(l * (255 - (d >> 48)) + 127 * LANES_1) +
                    vgl_lanes_div255(d * (255 - sa) + 127 * LANES_1) +
                    vgl_lanes_div255(vgl_lanes_mul(l, d) + 127 * LANES_1);
                break;
            case 0x6:                   /* screen: vgl_mul(s, d) <= s */
                v = l + d -
                    vgl_lanes_div255(vgl_lanes_mul(l, d) + 127 * LANES_1);
                break;
            case 0x9:                   /* additive */
                v = l + d;
                break;
            default:                    /* none: replace (by coverage) */
                v = l + ((d * (256 - c) >> 8) & LANES_FF);
                break;
            }
            vgl_st_px(px, bpp, vgl_pack_lanes(&sp.lay, vgl_lanes_sat(v)));
        }
    }
    return shaded;
}

/*
 * Shade pixels x0..x1-1 of row y; cov[] = coverage 0..256, or NULL.
 * Returns the number of pixels shaded.
 */
static uint64_t vgl_pe_span(VglPE *pe, int y, int x0, int x1, const int *cov)
{
    unsigned bpp = pe->fmt.bytes;
    uint64_t row = (uint64_t)(y - pe->win_y0) * pe->stride;
    uint8_t *dst = NULL;
    uint64_t shaded = 0;
    int x, k;

    /* A private replay owns only covered runs, not the whole window. */
    for (x = x0; x < x1; ) {
        int first;

        while (x < x1 && cov && cov[x - x0] <= 0) {
            x++;
        }
        first = x;
        while (x < x1 && (!cov || cov[x - x0] > 0)) {
            x++;
        }
        if (first < x) {
            gpu_note_write(pe->s->gpu, vgl_st(pe->s, ST_TARGET_ADDR) +
                           y * pe->stride + first * bpp, (x - first) * bpp);
        }
    }
    /* the whole span inside the host mapping: no per-pixel checks */
    if (pe->fast && row + (uint64_t)x1 * bpp <= pe->mem.len) {
        dst = pe->mem.host + row;
    }
    if (dst && !pe->use_paint) {
        const VglSampler *im = &pe->image;
        unsigned kind = pe->use_image ? im->kind : TEX_SLOW;
        bool point = im->filter == 0, lanes;

        /*
         * Four channels at once for the fill colour and affine point or
         * (bi)linear images of a fast kind, with the common blend modes;
         * inlined for BAL2D's 16-bit images onto a 16-bit target.
         */
        lanes = (!pe->use_image ||
                 (kind != TEX_SLOW && !im->perspective && im->filter != 3)) &&
                (pe->blend == 0x0 || pe->blend == 0x1 || pe->blend == 0x5 ||
                 pe->blend == 0x6 || pe->blend == 0x9);
        if (lanes && kind == TEX_LUT16 && !point && bpp == 2) {
            switch (pe->blend) {
            case 0x0:
                shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, 0x0,
                                        TEX_LUT16, false, 2);
                break;
            case 0x1:
                shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, 0x1,
                                        TEX_LUT16, false, 2);
                break;
            case 0x5:
                shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, 0x5,
                                        TEX_LUT16, false, 2);
                break;
            case 0x6:
                shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, 0x6,
                                        TEX_LUT16, false, 2);
                break;
            default:
                shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, 0x9,
                                        TEX_LUT16, false, 2);
                break;
            }
        } else if (lanes && pe->blend == 0x1) {
            shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, 0x1, kind,
                                    point, bpp);
        } else if (lanes) {
            shaded = vgl_span_lanes(pe, dst, y, x0, x1, cov, pe->blend, kind,
                                    point, bpp);
        } else {
            shaded = vgl_span_fast(pe, dst, y, x0, x1, cov, pe->blend, kind);
        }
        return shaded;
    }
    for (x = x0; x < x1; x++) {
        int c = cov ? cov[x - x0] : 256;
        int p[4], d[4];
        uint32_t raw;
        uint8_t b[4];

        if (c <= 0) {
            continue;
        }
        shaded++;
        vgl_paint(pe, x, y, p);
        if (c < 256) {
            for (k = 0; k < 4; k++) {
                p[k] = (p[k] * c + 128) >> 8;
            }
        }
        if (dst) {
            uint8_t *px = dst + (uint64_t)x * bpp;

            vgl_unpack_fast(&pe->layout, vgl_ld_px(px, bpp), d);
            vgl_blend(pe->blend, p, d, c);
            vgl_st_px(px, bpp, vgl_pack_fast(&pe->layout, d));
            continue;
        }
        raw = vgl_mem_pixel(&pe->mem, row + (uint64_t)x * bpp, bpp);
        vgl_unpack(&pe->fmt, raw, d);
        if (pe->fmt.alpha_only) {
            d[CH_R] = d[CH_G] = d[CH_B] = d[CH_A];
        }
        vgl_blend(pe->blend, p, d, c);
        raw = vgl_pack(&pe->fmt, d);
        stl_le_p(b, raw);
        vgl_mem_write(&pe->mem, row + (uint64_t)x * bpp, b, bpp);
    }
    return shaded;
}

/*
 * Rows y0..y1-1 of a draw operation, to be shaded in bands of rows (see
 * vgl_par_rows()): a path operation's rows (raster), or columns x0..x1-1
 * of each row of a rectangle.
 */
typedef struct VglJob {
    VglPE *pe;
    const struct VglRaster *raster;
    int x0, x1;
    int y0, y1;
    int band, nbands;           /* rows per band, bands */
    int next;                   /* next band to take (atomic) */
} VglJob;

static uint64_t vgl_par_rows(VsiVgliteState *s, VglJob *job);

/* ---- path operation ---- */

typedef struct {
    float x0, y0, x1, y1;       /* y0 < y1 */
    int dir;
} VglEdge;

typedef struct {
    GArray *edges;
    float m[6];
    float scale, bias;
    bool invalid;
} VglFlat;

static void vgl_edge(VglFlat *fl, float x0, float y0, float x1, float y1)
{
    VglEdge e;

    if (!(fabsf(x0) < 0x1p30f && fabsf(y0) < 0x1p30f &&
          fabsf(x1) < 0x1p30f && fabsf(y1) < 0x1p30f)) {
        fl->invalid = true;
        return;
    }
    if (y0 == y1) {
        return;
    }
    if (y0 < y1) {
        e = (VglEdge) { x0, y0, x1, y1, 1 };
    } else {
        e = (VglEdge) { x1, y1, x0, y0, -1 };
    }
    g_array_append_val(fl->edges, e);
}

static void vgl_xform(VglFlat *fl, float x, float y, float *ox, float *oy)
{
    x = x * fl->scale + fl->bias;
    y = y * fl->scale + fl->bias;
    *ox = fl->m[0] * x + fl->m[1] * y + fl->m[2];
    *oy = fl->m[3] * x + fl->m[4] * y + fl->m[5];
}

static int vgl_segments(float dd)
{
    int n = dd >= 2048 || !isfinite(dd) ? 128 : (int)ceilf(sqrtf(dd * 8.0f));

    return n < 1 ? 1 : n > 128 ? 128 : n;
}

/* curves are flattened in device space; points already transformed */
static void vgl_quad(VglFlat *fl, const float *p)
{
    float ddx = p[0] - 2 * p[2] + p[4], ddy = p[1] - 2 * p[3] + p[5];
    int n = vgl_segments(sqrtf(ddx * ddx + ddy * ddy)), i;
    float px = p[0], py = p[1];

    for (i = 1; i <= n; i++) {
        float t = (float)i / n, mt = 1 - t;
        float x = mt * mt * p[0] + 2 * mt * t * p[2] + t * t * p[4];
        float y = mt * mt * p[1] + 2 * mt * t * p[3] + t * t * p[5];

        vgl_edge(fl, px, py, x, y);
        px = x;
        py = y;
    }
}

static void vgl_cubic(VglFlat *fl, const float *p)
{
    float d1x = p[0] - 2 * p[2] + p[4], d1y = p[1] - 2 * p[3] + p[5];
    float d2x = p[2] - 2 * p[4] + p[6], d2y = p[3] - 2 * p[5] + p[7];
    float dd = MAX(sqrtf(d1x * d1x + d1y * d1y),
                   sqrtf(d2x * d2x + d2y * d2y)) * 1.5f;
    int n = vgl_segments(dd), i;
    float px = p[0], py = p[1];

    for (i = 1; i <= n; i++) {
        float t = (float)i / n, mt = 1 - t;
        float a = mt * mt * mt, b = 3 * mt * mt * t, c = 3 * mt * t * t;
        float e = t * t * t;
        float x = a * p[0] + b * p[2] + c * p[4] + e * p[6];
        float y = a * p[1] + b * p[3] + c * p[5] + e * p[7];

        vgl_edge(fl, px, py, x, y);
        px = x;
        py = y;
    }
}

static float vgl_coord(const uint8_t *p, unsigned fmt)
{
    float f;

    switch (fmt) {
    case 0:
        return (int8_t)p[0];
    case 1:
        return (int16_t)lduw_le_p(p);
    case 2:
        return (int32_t)ldl_le_p(p);
    default: {
        uint32_t v = ldl_le_p(p);

        memcpy(&f, &v, sizeof(f));
        return f;
    }
    }
}

static bool vgl_flatten(VsiVgliteState *s, VglFlat *fl, const uint8_t *d,
                        uint32_t len, unsigned fmt)
{
    static const uint8_t ncoord[] = { 0, 0, 2, 2, 2, 2, 4, 4, 6, 6, 0 };
    unsigned cs = fmt == 0 ? 1 : fmt == 1 ? 2 : 4;
    float sx = 0, sy = 0, cx = 0, cy = 0;       /* path space */
    uint32_t off = 0;
    bool open = false;

    while (off < len) {
        uint8_t op = d[off];
        float a[6], p[8];
        unsigned n, i;
        bool rel;

        if (op == 0) {
            break;
        }
        if (op >= ARRAY_SIZE(ncoord)) {
            s->failure = GPU_DRAW_SKIPPED;
            return false;
        }
        off = ROUND_UP(off + 1, cs);
        n = ncoord[op];
        if (off + n * cs > len) {
            return false;
        }
        for (i = 0; i < n; i++) {
            a[i] = vgl_coord(d + off + i * cs, fmt);
            if (!isfinite(a[i])) {
                return false;
            }
        }
        off += n * cs;
        rel = op >= 2 && (op & 1);
        if (rel) {
            for (i = 0; i < n; i += 2) {
                a[i] += cx;
                a[i + 1] += cy;
            }
        }
        switch (op & ~1) {
        case 0x0:                       /* CLOSE (op 1) */
            if (open) {
                vgl_xform(fl, cx, cy, &p[0], &p[1]);
                vgl_xform(fl, sx, sy, &p[2], &p[3]);
                vgl_edge(fl, p[0], p[1], p[2], p[3]);
            }
            cx = sx;
            cy = sy;
            open = false;
            break;
        case 0x2:                       /* MOVE: closes the open subpath */
            if (open) {
                vgl_xform(fl, cx, cy, &p[0], &p[1]);
                vgl_xform(fl, sx, sy, &p[2], &p[3]);
                vgl_edge(fl, p[0], p[1], p[2], p[3]);
            }
            sx = cx = a[0];
            sy = cy = a[1];
            open = false;
            break;
        case 0x4:                       /* LINE */
            vgl_xform(fl, cx, cy, &p[0], &p[1]);
            vgl_xform(fl, a[0], a[1], &p[2], &p[3]);
            vgl_edge(fl, p[0], p[1], p[2], p[3]);
            cx = a[0];
            cy = a[1];
            open = true;
            break;
        case 0x6:                       /* QUAD */
            vgl_xform(fl, cx, cy, &p[0], &p[1]);
            vgl_xform(fl, a[0], a[1], &p[2], &p[3]);
            vgl_xform(fl, a[2], a[3], &p[4], &p[5]);
            vgl_quad(fl, p);
            cx = a[2];
            cy = a[3];
            open = true;
            break;
        case 0x8:                       /* CUBIC */
            vgl_xform(fl, cx, cy, &p[0], &p[1]);
            vgl_xform(fl, a[0], a[1], &p[2], &p[3]);
            vgl_xform(fl, a[2], a[3], &p[4], &p[5]);
            vgl_xform(fl, a[4], a[5], &p[6], &p[7]);
            vgl_cubic(fl, p);
            cx = a[4];
            cy = a[5];
            open = true;
            break;
        case 0xA:                       /* BREAK */
            break;
        }
        if (fl->edges->len > 8192) {
            return false;
        }
    }
    if (open) {                         /* fills close every subpath */
        float p[4];

        vgl_xform(fl, cx, cy, &p[0], &p[1]);
        vgl_xform(fl, sx, sy, &p[2], &p[3]);
        vgl_edge(fl, p[0], p[1], p[2], p[3]);
    }
    return true;
}

/*
 * An edge crossing the current sub-scanline. Sub-scanlines only move
 * down, so an edge joins the active list once (y0 <= sy) and leaves it
 * for good (y1 <= sy): the list holds exactly the edges with
 * y0 <= sy < y1, the set a scan of all edges would find.
 */
typedef struct {
    float x;
    int dir;
    const VglEdge *e;
} VglActive;

/* where edge e crosses sub-scanline sy */
static inline float vgl_cross(const VglEdge *e, float sy)
{
    return e->x0 + (sy - e->y0) * (e->x1 - e->x0) / (e->y1 - e->y0);
}

static void *vgl_grow(void **buf, size_t *have, size_t need)
{
    if (need > *have) {
        g_free(*buf);
        *have = MAX(need, *have * 2);
        *buf = g_malloc(*have);
    }
    return *buf;
}

/* a path operation's edges, shared by the bands of its rows */
typedef struct VglRaster {
    VglPE *pe;
    const VglEdge *e;
    unsigned ne;
    int rx0, ry0, rx1, ry1;
    bool even_odd;
    unsigned quality;
    const uint32_t *order;      /* edge indices by the row of their top end */
    const uint32_t *end;        /* end[r]: end of row r's edges in order[] */
} VglRaster;

/* scratch vgl_raster_rows() needs */
static size_t vgl_raster_scratch(const VglRaster *r)
{
    return (sizeof(VglActive) + sizeof(uint32_t)) * r->ne +
           (sizeof(float) + sizeof(int)) * (r->rx1 - r->rx0);
}

/*
 * Scanline coverage of rows ya..yb-1: quality 0 samples each pixel
 * centre; higher qualities use four sub-scanlines with exact horizontal
 * coverage. Returns the number of pixels shaded.
 *
 * Crossings are sorted by x; the order of equal crossings does not
 * matter: the span between them is empty and skipped, and the winding
 * number after them is the same in any order. So a band of rows may start
 * with its active edges in any order.
 */
static uint64_t vgl_raster_rows(const VglRaster *r, int ya, int yb,
                                void *scratch)
{
    const VglEdge *e = r->e;
    const bool even_odd = r->even_odd;
    const unsigned quality = r->quality, nsub = quality ? 4 : 1;
    const int rx0 = r->rx0, rx1 = r->rx1, w = rx1 - rx0;
    VglActive *act = scratch;
    float *acc = (float *)(act + r->ne);
    int *cov = (int *)(acc + w);
    uint32_t *pend = (uint32_t *)(cov + w);
    unsigned i, j, nact = 0, npend = 0;
    unsigned next = ya > r->ry0 ? r->end[ya - r->ry0 - 1] : 0;
    uint64_t shaded = 0;
    int y, x;

    /*
     * Edges starting above the band wait as well: its first sub-scanline
     * takes the ones still crossing it and drops the others.
     */
    for (i = 0; i < next; i++) {
        pend[npend++] = r->order[i];
    }
    memset(acc, 0, sizeof(float) * w);
    for (y = ya; y < yb; y++) {
        unsigned k;
        /* quality 0: run0..run1-1 waits to be shaded (none if run1 <= run0) */
        int lo = w, hi = -1, run0 = 0, run1 = 0;

        /* edges whose top end lies in this row wait in pend[] */
        while (next < r->end[y - r->ry0]) {
            pend[npend++] = r->order[next++];
        }
        if (!nact && !npend) {
            continue;
        }
        for (k = 0; k < nsub; k++) {
            float sy = y + (k + 0.5f) / nsub, wt = 1.0f / nsub;
            unsigned n = 0;
            int wind = 0;

            for (i = 0; i < nact; i++) {
                if (sy < act[i].e->y1) {
                    act[n].e = act[i].e;
                    act[n].dir = act[i].dir;
                    act[n].x = vgl_cross(act[i].e, sy);
                    n++;
                }
            }
            for (i = 0, j = 0; i < npend; i++) {
                const VglEdge *pe0 = &e[pend[i]];

                if (pe0->y0 > sy) {
                    pend[j++] = pend[i];
                } else if (sy < pe0->y1) {
                    act[n].e = pe0;
                    act[n].dir = pe0->dir;
                    act[n].x = vgl_cross(pe0, sy);
                    n++;
                }
            }
            npend = j;
            nact = n;
            /* insertion sort: the order rarely changes between rows */
            for (i = 1; i < nact; i++) {
                VglActive a = act[i];

                for (j = i; j > 0 && act[j - 1].x > a.x; j--) {
                    act[j] = act[j - 1];
                }
                act[j] = a;
            }
            if (nact < 2) {
                continue;
            }
            for (i = 0; i + 1 < nact; i++) {
                float xa, xb;
                int ia, ib;

                wind += act[i].dir;
                if (!(even_odd ? (wind & 1) : wind)) {
                    continue;
                }
                xa = MAX(act[i].x, (float)rx0);
                xb = MIN(act[i + 1].x, (float)rx1);
                if (xb <= xa) {
                    continue;
                }
                if (!quality) {
                    /*
                     * Pixel centres in [xa, xb) are covered. Spans come
                     * left to right and do not overlap: shade them as
                     * runs at full coverage.
                     */
                    ia = MAX((int)ceilf(xa - 0.5f), rx0);
                    ib = MIN((int)ceilf(xb - 0.5f), rx1);
                    if (ia >= ib) {
                        continue;
                    }
                    if (run1 <= run0 || ia > run1) {
                        /* not adjacent to the waiting run: shade that */
                        if (run1 > run0) {
                            shaded += vgl_pe_span(r->pe, y, run0, run1, NULL);
                        }
                        run0 = ia;
                    }
                    run1 = ib;
                    continue;
                }
                ia = (int)floorf(xa);
                ib = (int)floorf(xb);
                if (ia == ib) {
                    acc[ia - rx0] += (xb - xa) * wt;
                } else {
                    acc[ia - rx0] += (ia + 1 - xa) * wt;
                    for (x = ia + 1; x < ib; x++) {
                        acc[x - rx0] += wt;
                    }
                    if (ib < rx1) {
                        acc[ib - rx0] += (xb - ib) * wt;
                    }
                }
                lo = MIN(lo, ia - rx0);
                hi = MAX(hi, ib - rx0 + 1);
            }
        }
        if (run1 > run0) {
            shaded += vgl_pe_span(r->pe, y, run0, run1, NULL);
        }
        /* every acc[] write above lies in [lo, hi) once clipped */
        lo = MAX(lo, 0);
        hi = MIN(hi, w);
        if (hi <= lo) {
            continue;
        }
        for (x = lo; x < hi; x++) {
            int c = (int)(acc[x] * 256.0f + 0.5f);

            cov[x] = c > 256 ? 256 : c;
        }
        shaded += vgl_pe_span(r->pe, y, rx0 + lo, rx0 + hi, cov + lo);
        memset(acc + lo, 0, sizeof(float) * (hi - lo));
    }
    return shaded;
}

static uint64_t vgl_job_band(VglJob *job, int ya, int yb, void **scratch,
                             size_t *scratch_size)
{
    uint64_t shaded = 0;
    int y;

    if (job->raster) {
        return vgl_raster_rows(job->raster, ya, yb,
                               vgl_grow(scratch, scratch_size,
                                        vgl_raster_scratch(job->raster)));
    }
    for (y = ya; y < yb; y++) {
        shaded += vgl_pe_span(job->pe, y, job->x0, job->x1, NULL);
    }
    return shaded;
}


/* A worker may be replaying a private copy. Keep access accounting on
 * the thread that owns it; do not start another vCPU or a render pool. */
static uint64_t vgl_par_rows(VsiVgliteState *s, VglJob *job)
{
    return vgl_job_band(job, job->y0, job->y1,
                        &s->band_scratch, &s->band_scratch_size);
}

/*
 * Fill a path: its edges are bucketed by row once, then the rows are
 * rasterized in bands. Returns the number of pixels shaded.
 */
static uint64_t vgl_raster(VsiVgliteState *s, VglPE *pe, GArray *ea,
                           int rx0, int ry0, int rx1, int ry1, bool even_odd,
                           unsigned quality)
{
    const VglEdge *e = (const VglEdge *)ea->data;
    unsigned i, ne = ea->len, rows = ry1 - ry0;
    uint32_t *order, *row, *end;
    VglRaster r;
    VglJob job;

    order = vgl_grow(&s->scratch, &s->scratch_size,
                     sizeof(uint32_t) * (2 * ne + rows + 1));
    row = order + ne;
    end = row + ne;
    /*
     * Counting sort of the edges by the row holding their top end (the
     * first row for edges starting above the window). Edges below the
     * window or above its first sub-scanline never cross a sub-scanline.
     */
    memset(end, 0, sizeof(uint32_t) * (rows + 1));
    for (i = 0; i < ne; i++) {
        if (e[i].y0 >= ry1 || e[i].y1 <= ry0) {
            row[i] = UINT32_MAX;
            continue;
        }
        row[i] = e[i].y0 < ry0 ? 0 : (int)floorf(e[i].y0) - ry0;
        end[row[i] + 1]++;
    }
    for (i = 0; i < rows; i++) {
        end[i + 1] += end[i];
    }
    for (i = 0; i < ne; i++) {
        if (row[i] != UINT32_MAX) {
            order[end[row[i]]++] = i;
        }
    }
    /* now end[r] is the end of row r's edges in order[] */
    r = (VglRaster) {
        .pe = pe, .e = e, .ne = ne,
        .rx0 = rx0, .ry0 = ry0, .rx1 = rx1, .ry1 = ry1,
        .even_odd = even_odd, .quality = quality,
        .order = order, .end = end,
    };
    job = (VglJob) { .pe = pe, .raster = &r, .y0 = ry0, .y1 = ry1 };
    return vgl_par_rows(s, &job);
}


/* No pointer to guest memory survives a draw. Tables and raster scratch
 * are per thread so worker replay never shares mutable state with a vCPU. */
static GpuDrawResult gpu_vgl_draw(MiBandGpu *gpu, const uint8_t *data,
                                  size_t length, bool rectangle)
{
    static GPrivate scratch = G_PRIVATE_INIT(vgl_scratch_free);
    static gsize initialized;
    VsiVgliteState *s = g_private_get(&scratch);
    VglFlat fl = {0};
    VglPE pe;
    uint32_t size = gpu->states[0xa13], ctrl = gpu->states[0xa34];
    uint32_t op = CTRL_OP(gpu->states[0xa00]);
    int x0 = 0, y0 = 0, x1 = size & 0xffff, y1 = size >> 16;

    if (!x1 || !y1 || x1 > 1024 || y1 > 1024) {
        return GPU_DRAW_INVALID;
    }
    if (g_once_init_enter(&initialized)) {
        vgl_init_luts();
        g_once_init_leave(&initialized, 1);
    }
    if (!s) {
        s = g_new0(VsiVgliteState, 1);
        s->edges = g_array_new(false, false, sizeof(VglEdge));
        g_private_set(&scratch, s);
    }
    s->gpu = gpu;
    s->state = &gpu->states[0xa00];
    s->unnormalized = gpu->texture_texel_coordinates;
    s->failure = GPU_DRAW_INVALID;
    if (rectangle) {
        int x = (int16_t)lduw_le_p(data), y = (int16_t)lduw_le_p(data + 2);

        /* Some BES streams use a single-unit solid DATA with path op 2. */
        if (op != OP_RECT && op != OP_CLEAR && op != 2) {
            return GPU_DRAW_SKIPPED;
        }
        x0 = MAX(x, 0);
        y0 = MAX(y, 0);
        x1 = MIN(x1, x + lduw_le_p(data + 4));
        y1 = MIN(y1, y + lduw_le_p(data + 6));
    } else {
        uint32_t org = vgl_st(s, ST_TESS_ORIGIN), sz = vgl_st(s, ST_TESS_SIZE);

        if (op != 2) {
            return GPU_DRAW_SKIPPED;
        }
        if ((sz & 0xffff) && (sz >> 16)) {
            x0 = org & 0xffff;
            y0 = org >> 16;
            x1 = MIN(x1, x0 + (int)(sz & 0xffff));
            y1 = MIN(y1, y0 + (int)(sz >> 16));
        }
        fl.edges = s->edges;
        g_array_set_size(fl.edges, 0);
        for (unsigned i = 0; i < 6; i++) {
            fl.m[i] = vgl_stf(s, ST_PATH_MATRIX + i);
            if (!isfinite(fl.m[i])) {
                return GPU_DRAW_INVALID;
            }
        }
        fl.scale = vgl_stf(s, ST_PATH_SCALE);
        fl.bias = vgl_stf(s, ST_PATH_BIAS);
        if (fl.scale == 0) {
            fl.scale = 1; /* older drivers leave the scale register unset */
        }
        if (!isfinite(fl.scale) || !isfinite(fl.bias) ||
            !vgl_flatten(s, &fl, data, length, (ctrl >> 20) & 3) || fl.invalid) {
            return s->failure;
        }
    }
    if (x1 <= x0 || y1 <= y0) {
        return GPU_DRAW_RENDERED;
    }
    if (!vgl_pe_open(s, &pe, x1, y0, y1, (uint64_t)(x1 - x0) * (y1 - y0))) {
        return s->failure;
    }
    if (rectangle) {
        VglJob job = { .pe = &pe, .x0 = x0, .x1 = x1, .y0 = y0, .y1 = y1 };

        vgl_par_rows(s, &job);
        gpu->rendered++;
    } else {
        if (fl.edges->len) {
            vgl_raster(s, &pe, fl.edges, x0, y0, x1, y1,
                       ctrl & PATH_EVEN_ODD, ctrl & 3);
        }
        gpu->path_rendered++;
    }
    return GPU_DRAW_RENDERED;
}

#endif /* MIBAND_GPU_VGLITE_H */
