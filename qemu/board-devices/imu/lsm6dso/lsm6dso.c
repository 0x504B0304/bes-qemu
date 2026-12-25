/* ST LSM6DSO 6-axis IMU on 4-wire SPI: register file, tagged FIFO, INT1.
 * Samples are generated on the virtual clock at the guest-programmed ODR
 * from the latest host motion (see miband_imu_motion.h).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "miband_imu_motion.h"

#define TYPE_LSM6DSO "lsm6dso"
OBJECT_DECLARE_SIMPLE_TYPE(Lsm6dsoState, LSM6DSO)

#define REG_FUNC_CFG_ACCESS 0x01
#define REG_PIN_CTRL        0x02
#define REG_FIFO_CTRL1      0x07
#define REG_FIFO_CTRL2      0x08
#define REG_FIFO_CTRL3      0x09
#define REG_FIFO_CTRL4      0x0a
#define REG_COUNTER_BDR1    0x0b
#define REG_INT1_CTRL       0x0d
#define REG_INT2_CTRL       0x0e
#define REG_WHO_AM_I        0x0f
#define REG_CTRL1_XL        0x10
#define REG_CTRL2_G         0x11
#define REG_CTRL3_C         0x12
#define REG_CTRL4_C         0x13
#define REG_CTRL8_XL        0x17
#define REG_CTRL9_XL        0x18
#define REG_CTRL10_C        0x19
#define REG_STATUS          0x1e
#define REG_OUT_TEMP_L      0x20
#define REG_OUTX_L_G        0x22
#define REG_OUTX_L_A        0x28
#define REG_FIFO_STATUS1    0x3a
#define REG_FIFO_STATUS2    0x3b
#define REG_TIMESTAMP0      0x40
#define REG_TIMESTAMP2      0x42
#define REG_FIFO_TAG        0x78
#define REG_FIFO_Z_H        0x7e

#define EMB_PAGE_SEL        0x02
#define EMB_PAGE_ADDRESS    0x08
#define EMB_PAGE_VALUE      0x09
#define EMB_PAGE_RW         0x17

#define WHO_AM_I_VALUE      0x6c
#define CTRL3_BOOT          (1u << 7)
#define CTRL3_H_LACTIVE     (1u << 5)
#define CTRL3_IF_INC        (1u << 2)
#define CTRL3_SW_RESET      (1u << 0)
#define CTRL4_SLEEP_G       (1u << 6)
#define CTRL8_XL_FS_MODE    (1u << 1)
#define CTRL10_TIMESTAMP_EN (1u << 5)
#define COUNTER_BDR_PULSED  (1u << 7)
#define STATUS_XLDA         (1u << 0)
#define STATUS_GDA          (1u << 1)
#define FIFO_STOP_ON_WTM    (1u << 7)
#define FIFO2_WTM_IA        (1u << 7)
#define FIFO2_OVR_IA        (1u << 6)
#define FIFO2_FULL_IA       (1u << 5)
#define FIFO2_OVR_LATCHED   (1u << 3)
#define INT1_DRDY_XL        (1u << 0)
#define INT1_DRDY_G         (1u << 1)
#define INT1_FIFO_TH        (1u << 3)
#define INT1_FIFO_OVR       (1u << 4)
#define INT1_FIFO_FULL      (1u << 5)
#define FUNC_CFG_EMBEDDED   (1u << 7)
#define FUNC_CFG_SHUB       (1u << 6)
#define PAGE_READ           (1u << 5)
#define PAGE_WRITE          (1u << 6)

#define TAG_GYRO            0x01
#define TAG_ACCEL           0x02
#define TAG_TIMESTAMP       0x04

#define FIFO_WORDS          512
#define TIMESTAMP_LSB_NS    25000
#define NS_PER_MHZ_CYCLE    1000000000000ULL

/* One-based ticks at epoch + ceil(tick * 10^12 / rate_mHz). */
typedef struct SampleClock {
    int64_t epoch;
    uint64_t ticks;
    uint32_t rate;
} SampleClock;

enum { SENSOR_XL, SENSOR_G, SENSOR_COUNT };

typedef struct Lsm6dsoWord {
    uint8_t bytes[7];
} Lsm6dsoWord;

struct Lsm6dsoState {
    SSIPeripheral parent_obj;

    uint8_t regs[128];
    uint8_t embedded[128];
    uint8_t sensor_hub[128];
    uint8_t pages[16][256];

    /* SPI transaction; snapshot_next == 0 means no pending group. */
    unsigned frame;
    uint8_t address;
    bool reading;
    uint8_t snapshot[6];
    uint8_t snapshot_next;
    uint64_t snapshot_overruns;

    /* FIFO */
    Lsm6dsoWord fifo[FIFO_WORDS];
    unsigned fifo_head, fifo_count;
    Lsm6dsoWord fifo_out;
    bool fifo_overrun;
    uint8_t tag_count;
    unsigned timestamp_decimation;

    /* sampling */
    QEMUTimer *timer;
    SampleClock output[SENSOR_COUNT];
    SampleClock batch;
    uint32_t bdr[SENSOR_COUNT];
    unsigned batch_phase[SENSOR_COUNT];
    int64_t timestamp_base_ns;
    MiBandImuMotion motion;

    qemu_irq int1;
    bool int1_level;
    DeviceState *irq_target;
    uint32_t irq_pin;

    uint64_t samples, fifo_words, fifo_overruns;
    uint64_t timer_wakeups, int1_assertions;
};

/* ODR/BDR codes 1..10 share one table; code 11 is 1.6 Hz (XL only). */
static uint32_t lsm6dso_rate_mhz(unsigned code, bool accel)
{
    static const uint32_t rates[] = {
        0, 12500, 26000, 52000, 104000, 208000, 416000, 833000,
        1666000, 3332000, 6667000,
    };
    if (code < ARRAY_SIZE(rates)) {
        return rates[code];
    }
    return code == 11 && accel ? 1600 : 0;
}

static uint32_t lsm6dso_odr_mhz(Lsm6dsoState *s, unsigned sensor)
{
    if (sensor == SENSOR_XL) {
        return lsm6dso_rate_mhz(s->regs[REG_CTRL1_XL] >> 4, true);
    }
    if (s->regs[REG_CTRL4_C] & CTRL4_SLEEP_G) {
        return 0;
    }
    return lsm6dso_rate_mhz(s->regs[REG_CTRL2_G] >> 4, false);
}

static uint32_t lsm6dso_bdr_mhz(Lsm6dsoState *s, unsigned sensor)
{
    uint8_t ctrl3 = s->regs[REG_FIFO_CTRL3];
    return sensor == SENSOR_XL ? lsm6dso_rate_mhz(ctrl3 & 0xf, true)
                               : lsm6dso_rate_mhz(ctrl3 >> 4, false);
}

static unsigned lsm6dso_fifo_mode(Lsm6dsoState *s)
{
    return s->regs[REG_FIFO_CTRL4] & 7;
}

static bool lsm6dso_fifo_collecting(Lsm6dsoState *s)
{
    /* 1 FIFO, 3 continuous-to-FIFO, 6 continuous. Event-triggered
     * bypass modes (4, 7) stay in bypass: no trigger events are modeled. */
    unsigned mode = lsm6dso_fifo_mode(s);
    return mode == 1 || mode == 3 || mode == 6;
}

static unsigned lsm6dso_fifo_watermark(Lsm6dsoState *s)
{
    return s->regs[REG_FIFO_CTRL1] | ((s->regs[REG_FIFO_CTRL2] & 1) << 8);
}

static unsigned lsm6dso_fifo_capacity(Lsm6dsoState *s)
{
    unsigned wtm = lsm6dso_fifo_watermark(s);
    if ((s->regs[REG_FIFO_CTRL2] & FIFO_STOP_ON_WTM) && wtm) {
        return MIN(wtm, FIFO_WORDS);
    }
    return FIFO_WORDS;
}

static uint8_t lsm6dso_fifo_status2(Lsm6dsoState *s)
{
    unsigned wtm = lsm6dso_fifo_watermark(s);
    uint8_t value = (s->fifo_count >> 8) & 3;

    if (wtm && s->fifo_count >= wtm) {
        value |= FIFO2_WTM_IA;
    }
    if (s->fifo_count >= lsm6dso_fifo_capacity(s)) {
        value |= FIFO2_FULL_IA;
        if (s->fifo_overrun) {
            value |= FIFO2_OVR_IA;
        }
    }
    if (s->fifo_overrun) {
        value |= FIFO2_OVR_LATCHED;
    }
    return value;
}

static bool lsm6dso_irq_active(Lsm6dsoState *s)
{
    return s->int1_level ^ !!(s->regs[REG_CTRL3_C] & CTRL3_H_LACTIVE);
}

static void lsm6dso_update_irq(Lsm6dsoState *s)
{
    uint8_t ctrl = s->regs[REG_INT1_CTRL];
    uint8_t fifo = lsm6dso_fifo_status2(s);
    bool pulsed = s->regs[REG_COUNTER_BDR1] & COUNTER_BDR_PULSED;
    bool active =
        ((ctrl & INT1_FIFO_TH) && (fifo & FIFO2_WTM_IA)) ||
        ((ctrl & INT1_FIFO_OVR) && (fifo & FIFO2_OVR_IA)) ||
        ((ctrl & INT1_FIFO_FULL) && (fifo & FIFO2_FULL_IA)) ||
        (!pulsed && (ctrl & INT1_DRDY_XL) && (s->regs[REG_STATUS] & STATUS_XLDA)) ||
        (!pulsed && (ctrl & INT1_DRDY_G) && (s->regs[REG_STATUS] & STATUS_GDA));
    bool level = active ^ !!(s->regs[REG_CTRL3_C] & CTRL3_H_LACTIVE);

    if (level != s->int1_level) {
        s->int1_assertions += active;
        s->int1_level = level;
        qemu_set_irq(s->int1, level);
    }
}

static void lsm6dso_pulse_drdy(Lsm6dsoState *s, uint8_t mask)
{
    /* Pulsed data-ready is ~75 us on hardware; the AP GPIO bank only
     * latches edges, so an immediate assert/release is equivalent. */
    if (!(s->regs[REG_COUNTER_BDR1] & COUNTER_BDR_PULSED) ||
        !(s->regs[REG_INT1_CTRL] & mask) || lsm6dso_irq_active(s)) {
        return;
    }
    bool low = s->regs[REG_CTRL3_C] & CTRL3_H_LACTIVE;
    s->int1_assertions++;
    qemu_set_irq(s->int1, !low);
    qemu_set_irq(s->int1, s->int1_level);
}

static void lsm6dso_fifo_clear(Lsm6dsoState *s)
{
    s->fifo_head = s->fifo_count = 0;
    s->tag_count = 0;
    s->fifo_overrun = false;
    s->timestamp_decimation = 0;
    memset(&s->fifo_out, 0, sizeof(s->fifo_out));
}

static void lsm6dso_fifo_push(Lsm6dsoState *s, uint8_t sensor_tag,
                              const uint8_t data[6])
{
    unsigned capacity = lsm6dso_fifo_capacity(s);
    unsigned tag = (sensor_tag << 3) | ((s->tag_count & 3) << 1);
    Lsm6dsoWord *word;

    if (s->fifo_count >= capacity) {
        s->fifo_overrun = true;
        s->fifo_overruns++;
        if (lsm6dso_fifo_mode(s) == 1) {
            return;                         /* FIFO mode stops when full */
        }
        s->fifo_head = (s->fifo_head + 1) % FIFO_WORDS;
        s->fifo_count--;
    }
    word = &s->fifo[(s->fifo_head + s->fifo_count) % FIFO_WORDS];
    /* TAG_PARITY makes the tag byte's population count odd. */
    word->bytes[0] = tag | !(ctpop8(tag) & 1);
    memcpy(word->bytes + 1, data, 6);
    s->fifo_count++;
    s->fifo_words++;
}

static uint32_t lsm6dso_timestamp(Lsm6dsoState *s, int64_t ns)
{
    if (!(s->regs[REG_CTRL10_C] & CTRL10_TIMESTAMP_EN)) {
        return 0;
    }
    return MAX(ns - s->timestamp_base_ns, 0) / TIMESTAMP_LSB_NS;
}

static void lsm6dso_encode(Lsm6dsoState *s, unsigned sensor,
                            int64_t ns, uint8_t out[6])
{
    for (unsigned axis = 0; axis < 3; axis++) {
        int16_t value;

        if (sensor == SENSOR_XL) {
            static const double fs_mg[] = { 0.061, 0.488, 0.122, 0.244 };
            unsigned fs = (s->regs[REG_CTRL1_XL] >> 2) & 3;
            double lsb = fs_mg[fs];
            if (fs == 1 && (s->regs[REG_CTRL8_XL] & CTRL8_XL_FS_MODE)) {
                lsb = fs_mg[0];             /* XL_FS_MODE: 01 means +-2 g */
            }
            value = miband_imu_counts(
                miband_imu_accel_mg_at(&s->motion, axis, ns), lsb);
        } else {
            static const double fs_mdps[] = { 8.75, 17.5, 35.0, 70.0 };
            uint8_t ctrl2 = s->regs[REG_CTRL2_G];
            double lsb = (ctrl2 & 2) ? 4.375 : fs_mdps[(ctrl2 >> 2) & 3];
            value = miband_imu_counts(
                miband_imu_gyro_mdps_at(&s->motion, axis, ns), lsb);
        }
        stw_le_p(out + axis * 2, value);
    }
}

/*
 * Split before multiplying: even the fastest rate must work after hours
 * of uptime. A late host callback never becomes the new clock origin.
 */
static uint64_t sample_clock_due(const SampleClock *c, int64_t now)
{
    uint64_t ns = MAX(now - c->epoch, 0);

    if (!c->rate) {
        return 0;
    }

    return ns / NS_PER_MHZ_CYCLE * c->rate +
           ns % NS_PER_MHZ_CYCLE * c->rate / NS_PER_MHZ_CYCLE;
}

static int64_t sample_clock_time(const SampleClock *c, uint64_t tick)
{
    return c->epoch + tick / c->rate * NS_PER_MHZ_CYCLE +
           DIV_ROUND_UP(tick % c->rate * NS_PER_MHZ_CYCLE, c->rate);
}

/*
 * The fastest enabled BDR defines FIFO slots. Slower streams use a phase
 * accumulator, not a rounded integer divider (e.g. 26 Hz -> 12.5 Hz).
 */
static uint64_t batch_count(Lsm6dsoState *s, unsigned sensor, uint64_t slots)
{
    uint32_t rate = s->batch.rate;
    uint64_t phase = s->batch_phase[sensor] + slots % rate * s->bdr[sensor];

    s->batch_phase[sensor] = phase % rate;
    return slots / rate * s->bdr[sensor] + phase / rate;
}

static uint64_t timestamp_count(Lsm6dsoState *s, uint64_t slots)
{
    static const unsigned every[] = { 0, 1, 8, 32 };
    unsigned n = every[s->regs[REG_FIFO_CTRL4] >> 6];
    unsigned phase = s->timestamp_decimation;

    if (!n || !(s->regs[REG_CTRL10_C] & CTRL10_TIMESTAMP_EN)) {
        return 0;
    }
    s->timestamp_decimation = (phase + slots) % n;
    /*
     * Slot zero carries a timestamp. Count multiples of n in the
     * half-open interval [phase, phase + slots).
     */
    return DIV_ROUND_UP(phase + slots, n) - DIV_ROUND_UP(phase, n);
}

/*
 * Each slot contributes at least one word. Beyond one FIFO depth the head
 * of a continuous stream is guaranteed to be overwritten; in stop mode
 * the tail is guaranteed to be rejected. Account for it without encoding
 * any unobservable words. The retained slots still use the normal ring.
 */
static void lsm6dso_skip_slots(Lsm6dsoState *s, uint64_t slots)
{
    uint64_t words = timestamp_count(s, slots);
    unsigned space = lsm6dso_fifo_capacity(s) - s->fifo_count;
    uint64_t lost;

    for (unsigned i = 0; i < SENSOR_COUNT; i++) {
        words += batch_count(s, i, slots);
    }
    lost = words > space ? words - space : 0;
    s->fifo_count += words - lost;
    s->fifo_words += lsm6dso_fifo_mode(s) == 1 ? words - lost : words;
    s->fifo_overruns += lost;
    s->fifo_overrun |= lost != 0;
    s->tag_count += slots;
    s->batch.ticks += slots;
}

static void lsm6dso_batch(Lsm6dsoState *s, uint64_t slots)
{
    unsigned capacity = lsm6dso_fifo_capacity(s);
    uint64_t skip = slots > capacity ? slots - capacity : 0;
    bool stop = lsm6dso_fifo_mode(s) == 1;

    if (!stop && skip) {
        lsm6dso_skip_slots(s, skip);
    }
    for (unsigned j = 0; j < slots - skip; j++) {
        int64_t ns = sample_clock_time(&s->batch, ++s->batch.ticks);
        uint8_t data[6] = { 0 };

        if (timestamp_count(s, 1)) {
            stl_le_p(data, lsm6dso_timestamp(s, ns));
            lsm6dso_fifo_push(s, TAG_TIMESTAMP, data);
        }
        for (unsigned i = 0; i < SENSOR_COUNT; i++) {
            if (batch_count(s, i, 1)) {
                uint8_t tag = i == SENSOR_XL ? TAG_ACCEL : TAG_GYRO;

                lsm6dso_encode(s, i, ns, data);
                lsm6dso_fifo_push(s, tag, data);
            }
        }
        s->tag_count++;
    }
    if (stop && skip) {
        lsm6dso_skip_slots(s, skip);
    }
}

/*
 * Materialize elapsed virtual time under the BQL. Output registers hold
 * only the latest conversion. Never replay historical DRDY edges.
 */
static void lsm6dso_sync(Lsm6dsoState *s, int64_t now)
{
    uint8_t ready = 0;
    uint64_t due = sample_clock_due(&s->batch, now);

    if (due > s->batch.ticks) {
        lsm6dso_batch(s, due - s->batch.ticks);
    }
    for (unsigned i = 0; i < SENSOR_COUNT; i++) {
        SampleClock *c = &s->output[i];
        uint64_t ticks = sample_clock_due(c, now);

        if (ticks > c->ticks) {
            unsigned reg = i == SENSOR_XL ? REG_OUTX_L_A : REG_OUTX_L_G;
            lsm6dso_encode(s, i, sample_clock_time(c, ticks), s->regs + reg);
            s->samples += ticks - c->ticks;
            c->ticks = ticks;
            ready |= i == SENSOR_XL ? STATUS_XLDA : STATUS_GDA;
        }
    }
    s->regs[REG_STATUS] |= ready;
    lsm6dso_update_irq(s);
    lsm6dso_pulse_drdy(s, ready);
}

/*
 * A timer is only needed for a future INT1 edge. SPI, motion changes and
 * diagnostics advance the same clocks on demand. While FIFO INT1 is held
 * there is nothing to reassert until the guest acknowledges or drains it.
 */
static void lsm6dso_schedule(Lsm6dsoState *s)
{
    int64_t next = INT64_MAX;
    uint8_t ctrl = s->regs[REG_INT1_CTRL];

    if (!lsm6dso_irq_active(s)) {
        for (unsigned i = 0; i < SENSOR_COUNT; i++) {
            SampleClock *c = &s->output[i];
            uint8_t mask = i == SENSOR_XL ? INT1_DRDY_XL : INT1_DRDY_G;

            if (c->rate && (ctrl & mask)) {
                next = MIN(next, sample_clock_time(c, c->ticks + 1));
            }
        }
        if (s->batch.rate) {
            unsigned cap = lsm6dso_fifo_capacity(s);
            unsigned wtm = lsm6dso_fifo_watermark(s);
            unsigned target = UINT_MAX;

            if ((ctrl & INT1_FIFO_TH) && wtm && wtm <= cap) {
                target = wtm;
            } else if (ctrl & INT1_FIFO_FULL) {
                target = cap;
            } else if (ctrl & INT1_FIFO_OVR) {
                target = cap + 1;
            }
            if (target != UINT_MAX && target > s->fifo_count) {
                /*
                 * Conservative lower bound; a mixed slot can hold two
                 * samples and a timestamp. Re-evaluate on early wake.
                 */
                unsigned max_words = !!s->bdr[0] + !!s->bdr[1] +
                    !!((s->regs[REG_FIFO_CTRL4] >> 6) &&
                       (s->regs[REG_CTRL10_C] & CTRL10_TIMESTAMP_EN));
                unsigned need = target - s->fifo_count;
                unsigned slots = DIV_ROUND_UP(need, max_words);
                uint64_t tick = s->batch.ticks + slots;
                next = MIN(next, sample_clock_time(&s->batch, tick));
            }
        }
    }
    if (next == INT64_MAX) {
        if (timer_pending(s->timer)) {
            timer_del(s->timer);
        }
    } else if (timer_expire_time_ns(s->timer) != next) {
        timer_mod(s->timer, next);
    }
}

static void lsm6dso_tick(void *opaque)
{
    Lsm6dsoState *s = opaque;

    s->timer_wakeups++;
    lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    lsm6dso_schedule(s);
}

static void lsm6dso_before_motion(MiBandImuMotion *motion, int64_t now)
{
    Lsm6dsoState *s = container_of(motion, Lsm6dsoState, motion);

    lsm6dso_sync(s, now);
    lsm6dso_schedule(s);
}

static void lsm6dso_rates_changed(Lsm6dsoState *s, int64_t now)
{
    uint32_t fastest = 0;

    for (unsigned i = 0; i < SENSOR_COUNT; i++) {
        uint32_t odr = lsm6dso_odr_mhz(s, i);
        uint32_t bdr = lsm6dso_fifo_collecting(s) ?
                       MIN(odr, lsm6dso_bdr_mhz(s, i)) : 0;

        if (odr != s->output[i].rate) {
            s->output[i] = (SampleClock){ .epoch = now, .rate = odr };
            s->regs[REG_STATUS] &= ~(i == SENSOR_XL ? STATUS_XLDA : STATUS_GDA);
        }
        if (s->bdr[i] != bdr) {
            s->batch_phase[i] = 0;
            s->bdr[i] = bdr;
        }
        fastest = MAX(fastest, bdr);
    }
    if (fastest != s->batch.rate) {
        s->batch = (SampleClock){ .epoch = now, .rate = fastest };
        memset(s->batch_phase, 0, sizeof(s->batch_phase));
    }
}

static void lsm6dso_registers_reset(Lsm6dsoState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->embedded, 0, sizeof(s->embedded));
    memset(s->sensor_hub, 0, sizeof(s->sensor_hub));
    memset(s->pages, 0, sizeof(s->pages));
    s->regs[REG_PIN_CTRL] = 0x3f;
    s->regs[REG_WHO_AM_I] = WHO_AM_I_VALUE;
    s->regs[REG_CTRL3_C] = CTRL3_IF_INC;
    s->regs[REG_CTRL9_XL] = 0xe0;
    lsm6dso_fifo_clear(s);
    s->timestamp_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    memset(s->output, 0, sizeof(s->output));
    memset(s->bdr, 0, sizeof(s->bdr));
    s->batch = (SampleClock){ 0 };
    memset(s->batch_phase, 0, sizeof(s->batch_phase));
    s->snapshot_next = 0;
    timer_del(s->timer);
}

static bool lsm6dso_read_only(uint8_t reg)
{
    return reg == REG_WHO_AM_I || (reg >= 0x1a && reg <= 0x2d) ||
           (reg >= 0x35 && reg <= 0x3b) ||
           (reg >= REG_TIMESTAMP0 && reg <= 0x43 && reg != REG_TIMESTAMP2) ||
           reg >= REG_FIFO_TAG;
}

static uint8_t *lsm6dso_bank(Lsm6dsoState *s)
{
    uint8_t access = s->regs[REG_FUNC_CFG_ACCESS];
    if (access & FUNC_CFG_EMBEDDED) {
        return s->embedded;
    }
    if (access & FUNC_CFG_SHUB) {
        return s->sensor_hub;
    }
    return s->regs;
}

static uint8_t *lsm6dso_page_cell(Lsm6dsoState *s)
{
    return &s->pages[s->embedded[EMB_PAGE_SEL] >> 4][s->embedded[EMB_PAGE_ADDRESS]];
}

static uint8_t lsm6dso_read(Lsm6dsoState *s, uint8_t reg)
{
    uint8_t *bank = lsm6dso_bank(s);
    uint8_t value;
    bool continuing;

    if (reg != REG_FUNC_CFG_ACCESS && bank == s->embedded) {
        if (reg == EMB_PAGE_VALUE && (s->embedded[EMB_PAGE_RW] & PAGE_READ)) {
            value = *lsm6dso_page_cell(s);
            s->embedded[EMB_PAGE_ADDRESS]++;
            return value;
        }
        return s->embedded[reg];
    }
    if (reg != REG_FUNC_CFG_ACCESS && bank == s->sensor_hub) {
        return s->sensor_hub[reg];
    }

    /*
     * Snapshot the addressed group on its first byte, even when starting
     * in the middle. Repeated reads with IF_INC off are independent.
     */
    continuing = s->snapshot_next && s->snapshot_next == reg;
    s->snapshot_next = 0;
    switch (reg) {
    case REG_STATUS:
        lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        lsm6dso_schedule(s);
        return s->regs[REG_STATUS];
    case REG_FIFO_STATUS1:
        lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        s->snapshot[0] = lsm6dso_fifo_status2(s);
        s->snapshot_overruns = s->fifo_overruns;
        s->snapshot_next = REG_FIFO_STATUS2;
        lsm6dso_schedule(s);
        return s->fifo_count & 0xff;
    case REG_FIFO_STATUS2:
        if (!continuing) {
            lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        value = continuing ? s->snapshot[0] : lsm6dso_fifo_status2(s);
        if (!continuing || s->snapshot_overruns == s->fifo_overruns) {
            s->fifo_overrun = false;
        }
        lsm6dso_update_irq(s);
        lsm6dso_schedule(s);
        return value;
    case REG_TIMESTAMP0 ... REG_TIMESTAMP0 + 3:
        if (!continuing) {
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            stl_le_p(s->snapshot, lsm6dso_timestamp(s, now));
        }
        if (reg < REG_TIMESTAMP0 + 3) {
            s->snapshot_next = reg + 1;
        }
        return s->snapshot[reg - REG_TIMESTAMP0];
    case REG_OUTX_L_G ... REG_OUTX_L_A + 5: {
        bool xl = reg >= REG_OUTX_L_A;
        unsigned base = xl ? REG_OUTX_L_A : REG_OUTX_L_G;

        if (!continuing) {
            lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            memcpy(s->snapshot, s->regs + base, 6);
            s->regs[REG_STATUS] &= ~(xl ? STATUS_XLDA : STATUS_GDA);
            lsm6dso_update_irq(s);
            lsm6dso_schedule(s);
        }
        if (reg < base + 5) {
            s->snapshot_next = reg + 1;
        }
        return s->snapshot[reg - base];
    }
    case REG_FIFO_TAG:
        lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        /* Reading the tag dequeues one word; X..Z then read its data. */
        if (s->fifo_count) {
            s->fifo_out = s->fifo[s->fifo_head];
            s->fifo_head = (s->fifo_head + 1) % FIFO_WORDS;
            s->fifo_count--;
            lsm6dso_update_irq(s);
        } else {
            memset(&s->fifo_out, 0, sizeof(s->fifo_out));
        }
        lsm6dso_schedule(s);
        return s->fifo_out.bytes[0];
    case REG_FIFO_TAG + 1 ... REG_FIFO_Z_H:
        return s->fifo_out.bytes[reg - REG_FIFO_TAG];
    }

    return s->regs[reg];
}

static void lsm6dso_write(Lsm6dsoState *s, uint8_t reg, uint8_t value)
{
    uint8_t *bank = lsm6dso_bank(s);
    int64_t now;

    if (reg != REG_FUNC_CFG_ACCESS && bank == s->embedded) {
        if (reg == EMB_PAGE_VALUE && (s->embedded[EMB_PAGE_RW] & PAGE_WRITE)) {
            *lsm6dso_page_cell(s) = value;
            s->embedded[EMB_PAGE_ADDRESS]++;
        } else {
            s->embedded[reg] = value;
        }
        return;
    }
    if (reg != REG_FUNC_CFG_ACCESS && bank == s->sensor_hub) {
        s->sensor_hub[reg] = value;
        return;
    }
    if (lsm6dso_read_only(reg)) {
        return;
    }

    /*
     * Charge elapsed time to the old configuration, including its range
     * and timestamp origin, before applying a write.
     */
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    lsm6dso_sync(s, now);
    switch (reg) {
    case REG_CTRL3_C:
        if (value & (CTRL3_SW_RESET | CTRL3_BOOT)) {
            /* Both self-clear; reboot also reloads trimming (no state). */
            lsm6dso_registers_reset(s);
            lsm6dso_update_irq(s);
            return;
        }
        break;
    case REG_TIMESTAMP2:
        if (value == 0xaa) {
            s->timestamp_base_ns = now;
        }
        lsm6dso_schedule(s);
        return;
    case REG_CTRL10_C:
        if ((s->regs[reg] ^ value) & CTRL10_TIMESTAMP_EN) {
            s->timestamp_decimation = 0;
        }
        break;
    case REG_FIFO_CTRL4:
        if ((s->regs[reg] ^ value) & 0xc0) {
            s->timestamp_decimation = 0;
        }
        if ((value & 7) == 0) {
            lsm6dso_fifo_clear(s);
        }
        break;
    }
    s->regs[reg] = value;

    switch (reg) {
    case REG_CTRL1_XL:
    case REG_CTRL2_G:
    case REG_CTRL4_C:
    case REG_FIFO_CTRL3:
    case REG_FIFO_CTRL4:
        lsm6dso_rates_changed(s, now);
        break;
    case REG_FIFO_CTRL1:
    case REG_FIFO_CTRL2: {
        unsigned cap = lsm6dso_fifo_capacity(s);
        if (s->fifo_count > cap) {
            if (lsm6dso_fifo_mode(s) != 1) {
                unsigned excess = s->fifo_count - cap;
                s->fifo_head = (s->fifo_head + excess) % FIFO_WORDS;
            }
            s->fifo_count = cap;
        }
        break;
    }
    }
    lsm6dso_update_irq(s);
    lsm6dso_schedule(s);
}

static uint32_t lsm6dso_transfer(SSIPeripheral *dev, uint32_t tx)
{
    Lsm6dsoState *s = LSM6DSO(dev);
    uint8_t rx = 0;

    if (s->frame++ == 0) {
        s->snapshot_next = 0;
        s->reading = tx & 0x80;
        s->address = tx & 0x7f;
        return 0;
    }
    if (s->reading) {
        rx = lsm6dso_read(s, s->address);
    } else {
        lsm6dso_write(s, s->address, tx);
    }
    if (s->regs[REG_CTRL3_C] & CTRL3_IF_INC) {
        /* FIFO output reads roll over from Z_H back to the tag. */
        s->address = s->address == REG_FIFO_Z_H ? REG_FIFO_TAG
                                                : (s->address + 1) & 0x7f;
    }
    return rx;
}

static int lsm6dso_set_cs(SSIPeripheral *dev, bool line_high)
{
    LSM6DSO(dev)->frame = 0;
    return 0;
}

static void lsm6dso_reset(DeviceState *dev)
{
    Lsm6dsoState *s = LSM6DSO(dev);

    SSI_PERIPHERAL(dev)->cs = true;         /* deselected until driven */
    s->frame = 0;
    lsm6dso_registers_reset(s);
    s->int1_level = false;
    qemu_set_irq(s->int1, 0);
}

static void lsm6dso_realize(SSIPeripheral *dev, Error **errp)
{
    Lsm6dsoState *s = LSM6DSO(dev);

    if (s->irq_target) {
        if (s->irq_pin >= 96) {
            error_setg(errp, "lsm6dso irq-pin out of range");
            return;
        }
        qdev_connect_gpio_out(DEVICE(dev), 0,
            qdev_get_gpio_in_named(s->irq_target, "input", s->irq_pin));
    }
}

static void lsm6dso_get_counter(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    Lsm6dsoState *s = LSM6DSO(obj);

    lsm6dso_sync(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    lsm6dso_schedule(s);
    visit_type_uint64(v, name, opaque, errp);
}

static void lsm6dso_init(Object *obj)
{
    Lsm6dsoState *s = LSM6DSO(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lsm6dso_tick, s);
    qdev_init_gpio_out(DEVICE(obj), &s->int1, 1);
    miband_imu_motion_init(&s->motion);
    s->motion.before_update = lsm6dso_before_motion;
    miband_imu_motion_add_properties(obj, &s->motion);
    object_property_add(obj, "samples", "uint64", lsm6dso_get_counter,
                        NULL, NULL, &s->samples);
    object_property_add(obj, "fifo-words", "uint64", lsm6dso_get_counter,
                        NULL, NULL, &s->fifo_words);
    object_property_add(obj, "fifo-overruns", "uint64", lsm6dso_get_counter,
                        NULL, NULL, &s->fifo_overruns);
    object_property_add_uint64_ptr(obj, "timer-wakeups", &s->timer_wakeups,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "int1-assertions", &s->int1_assertions,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint32_ptr(obj, "accel-odr-mhz",
                                   &s->output[SENSOR_XL].rate,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint32_ptr(obj, "gyro-odr-mhz",
                                   &s->output[SENSOR_G].rate,
                                   OBJ_PROP_FLAG_READ);
}

static void lsm6dso_finalize(Object *obj)
{
    Lsm6dsoState *s = LSM6DSO(obj);
    timer_free(s->timer);
}

static const VMStateDescription vmstate_lsm6dso = {
    .name = TYPE_LSM6DSO,
    .unmigratable = true,
};

static Property lsm6dso_props[] = {
    DEFINE_PROP_LINK("irq-target", Lsm6dsoState, irq_target, TYPE_DEVICE,
                     DeviceState *),
    DEFINE_PROP_UINT32("irq-pin", Lsm6dsoState, irq_pin, 0),
    DEFINE_PROP_END_OF_LIST(),
};

static void lsm6dso_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    dc->desc = "ST LSM6DSO 6-axis IMU (SPI)";
    dc->reset = lsm6dso_reset;
    dc->vmsd = &vmstate_lsm6dso;
    device_class_set_props(dc, lsm6dso_props);
    k->realize = lsm6dso_realize;
    k->transfer = lsm6dso_transfer;
    k->set_cs = lsm6dso_set_cs;
    k->cs_polarity = SSI_CS_LOW;
}

static const TypeInfo lsm6dso_info = {
    .name = TYPE_LSM6DSO,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(Lsm6dsoState),
    .instance_init = lsm6dso_init,
    .instance_finalize = lsm6dso_finalize,
    .class_init = lsm6dso_class_init,
};

static void lsm6dso_register_types(void)
{
    type_register_static(&lsm6dso_info);
}

type_init(lsm6dso_register_types)
