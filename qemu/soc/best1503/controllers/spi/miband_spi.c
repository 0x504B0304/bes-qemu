/* BEST1503 AP SPI master: polled data path with an optional SSI bus.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/ssi/ssi.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "miband_peripherals.h"

#define SPI_CR0     0x00
#define SPI_CR1     0x04
#define SPI_DATA    0x08
#define SPI_STATUS  0x0c
#define SPI_TX_ROOM 0x02
#define SPI_RX_DATA 0x04
#define SPI_ENABLE  (1u << 1)
#define SPI_TRACE_LIMIT 4096

/* BMI270 SPI register endpoint. Chip select is driven by a board GPIO. */
#define BMI270_CHIP_ID       0x00
#define BMI270_STATUS        0x03
#define BMI270_SENSOR_TIME   0x18
#define BMI270_INT_STATUS    0x1d
#define BMI270_DATA          0x0c
#define BMI270_INTERNAL_STAT 0x21
#define BMI270_FIFO_LENGTH   0x24
#define BMI270_FIFO_DATA     0x26
#define BMI270_FEATURE_PAGE  0x2f
#define BMI270_FEATURE_DATA  0x30
#define BMI270_ACC_ODR       0x40
#define BMI270_ACC_RANGE     0x41
#define BMI270_GYR_ODR       0x42
#define BMI270_GYR_RANGE     0x43
#define BMI270_FIFO_WTM      0x46
#define BMI270_FIFO_CONFIG0  0x48
#define BMI270_FIFO_CONFIG1  0x49
#define BMI270_FIFO_TIME_EN  0x02
#define BMI270_FIFO_HEADER   0x10
#define BMI270_INT1_CTRL     0x53
#define BMI270_INT_MAP       0x58
#define BMI270_INIT_CTRL     0x59
#define BMI270_INIT_DATA     0x5e
#define BMI270_PWR_CTRL      0x7d
#define BMI270_CMD           0x7e

#define LSM6DSO_FIFO_WTM_L   0x07
#define LSM6DSO_FIFO_WTM_H   0x08
#define LSM6DSO_FIFO_BATCH   0x09
#define LSM6DSO_FIFO_MODE    0x0a
#define LSM6DSO_INT1_CTRL    0x0d
#define LSM6DSO_INT2_CTRL    0x0e
#define LSM6DSO_WHO_AM_I     0x0f
#define LSM6DSO_CTRL1_XL     0x10
#define LSM6DSO_CTRL2_G      0x11
#define LSM6DSO_CTRL3_C      0x12
#define LSM6DSO_STATUS       0x1e
#define LSM6DSO_OUT_G       0x22
#define LSM6DSO_FIFO_STATUS  0x3a
#define LSM6DSO_TIMESTAMP    0x40
#define LSM6DSO_FIFO_TAG     0x78
#define LSM6DSO_FIFO_FRAME   7
#define LSM6DSO_FIFO_DEPTH   256

static void bmi270_tick(void *opaque);
static void lsm6dso_tick(void *opaque);
static void lsm6dso_schedule(MiBandImu *imu);
static void lsm6dso_sample_axes(const MiBandImu *imu, unsigned channel,
                                uint8_t data[6]);

static void imu_clear_fifo(MiBandImu *imu)
{
    imu->fifo_head = 0;
    imu->fifo_used = 0;
    imu->fifo_read_offset = 0;
    imu->fifo_tail_offset = 0;
    imu->fifo_time_pending = false;
    imu->int_status = 0;
}

void miband_imu_reset(MiBandImu *imu)
{
    if (imu->timer) {
        timer_del(imu->timer);
    }
    imu_clear_fifo(imu);
    memset(imu->registers, 0, sizeof(imu->registers));
    memset(imu->features, 0, sizeof(imu->features));
    memset(imu->next_sample_ns, 0, sizeof(imu->next_sample_ns));
    if (imu->model == MIBAND_IMU_LSM6DSO) {
        imu->registers[LSM6DSO_WHO_AM_I] = 0x6c;
        imu->registers[LSM6DSO_CTRL3_C] = 4; /* Register auto-increment. */
        return;
    }
    imu->registers[BMI270_CHIP_ID] = imu->model == MIBAND_IMU_BMI220 ? 0x26 : 0x24;
    imu->registers[BMI270_ACC_RANGE] = 0x02;
    imu->registers[BMI270_FIFO_WTM + 1] = 2;
    imu->registers[BMI270_FIFO_CONFIG0] = BMI270_FIFO_TIME_EN;
    imu->registers[BMI270_FIFO_CONFIG1] = BMI270_FIFO_HEADER;
}

void miband_imu_init(MiBandImu *imu, MiBandImuModel model,
                     void (*signal_irq)(void *),
                        void *opaque)
{
    imu->signal_irq = signal_irq;
    imu->irq_opaque = opaque;
    imu->model = model;
    imu->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                              model == MIBAND_IMU_LSM6DSO ? lsm6dso_tick : bmi270_tick,
                              imu);
    miband_imu_reset(imu);
    imu->attached = true;
}

static void bmi270_encode_sample(MiBandImu *imu, uint8_t sample_bytes[12])
{
    static const int accel_range[] = {2000, 4000, 8000, 16000};
    static const int gyro_range[] = {2000000, 1000000, 500000, 250000, 125000};
    uint8_t power = imu->registers[BMI270_PWR_CTRL];
    uint8_t gyro_index = imu->registers[BMI270_GYR_RANGE] & 7;

    for (unsigned i = 0; i < ARRAY_SIZE(imu->motion); i++) {
        bool gyro = i >= 3;
        bool enabled = gyro ? (power & 2) && (imu->available & 2)
                            : (power & 4) && (imu->available & 1);
        int range = gyro ? gyro_range[MIN(gyro_index, 4)]
                         : accel_range[imu->registers[BMI270_ACC_RANGE] & 3];
        int64_t counts = enabled ? (int64_t)imu->motion[i] * 32768 / range : 0;
        uint16_t sample = CLAMP(counts, INT16_MIN, INT16_MAX);

        sample_bytes[i * 2] = sample;
        sample_bytes[i * 2 + 1] = sample >> 8;
    }
}

static unsigned bmi270_active_channels(const MiBandImu *imu)
{
    uint8_t power = imu->registers[BMI270_PWR_CTRL];

    return ((power & 4 ? 1 : 0) | (power & 2 ? 2 : 0)) & imu->available;
}

static void bmi270_schedule(MiBandImu *imu)
{
    unsigned active = bmi270_active_channels(imu);
    unsigned odr = 0;

    if (!active) {
        timer_del(imu->timer);
        return;
    }
    if (active & 1) {
        odr = imu->registers[BMI270_ACC_ODR] & 0xf;
    }
    if (active & 2) {
        odr = MAX(odr, imu->registers[BMI270_GYR_ODR] & 0xf);
    }
    /* The register encodes 25 Hz at 6 and doubles each step. */
    uint64_t period = 1280000000ULL >> (CLAMP(odr ? odr : 6, 1, 13) - 1);

    if (!timer_pending(imu->timer)) {
        timer_mod(imu->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + period);
    }
}

static void imu_fifo_push(MiBandImu *imu, const uint8_t *bytes,
                             unsigned length)
{
    for (unsigned i = 0; i < length; i++) {
        unsigned tail = (imu->fifo_head + imu->fifo_used) % sizeof(imu->fifo);
        imu->fifo[tail] = bytes[i];
        imu->fifo_used++;
    }
}

static void bmi270_tick(void *opaque)
{
    MiBandImu *imu = opaque;
    uint8_t config = imu->registers[BMI270_FIFO_CONFIG1];
    unsigned active = bmi270_active_channels(imu);
    bool accel = (active & 1) && (config & 0x40);
    bool gyro = (active & 2) && (config & 0x80);
    unsigned watermark = imu->registers[BMI270_FIFO_WTM] |
                        ((imu->registers[BMI270_FIFO_WTM + 1] & 0x1f) << 8);
    unsigned length = 6 * (accel + gyro) + !!(config & BMI270_FIFO_HEADER);

    if ((accel || gyro) && length <= sizeof(imu->fifo) - imu->fifo_used) {
        uint8_t samples[12];
        uint8_t header = 0x80 | (accel ? 0x04 : 0) | (gyro ? 0x08 : 0);

        bmi270_encode_sample(imu, samples);
        if (config & BMI270_FIFO_HEADER) {
            imu_fifo_push(imu, &header, 1);
        }
        if (gyro) {
            imu_fifo_push(imu, samples + 6, 6);
        }
        if (accel) {
            imu_fifo_push(imu, samples, 6);
        }
    }
    unsigned flags = (active ? 0x80 : 0) |
                     (watermark && imu->fifo_used >= watermark ? 2 : 0) |
                     (imu->fifo_used == sizeof(imu->fifo) ? 1 : 0);
    unsigned interrupt_sources = (flags & 3) | ((flags & 0x80) ? 4 : 0);

    imu->int_status |= (active & 1 ? 0x80 : 0) | (active & 2 ? 0x40 : 0) |
                       (flags & 3);
    if (imu->signal_irq && (imu->registers[BMI270_INT1_CTRL] & 8) &&
        (imu->registers[BMI270_INT_MAP] & interrupt_sources)) {
        imu->signal_irq(imu->irq_opaque);
    }
    bmi270_schedule(imu);
}

void miband_imu_set_motion(MiBandImu *imu, uint8_t available,
                              const int32_t motion[6])
{
    if (imu->available != available) {
        imu_clear_fifo(imu);
    }
    memcpy(imu->motion, motion, sizeof(imu->motion));
    imu->available = available;
    if (imu->model == MIBAND_IMU_LSM6DSO) {
        lsm6dso_schedule(imu);
    } else {
        bmi270_schedule(imu);
    }
}

static uint32_t bmi270_sensor_time(void)
{
    /* The 24-bit sensor clock advances every 39.0625 microseconds. */
    return (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) * 2 / 78125) & 0xffffff;
}

void miband_imu_select(void *opaque, bool driven, bool high)
{
    MiBandImu *imu = opaque;
    bool selected = driven && !high;

    if (selected && !imu->selected) {
        imu->frame = 0;
        imu->fifo_read_offset = 0;
        imu->fifo_tail_offset = 0;
        imu->fifo_time_pending = false;
        if (imu->model == MIBAND_IMU_LSM6DSO) {
            lsm6dso_sample_axes(imu, 0, imu->sample + 6);
            lsm6dso_sample_axes(imu, 1, imu->sample);
            imu->sensor_time_latch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 25000;
            imu->fifo_length_latch = imu->fifo_used / LSM6DSO_FIFO_FRAME;
            imu->selected = true;
            return;
        }
        bmi270_encode_sample(imu, imu->sample);
        /* Latch once per SPI frame so a burst cannot straddle a rollover. */
        imu->sensor_time_latch = bmi270_sensor_time();
    }
    imu->selected = selected;
}

static uint8_t bmi270_read_fifo(MiBandImu *imu)
{
    unsigned config = imu->registers[BMI270_FIFO_CONFIG1];
    bool header = config & BMI270_FIFO_HEADER;

    if (imu->fifo_used) {
        unsigned channels = (imu->fifo[imu->fifo_head] >> 2) & 3;
        if (!header) {
            channels = bmi270_active_channels(imu) & (config >> 6);
        }
        unsigned length = header + 6 * ((channels & 1) + !!(channels & 2));
        unsigned offset = (imu->fifo_head + imu->fifo_read_offset) %
                          sizeof(imu->fifo);
        uint8_t value = imu->fifo[offset];

        /* The FIFO commits whole frames. A new SPI read starts at the
         * beginning of an incompletely consumed frame. */
        if (++imu->fifo_read_offset == length) {
            imu->fifo_head = (imu->fifo_head + length) % sizeof(imu->fifo);
            imu->fifo_used -= length;
            imu->fifo_read_offset = 0;
            if (!imu->fifo_used && header &&
                (imu->registers[BMI270_FIFO_CONFIG0] & BMI270_FIFO_TIME_EN)) {
                imu->sensor_time_latch = bmi270_sensor_time();
                imu->fifo_time_pending = true;
            }
        }
        return value;
    }

    unsigned tail = imu->fifo_tail_offset++;
    if (imu->fifo_time_pending) {
        if (tail == 0) {
            return 0x44;
        }
        if (tail < 4) {
            return imu->sensor_time_latch >> (8 * (tail - 1));
        }
    }
    return header || (tail & 1) ? 0x80 : 0;
}

static uint8_t bmi270_transfer(MiBandImu *imu, uint8_t value)
{
    if (imu->frame == 0) {
        imu->address = value & 0x7f;
        imu->reading = value & 0x80;
        imu->frame = 1;
        return 0;
    }
    if (imu->reading && imu->frame == 1) {
        imu->frame = 2;
        return 0; /* One dummy byte following the register address. */
    }
    uint8_t address = imu->address;

    if (imu->reading) {
        if (address == BMI270_FIFO_DATA) {
            return bmi270_read_fifo(imu);
        }
        imu->address = (address + 1) & 0x7f;
        if (address >= BMI270_DATA && address < BMI270_DATA + sizeof(imu->sample)) {
            return imu->sample[address - BMI270_DATA];
        }
        if (address >= BMI270_SENSOR_TIME && address < BMI270_SENSOR_TIME + 3) {
            return imu->sensor_time_latch >> (8 * (address - BMI270_SENSOR_TIME));
        }
        if (address == BMI270_STATUS) {
            uint8_t power = imu->registers[BMI270_PWR_CTRL];
            return 0x10 | ((power & 2) && (imu->available & 2) ? 0x40 : 0) |
                          ((power & 4) && (imu->available & 1) ? 0x80 : 0);
        }
        if (address == BMI270_FIFO_LENGTH) {
            imu->fifo_length_latch = imu->fifo_used;
            return imu->fifo_length_latch;
        }
        if (address == BMI270_FIFO_LENGTH + 1) {
            return imu->fifo_length_latch >> 8;
        }
        if (address == BMI270_INT_STATUS) {
            uint8_t status = imu->int_status;
            imu->int_status = 0;
            return status;
        }
        if (address >= BMI270_FEATURE_DATA && address < BMI270_FEATURE_DATA + 16) {
            return imu->features[imu->registers[BMI270_FEATURE_PAGE] & 7]
                                [address - BMI270_FEATURE_DATA];
        }
        return imu->registers[address];
    }
    if (address == BMI270_INIT_DATA) {
        /* INIT_DATA is a streaming port, not an auto-incrementing register. */
        return 0;
    }
    imu->address = (address + 1) & 0x7f;
    if (address == BMI270_CMD && value == 0xb6) {
        miband_imu_reset(imu);
    } else if (address == BMI270_CMD && value == 0xb0) {
        imu_clear_fifo(imu);
    } else if (address >= BMI270_FEATURE_DATA && address < BMI270_FEATURE_DATA + 16) {
        imu->features[imu->registers[BMI270_FEATURE_PAGE] & 7]
                     [address - BMI270_FEATURE_DATA] = value;
    } else if (address == BMI270_FEATURE_PAGE ||
               (address >= 0x40 && address != BMI270_CMD)) {
        uint8_t previous = imu->registers[address];
        imu->registers[address] = address == BMI270_FIFO_CONFIG0 ? value & 3 : value;
        if ((address == BMI270_FIFO_CONFIG1 && ((previous ^ value) & 0xd0)) ||
            (address == BMI270_PWR_CTRL && ((previous ^ value) & 6) &&
             !(imu->registers[BMI270_FIFO_CONFIG1] & BMI270_FIFO_HEADER))) {
            imu_clear_fifo(imu);
        }
        if (address == BMI270_ACC_ODR || address == BMI270_GYR_ODR ||
            address == BMI270_PWR_CTRL) {
            bmi270_schedule(imu);
        }
        if (address == BMI270_INIT_CTRL) {
            imu->registers[BMI270_INTERNAL_STAT] = value & 1;
        }
    }
    return 0;
}

static int64_t lsm6dso_period(const MiBandImu *imu, unsigned channel)
{
    /* Frequency in tenths of Hz, matching the two output data rate fields. */
    static const uint32_t hz10[] = {0, 125, 260, 520, 1040, 2080, 4170,
                                    8330, 16670, 33330, 66670};
    unsigned odr = imu->registers[LSM6DSO_CTRL1_XL + channel] >> 4;

    if (!(imu->available & (1u << channel)) || !odr) {
        return 0;
    }
    if (odr == 11 && channel == 0) {
        return 625000000; /* 1.6 Hz accelerometer low-power mode. */
    }
    return odr < ARRAY_SIZE(hz10) ? 10000000000LL / hz10[odr] : 0;
}

static void lsm6dso_sample_axes(const MiBandImu *imu, unsigned channel,
                                uint8_t data[6])
{
    static const unsigned accel_ug[] = {61, 488, 122, 244};
    static const unsigned gyro_udps[] = {8750, 17500, 35000, 70000};
    uint8_t ctrl = imu->registers[LSM6DSO_CTRL1_XL + channel];
    unsigned scale = channel == 0 ? accel_ug[(ctrl >> 2) & 3] :
                     ctrl & 2 ? 4375 : gyro_udps[(ctrl >> 2) & 3];
    bool active = lsm6dso_period(imu, channel) != 0;

    for (unsigned i = 0; i < 3; i++) {
        int64_t counts = active ? (int64_t)imu->motion[channel * 3 + i] * 1000 / scale : 0;
        stw_le_p(data + i * 2, CLAMP(counts, INT16_MIN, INT16_MAX));
    }
}

static void lsm6dso_schedule(MiBandImu *imu)
{
    int64_t deadline = INT64_MAX;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned channel = 0; channel < 2; channel++) {
        int64_t period = lsm6dso_period(imu, channel);
        if (!period) {
            imu->next_sample_ns[channel] = 0;
        } else {
            if (!imu->next_sample_ns[channel]) {
                imu->next_sample_ns[channel] = now + period;
            }
            deadline = MIN(deadline, imu->next_sample_ns[channel]);
        }
    }
    if (deadline == INT64_MAX) {
        timer_del(imu->timer);
    } else {
        timer_mod(imu->timer, deadline);
    }
}

static unsigned lsm6dso_watermark(const MiBandImu *imu)
{
    return imu->registers[LSM6DSO_FIFO_WTM_L] |
           (imu->registers[LSM6DSO_FIFO_WTM_H] & 1) << 8;
}

static void lsm6dso_tick(void *opaque)
{
    MiBandImu *imu = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint8_t raised = 0;
    unsigned mode = imu->registers[LSM6DSO_FIFO_MODE] & 7;

    for (unsigned channel = 0; channel < 2; channel++) {
        int64_t period = lsm6dso_period(imu, channel);
        if (!period || now < imu->next_sample_ns[channel]) {
            continue;
        }
        imu->next_sample_ns[channel] = now + period;
        raised |= 1u << channel;
        unsigned batch = (imu->registers[LSM6DSO_FIFO_BATCH] >> (channel * 4)) & 15;
        if (!mode || !batch) {
            continue;
        }
        if (imu->fifo_used == LSM6DSO_FIFO_DEPTH * LSM6DSO_FIFO_FRAME) {
            if (mode != 6) {
                continue;
            }
            imu->fifo_head = (imu->fifo_head + LSM6DSO_FIFO_FRAME) % sizeof(imu->fifo);
            imu->fifo_used -= LSM6DSO_FIFO_FRAME;
        }
        uint8_t frame[LSM6DSO_FIFO_FRAME];
        frame[0] = channel == 0 ? 2 << 3 : 1 << 3;
        lsm6dso_sample_axes(imu, channel, frame + 1);
        imu_fifo_push(imu, frame, sizeof(frame));
    }
    unsigned watermark = lsm6dso_watermark(imu);
    if (watermark && imu->fifo_used / LSM6DSO_FIFO_FRAME >= watermark) {
        raised |= 0x08;
    }
    imu->int_status |= raised & 3;
    if (imu->signal_irq && (raised & (imu->registers[LSM6DSO_INT1_CTRL] |
                                      imu->registers[LSM6DSO_INT2_CTRL]))) {
        imu->signal_irq(imu->irq_opaque);
    }
    lsm6dso_schedule(imu);
}

static uint8_t lsm6dso_transfer(MiBandImu *imu, uint8_t value)
{
    if (!imu->frame) {
        imu->address = value & 0x7f;
        imu->reading = value & 0x80;
        imu->frame = 1;
        return 0;
    }
    unsigned address = imu->address;
    if (imu->registers[LSM6DSO_CTRL3_C] & 4) {
        if (address == LSM6DSO_FIFO_TAG + LSM6DSO_FIFO_FRAME - 1 && imu->reading) {
            imu->address = LSM6DSO_FIFO_TAG;
        } else {
            imu->address = (address + 1) & 0x7f;
        }
    }
    if (imu->reading) {
        if (address >= LSM6DSO_OUT_G && address < LSM6DSO_OUT_G + sizeof(imu->sample)) {
            unsigned offset = address - LSM6DSO_OUT_G;
            if (offset == 5 || offset == 11) {
                imu->int_status &= ~(offset == 5 ? 2 : 1);
            }
            return imu->sample[offset];
        }
        if (address == LSM6DSO_STATUS) {
            return imu->int_status;
        }
        if (address == LSM6DSO_FIFO_STATUS) {
            return imu->fifo_length_latch;
        }
        if (address == LSM6DSO_FIFO_STATUS + 1) {
            unsigned watermark = lsm6dso_watermark(imu);
            return (imu->fifo_length_latch >> 8) |
                   (watermark && imu->fifo_length_latch >= watermark ? 0x80 : 0) |
                   (imu->fifo_length_latch == LSM6DSO_FIFO_DEPTH ? 0x20 : 0);
        }
        if (address >= LSM6DSO_TIMESTAMP && address < LSM6DSO_TIMESTAMP + 4) {
            return imu->sensor_time_latch >> (8 * (address - LSM6DSO_TIMESTAMP));
        }
        if (address >= LSM6DSO_FIFO_TAG && address < LSM6DSO_FIFO_TAG + LSM6DSO_FIFO_FRAME) {
            if (!imu->fifo_used) {
                return 0;
            }
            unsigned offset = address - LSM6DSO_FIFO_TAG;
            uint8_t entry = imu->fifo[(imu->fifo_head + offset) % sizeof(imu->fifo)];
            if (offset == LSM6DSO_FIFO_FRAME - 1) {
                imu->fifo_head = (imu->fifo_head + LSM6DSO_FIFO_FRAME) % sizeof(imu->fifo);
                imu->fifo_used -= LSM6DSO_FIFO_FRAME;
            }
            return entry;
        }
        return imu->registers[address];
    }
    if (address == LSM6DSO_CTRL3_C && (value & 1)) {
        miband_imu_reset(imu);
    } else if (address != LSM6DSO_WHO_AM_I) {
        imu->registers[address] = value;
        if (address == LSM6DSO_FIFO_MODE && !(value & 7)) {
            imu_clear_fifo(imu);
        }
        if (address == LSM6DSO_CTRL1_XL || address == LSM6DSO_CTRL2_G) {
            imu->next_sample_ns[address - LSM6DSO_CTRL1_XL] = 0;
            lsm6dso_schedule(imu);
        }
    }
    return 0;
}

void miband_spi_init(MiBandSpi spi[2])
{
    spi[0].base = 0x40007000;
    spi[1].base = 0x40068000;
}

void miband_spi_expose_bus(MiBandSpi *spi, DeviceState *owner, unsigned index)
{
    g_autofree char *name = g_strdup_printf("miband-ap-spi%u", index);
    spi->index = index;
    spi->bus = ssi_create_bus(owner, name);
}

static unsigned miband_spi_bits(const MiBandSpi *spi)
{
    /* Same CR0 layout as BEST1700: DSS extends to [20:16]. Before the
     * guest programs CR0 the frame width is treated as eight bits. */
    unsigned bits = ((spi->cr0 >> 16) & 0x1f) + 1;
    return bits < 4 ? 8 : bits;
}

static void miband_spi_trace(MiBandSpi *spi, const char *fmt, uint32_t a,
                             uint32_t b)
{
    if (spi->trace_events++ < SPI_TRACE_LIMIT) {
        qemu_log_mask(LOG_UNIMP, fmt, spi->index, a, b);
    }
}

static void miband_spi_drive_cs(MiBandSpi *spi, unsigned index, bool active)
{
    DeviceState *dev = spi->bus ? ssi_get_cs(spi->bus, index) : NULL;

    if (dev) {
        qemu_set_irq(qdev_get_gpio_in_named(dev, SSI_GPIO_CS, 0), !active);
    }
}

/* Hardware chip select follows the controller enable bit: the BES HAL
 * sets CR1 bit 1 around each transfer and clears it afterwards. CR1[10:7]
 * selects the line (Band 9: 0 = IMU, 1 = PPG AFE on SPI0). */
static void miband_spi_set_cs(MiBandSpi *spi, bool active, unsigned index)
{
    if (spi->cs_active == active && (!active || spi->cs_index == index)) {
        return;
    }
    if (spi->cs_active) {
        miband_spi_drive_cs(spi, spi->cs_index, false);
    }
    spi->cs_active = active;
    spi->cs_index = index;
    miband_spi_trace(spi, "miband SPI%u cs=%u cr1=%08x\n", active, spi->cr1);
    if (active) {
        miband_spi_drive_cs(spi, index, true);
    }
}

void miband_spi_reset(MiBandSpi *spi)
{
    spi->cr0 = spi->cr1 = 0;
    spi->rx_data = 0;
    spi->rx_ready = false;
    spi->cs_active = false;
    spi->cs_index = 0;
    for (unsigned index = 0; index < 16; index++) {
        miband_spi_drive_cs(spi, index, false);
    }
}

bool miband_spi_read(MiBandSpi spi[2], hwaddr address, unsigned size,
                     uint64_t *result)
{
    unsigned i;

    if (size != sizeof(uint32_t)) {
        return false;
    }
    for (i = 0; i < 2; i++) {
        if (address == spi[i].base + SPI_STATUS) {
            *result = SPI_TX_ROOM | (spi[i].rx_ready ? SPI_RX_DATA : 0);
            return true;
        }
        if (address == spi[i].base + SPI_DATA) {
            *result = spi[i].rx_data;
            spi[i].rx_ready = false;
            return true;
        }
    }
    return false;
}

uint8_t miband_imu_transfer(MiBandImu *imu, uint8_t value)
{
    if (!imu->attached || !imu->selected) {
        return 0xff;
    }
    return imu->model == MIBAND_IMU_LSM6DSO ?
           lsm6dso_transfer(imu, value) : bmi270_transfer(imu, value);
}

bool miband_motion_parse(const char *value, uint8_t *available,
                         int32_t motion[6], Error **errp)
{
    g_auto(GStrv) fields = g_strsplit(value, ",", 8);
    int64_t mask, sample;

    if (g_strv_length(fields) != 7 ||
        !g_ascii_string_to_signed(fields[0], 10, 0, 3, &mask, NULL)) {
        error_setg(errp, "Invalid motion capability mask or field count");
        return false;
    }
    for (unsigned i = 0; i < 6; i++) {
        if (!g_ascii_string_to_signed(fields[i + 1], 10, -2000000,
                                      2000000, &sample, NULL)) {
            error_setg(errp, "Invalid motion sample");
            return false;
        }
        motion[i] = sample;
    }
    *available = mask;
    return true;
}

void miband_imu_set_motion_string(MiBandImu *imu, const char *value, Error **errp)
{
    int32_t motion[6];
    uint8_t available;

    if (!imu->attached) {
        error_setg(errp, "No SPI motion sensor is attached");
        return;
    }
    if (miband_motion_parse(value, &available, motion, errp)) {
        miband_imu_set_motion(imu, available, motion);
    }
}

bool miband_spi_write(MiBandSpi spi[2], hwaddr address, unsigned size,
                      uint64_t value)
{
    unsigned i;

    if (size != sizeof(uint32_t)) {
        return false;
    }
    for (i = 0; i < 2; i++) {
        MiBandSpi *s = &spi[i];

        if (address == s->base + SPI_CR0) {
            /* Observe only: the machine's register file keeps the value
             * for read-back exactly as before this bus existed. */
            s->cr0 = value;
            return false;
        }
        if (address == s->base + SPI_CR1) {
            s->cr1 = value;
            miband_spi_set_cs(s, value & SPI_ENABLE, (value >> 7) & 0xf);
            return false;
        }
        if (address == s->base + SPI_DATA) {
            uint32_t mask = UINT32_MAX >> (32 - miband_spi_bits(s));
            uint32_t tx = value & mask;
            /* An absent device leaves MISO idle high. */
            uint32_t rx = mask;
            MiBandImu *imu = &s->imu;
            bool imu_selected = imu->attached && imu->selected &&
                !(s->cr1 & (0xfu << 7)) && ((s->cr0 >> 16) & 31) == 7;
            bool config_data = imu_selected && imu->model != MIBAND_IMU_LSM6DSO &&
                imu->frame && !imu->reading && imu->address == BMI270_INIT_DATA;

            if (s->software_cs_transfer && s->cs_active) {
                rx = s->software_cs_transfer(s->software_cs_opaque, tx) & mask;
            } else if (imu_selected) {
                rx = miband_imu_transfer(imu, tx) & mask;
            } else if (s->bus && s->cs_active && ssi_get_cs(s->bus, s->cs_index)) {
                rx = ssi_transfer(s->bus, tx) & mask;
            }
            if (!config_data) {
                miband_spi_trace(s, "miband SPI%u tx=%02x rx=%02x\n", tx, rx);
            }
            s->rx_data = rx;
            s->rx_ready = true;
            return true;
        }
    }
    return false;
}
