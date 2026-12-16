/*
 * Minimal AP bring-up machine for BES best1502p firmware.
 *
 * This machine intentionally models only the Cortex-M33 execution envelope
 * (XIP, AP SRAM, PL011 UART and an observable MMIO window).  It is the first
 * stage of the reference integration; board devices and shared IP are added only
 * after their addresses are backed by SDK/static/runtime evidence.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "bes_runtime_config.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/boards.h"
#include "hw/char/pl011.h"
#include "hw/qdev-clock.h"
#include "hw/qdev-properties.h"
#include "hw/loader.h"
#include "chardev/char.h"
#include "exec/address-spaces.h"
#include "qom/object.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "sysemu/sysemu.h"
#include "sysemu/reset.h"
#include "sysemu/runstate.h"
#include "best1502x_media.h"
#include "sysemu/runstate-action.h"
#include "best1502p_nor.h"
#include "best1502p_timer.h"
#include "best1502p_ispi.h"
#include "best1502p_spi.h"
#include "best1502p_psram.h"
#include "best1502p_memsc.h"
#include "best1502p_aon_reset.h"
#include "best1700_hifi4_endpoint.h"
#include "best1502p_lpu.h"
#include "miband_keyboard.h"
#include "miband_gpu.h"
#include "miband_lcdc.h"
#include "miband_panel_device.h"
#include "miband_display_bridge.h"
#include "best1700_dsi.h"
#include "miband_peripherals.h"
#include "miband_flash.h"
#include "miband_nand_device.h"
#include "miband_zinitix.h"
#include "miband_touch_input.h"
#include "miband_binding_ui.h"
#include "miband_charger.h"
#include "miband_bt.h"
#include "miband_net.h"
#include "miband_keyboard.h"

#define BEST1502P_XIP_BASE       0x0c000000u
#define BEST1502P_NC_BASE        0x28000000u
#define BEST1502P_C_BASE         0x2c000000u
#define BEST1502P_RAM_BASE       0x20000000u
#define BEST1502P_RAMX_BASE      0x00200000u
#define BEST1502P_RAM_SIZE       0x00200000u /* SDK RAM0..RAM9 */
#define BEST1502P_FLASH_SIZE     0x01000000u /* AP FLASH_SIZE string/SDK window */
#define BEST1502P_PSRAM_BASE     0x3c000000u
#define BEST1502P_PSRAM_SIZE     0x02000000u /* capacity remains an explicit TODO */
#define BEST1502P_PSRAM_NC_BASE  0x38000000u
#define BEST1502P_PSRAM_C_BASE   0x18000000u
#define BEST1502P_PSRAM_X_BASE   0x1c000000u
#define BEST1502P_BT_RAM_BASE    0xc0000000u
#define BEST1502P_BT_RAM_SIZE    0x00010000u
#define BEST1502P_BTC_RAM_BASE   0xa0000000u
#define BEST1502P_BTC_RAM_SIZE   0x00200000u
#define BEST1502P_BT_CPUDUMP_BASE 0xd0700000u
#define BEST1502P_BT_CPUDUMP_SIZE 0x00010000u
#define BEST1502P_BT_REG_BASE    0xd0220000u
#define BEST1502P_BT_REG_SIZE    0x00010000u
#define BEST1502P_BT_EXCH_BASE   0xd0200000u
#define BEST1502P_BT_EXCH_SIZE   0x00020000u
#define BEST1502P_BT_DIGITAL_BASE 0xd0310000u
#define BEST1502P_BT_CMU_BASE    0xd0330000u
#define BEST1502P_BT_RF_BASE     0xd0350000u
#define BEST1502P_MMIO_BASE      0x40000000u
#define BEST1502P_MMIO_SIZE      0x20000000u
#define BEST1502P_ICACHE_BASE    0x03000000u
#define BEST1502P_DCACHE_BASE    0x23000000u
#define BEST1502P_CACHE_SIZE     0x01000000u
#define BEST1502P_MPU_REGIONS    8u
#define BEST1502P_UART1_BASE     0x4000c000u
#define BEST1502P_UART2_BASE     0x4000d000u
#define BEST1502P_TIMER1_BASE    0x40084000u
#define BEST1502X_TIMER2_BASE    0x40002000u
#define BEST1502P_TIMER0_BASE    0x40003000u
#define BEST1502P_TIMER1_SIZE    0x00000100u
#define BEST1502P_POWER_KEY_LEVEL 0x40086040u
#define BEST1502P_Q65_TOUCH_RESET_PIN 77
#define BEST1502P_CROWN_BUTTON_PIN 59
#define BEST1502P_OTS_IRQ_PIN 72
#define BEST1502P_P65_OTS_CS_PIN 53
#define BEST1502P_Q65_OTS_BUS 3
#define BEST1502P_Q65_OTS_ADDRESS 0x32
#define BEST1502P_AON_MEMSC_BASE 0x40080024u
#define BEST1502P_AON_WDT_BASE   0x40082000u
#define BEST1502P_AON_WDT_SIZE   0x00001000u
#define BEST1502P_CMU_MEMSC_BASE 0x400000c0u
/* Private emulator ABI next to the synthetic network device. */
#define BEST1502P_MOTION_BASE    0x4ff01000u
#define BEST1502P_MOTION_ABI     0x4d424d31u

typedef struct Best1502pMachineState Best1502pMachineState;

typedef struct Best1502pMmio {
    Best1502pMachineState *machine;
    hwaddr base;
    uint32_t words[0x2000];
    uint32_t traces;
} Best1502pMmio;

typedef struct Best1502pUartIrq {
    PL011State *uart;
    qemu_irq nvic;
    bool console_rx_wake;
} Best1502pUartIrq;

static void best1502p_uart_irq(void *opaque, int number, int level)
{
    Best1502pUartIrq *route = opaque;
    PL011State *uart = route->uart;

    /* BES acknowledges RX while a new FIFO batch can already be pending.
     * RX is a level: ICR must not strand unread bytes. Upstream PL011 8.2
     * clears the latch unconditionally; qualify this behavior only here. */
    if (uart->read_count >= uart->read_trigger) {
        uart->int_level |= 1u << 4;
        /* O65 leaves the console in overrun-only mode after its boot log.
         * A bare PL011 has no BES wake source to resume the NSH reader.
         * Restore RX on input only for the virtual controller's console. */
        if (route->console_rx_wake && uart->int_enabled == (1u << 9) &&
            (uart->cr & 0x201) == 0x201 && !(uart->dmacr & 1)) {
            uart->int_enabled |= 1u << 4;
        }
    }
    qemu_set_irq(route->nvic, (uart->int_level & uart->int_enabled) != 0);
}

struct Best1502pMachineState {
    MachineState parent;
    ARMv7MState armv7m;
    PL011State uart1;
    PL011State uart2;
    Best1502pUartIrq uart_irq[2];
    MemoryRegion vectors;
    MemoryRegion flash;
    MemoryRegion flash_nc;
    MemoryRegion flash_c;
    Best1502xMedia media;
    MemoryRegion ram;
    MemoryRegion sens_ram;          /* sensor-hub RAM seen by the AP */
    MemoryRegion ramx;
    MemoryRegion psram;
    MemoryRegion psram_nc;
    MemoryRegion psram_c;
    MemoryRegion psram_x;
    MemoryRegion bt_ram;
    MiBandBt bt;
    char *bt_backend;
    bool bt_enabled;
    uint32_t bt_fc32_status_only;
    bool bt_initial_reset_seen;
    Notifier bt_exit;
    MemoryRegion btc_ram;
    MemoryRegion bt_cpudump;
    Best1502pMmio bt_regs_state;
    MemoryRegion bt_regs;
    MemoryRegion bt_exchange;
    Best1502pMmio bt_digital_state;
    MemoryRegion bt_digital;
    Best1502pMmio bt_cmu_state;
    MemoryRegion bt_cmu;
    Best1502pMmio bt_rf_state;
    MemoryRegion bt_rf;
    MemoryRegion bt_aux;
    MemoryRegion psram_ctrl;
    MemoryRegion mmio;
    MemoryRegion icache_mmio;
    MemoryRegion dcache_mmio;
    Best1502pMmio mmio_state;
    Best1502pMmio icache_state;
    Best1502pMmio dcache_state;
    uint32_t aon_alarm_inclusive;
    uint32_t q65_buttons;
    uint32_t p65_spi_crown;
    MiBandSpi crown_spi[2];
    bool power_key_down, gpio_key_down;
    struct {
        QEMUTimer *timer;
        uint8_t registers[256], reg;
        bool select_register;
        bool spi_selected, spi_write;
        int16_t sample;
        int8_t queue[64];
        unsigned head, count;
    } ots;
    Best1502pTimer timer1_state;
    MemoryRegion timer1;
    Best1502pTimer timer0_state;
    MemoryRegion timer2;
    Best1502pTimer timer2_state;
    MemoryRegion timer0;
    Best1502pIspi ispi_state;
    Best1502pLpu lpu;
    uint32_t gpadc_input[8];
    MemoryRegion ispi;
    Best1502pSpi spi0_state;
    Best1502pSpi spi_ext_state;     /* peripheral SPI, no device attached */
    Best1502pNor nor_state;
    MemoryRegion spi0;
    MemoryRegion spi_ext;
    Best1502pPsram psram_ctrl_state;
    Best1502pMemsc aon_memsc_state;
    Best1502pMemsc cmu_memsc_state;
    Best1502pAonReset aon_reset;
    MemoryRegion aon_memsc;
    MemoryRegion cmu_memsc;
    Best1502pMmio aon_wdt_state;
    MemoryRegion aon_wdt;
    Clock *sysclk;
    Clock *refclk;
    uint32_t boot_sp;
    uint32_t boot_pc;
    uint32_t flash_offset;
    uint32_t display_width, display_height, panel_id;
    uint32_t display_te_pin;
    MiBandGpio gpio;
    MiBandGpu gpu;
    MiBandLcdc lcdc;
    MiBandPanelDevice *panel;
    MiBandDisplayBridge *display_bridge;
    Best1700DsiState dsi;
    MemoryRegion gpu_region, lcdc_region;
    char *resource_image;
    bool best1502x;
    bool yaffs_inband;
    char *sensor_image;             /* sensor-hub NOR contents (REDMI Watch 7) */
    uint8_t *sensor_flash;
    Best1502pNor sensor_nor_state;
    GMappedFile *resource_map;
    MiBandNandDevice *nand;
    char *flash_state;
    char *firmware_profile;
    char *p65_media_chardev;
    Best1700Hifi4Endpoint *p65_media;
    char *netdev;
    char *media_chardev;
    MemoryRegion motion_mmio;
    bool motion_mailbox;
    uint32_t motion_sequence;
    uint8_t motion_available;
    int32_t motion_axes[6];
    bool diag_skip_binding, initialized;
    MiBandStore *store;
    Notifier storage_shutdown, storage_exit;
    bool storage_commit_on_exit;
    MiBandFlash nand_ctrl[MIBAND_FLASH_COUNT];
    MiBandDma nand_dma;
    MemoryRegion nand_cache, nand_cache_c;
    MemoryRegion nand_region;
    Best1502pMmio nand_mmio_state;
    uint32_t nand_id, nand_page_size, nand_spare_size;
    uint32_t nor_jedec_id;          /* per-die JEDEC ID of the dual-die NOR */
    uint32_t nand_page_count, nand_pages_per_block;
    MiBandI2c touch_i2c[MIBAND_I2C_COUNT];
    MiBandCharger charger;
    bool charger_model;
    uint32_t charger_i2c_bus, charger_probe_revision;
    uint32_t charger_device_id;
    bool o65_virtual_gauge;
    bool o65_crown;
    struct {
        bool down, selected, data, output;
        uint8_t bits, shift, command, regs[128], head, count;
        int8_t queue[32];
        QEMUTimer *timer;
    } o65_ots;
    MiBandZinitix touch;
    MiBandTouchInput touch_input;
    uint32_t touch_chip_id, touch_i2c_bus, touch_address, touch_irq_pin;
    uint32_t touch_sleep_gesture;
};

#define TYPE_BEST1502P_MACHINE MACHINE_TYPE_NAME("miband-best1502p")
OBJECT_DECLARE_SIMPLE_TYPE(Best1502pMachineState, BEST1502P_MACHINE)

/* O65 bit-bangs a three-wire optical sensor on GPIO72..74, MSB first.
 * A falling chip select starts a command, switching SDIO to input starts
 * a read. The driver consumes Y low then Y high before rearming IRQ45. */
#define O65_SDIO 72
#define O65_MOTION 45
#define O65_KEY_LEVEL 0x40086040u

static void o65_button(DeviceState *dev, bool down)
{
    Best1502pMachineState *s = container_of(SYS_BUS_DEVICE(dev), Best1502pMachineState, armv7m.parent_obj);
    if (s->o65_ots.down != down) {
        s->o65_ots.down = down;
        best1502p_ispi_power_key(&s->ispi_state, down);
    }
}

static void o65_motion(void *opaque)
{
    Best1502pMachineState *s = opaque;
    if (s->o65_ots.count) {
        miband_gpio_set_input(&s->gpio, O65_MOTION, false);
        miband_gpio_raise_edge(&s->gpio, O65_MOTION);
    }
}

static void o65_select(void *opaque, bool output, bool high)
{
    Best1502pMachineState *s = opaque;
    s->o65_ots.selected = output && !high;
    s->o65_ots.bits = 0;
    s->o65_ots.shift = 0;
}

static void o65_data(void *opaque, bool output, bool high)
{
    Best1502pMachineState *s = opaque;
    s->o65_ots.data = high;
    s->o65_ots.output = output;
}

static uint8_t o65_read(Best1502pMachineState *s, uint8_t reg)
{
    int16_t dy = s->o65_ots.count ? s->o65_ots.queue[s->o65_ots.head] * 128 : 0;
    switch (reg) {
    case 0: return 0x35;
    case 2: return s->o65_ots.count ? 0x80 : 0;
    case 6: case 8: return 0;
    case 7: return dy & 0xff;
    case 9:
        if (s->o65_ots.count) {
            s->o65_ots.head = (s->o65_ots.head + 1) % ARRAY_SIZE(s->o65_ots.queue);
            s->o65_ots.count--;
            miband_gpio_set_input(&s->gpio, O65_MOTION, true);
            if (s->o65_ots.count) {
                timer_mod(s->o65_ots.timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30);
            }
        }
        return (uint16_t)dy >> 8;
    default: return s->o65_ots.regs[reg];
    }
}

static void o65_clock(void *opaque, bool output, bool high)
{
    Best1502pMachineState *s = opaque;
    if (!s->o65_ots.selected || !output || !high || s->o65_ots.bits >= 16) {
        return;
    }
    if (s->o65_ots.output) {
        s->o65_ots.shift = (s->o65_ots.shift << 1) | s->o65_ots.data;
        if (s->o65_ots.bits == 7) {
            s->o65_ots.command = s->o65_ots.shift;
        } else if (s->o65_ots.bits == 15 && (s->o65_ots.command & 0x80)) {
            s->o65_ots.regs[s->o65_ots.command & 0x7f] = s->o65_ots.shift;
        }
    } else if (s->o65_ots.bits >= 8) {
        if (s->o65_ots.bits == 8) {
            s->o65_ots.shift = o65_read(s, s->o65_ots.command & 0x7f);
        }
        miband_gpio_set_input(&s->gpio, O65_SDIO, s->o65_ots.shift & 0x80);
        s->o65_ots.shift <<= 1;
    }
    s->o65_ots.bits++;
}

static void o65_pending(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    uint32_t pending = BEST1502P_MACHINE(obj)->o65_ots.count;
    visit_type_uint32(v, name, &pending, errp);
}

static void o65_steps(Object *obj, Visitor *v, const char *name,
                      void *opaque, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    int32_t steps;
    if (!visit_type_int32(v, name, &steps, errp)) {
        return;
    }
    if (steps < -8 || !steps || steps > 8) {
        error_setg(errp, "invalid crown step count");
        return;
    }
    if (s->o65_ots.count + abs(steps) > ARRAY_SIZE(s->o65_ots.queue)) {
        error_setg(errp, "optical crown queue is full");
        return;
    }
    bool start = !s->o65_ots.count;
    for (int i = 0; i < abs(steps); i++) {
        unsigned tail = (s->o65_ots.head + s->o65_ots.count++) % ARRAY_SIZE(s->o65_ots.queue);
        s->o65_ots.queue[tail] = steps < 0 ? -1 : 1;
    }
    if (start) {
        o65_motion(s);
    }
}

static void o65_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;
    QEMUTimer *timer = s->o65_ots.timer;
    timer_del(timer);
    memset(&s->o65_ots, 0, sizeof(s->o65_ots));
    s->o65_ots.timer = timer;
    best1502p_ispi_power_key_reset(&s->ispi_state);
    miband_gpio_set_input(&s->gpio, O65_MOTION, true);
}


/* Opt-in diagnostic wiring of the qualified VG-Lite 0x265/LCDC apertures.
 * Board dimensions come from launch configuration. Only guest-rendered
 * pixels reach the host display bridge. */
static uint64_t best1502p_gpu_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1502pMachineState *s = opaque;
    uint64_t value = 0;
    miband_gpu_read(&s->gpu, 0x40220000 + addr, size, &value);
    return value;
}

static void best1502p_gpu_write(void *opaque, hwaddr addr,
                                uint64_t value, unsigned size)
{
    Best1502pMachineState *s = opaque;
    miband_gpu_write(&s->gpu, 0x40220000 + addr, size, value);
}

static uint64_t best1502p_lcdc_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1502pMachineState *s = opaque;
    uint64_t value = 0;
    miband_lcdc_read(&s->lcdc, 0x40200000 + addr, size, &value);
    return value;
}

static void best1502p_lcdc_write(void *opaque, hwaddr addr,
                                 uint64_t value, unsigned size)
{
    Best1502pMachineState *s = opaque;
    miband_lcdc_write(&s->lcdc, 0x40200000 + addr, size, value);
}

static const MemoryRegionOps best1502p_gpu_ops = {
    .read = best1502p_gpu_read, .write = best1502p_gpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static const MemoryRegionOps best1502p_lcdc_ops = {
    .read = best1502p_lcdc_read, .write = best1502p_lcdc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

static bool best1502p_dsi_panel_write(void *opaque, uint8_t command,
                                      const uint8_t *data, size_t length)
{
    Best1502pMachineState *s = opaque;
    return miband_panel_dcs_write(s->panel, command, data, length);
}

static int best1502p_dsi_panel_read(void *opaque, uint8_t command,
                                   uint8_t *data, size_t capacity)
{
    Best1502pMachineState *s = opaque;
    int length = miband_panel_dcs_read(s->panel, command, data, capacity);

    /* Q65's RM690C0 reports the booster active when out of sleep.
     * Its ESD check compares register 0x0a against 0xb4 with mask 0xf4
     * while the panel is in partial mode. */
    if (s->nor_jedec_id == 0xc86017 && s->panel_id == 0x450120 &&
        command == 0x0a && length == 1 && (data[0] & 0x10)) {
        data[0] |= 0x80;
    }
    return length;
}

static void best1502p_panel_te(void *opaque)
{
    Best1502pMachineState *s = opaque;
    if (s->display_te_pin < 96) {
        miband_gpio_raise_edge(&s->gpio, s->display_te_pin);
    }
}

static const MemoryRegionOps best1502p_nand_ops;

static void best1502p_q65_power_key(DeviceState *dev, bool down)
{
    Best1502pMachineState *s = container_of(ARMV7M(dev), Best1502pMachineState, armv7m);

    if (s->power_key_down != down) {
        s->power_key_down = down;
        best1502p_ispi_power_key(&s->ispi_state, down);
    }
}

static void best1502p_crown_gpio_key(DeviceState *dev, bool down)
{
    Best1502pMachineState *s = container_of(ARMV7M(dev), Best1502pMachineState, armv7m);

    if (s->gpio_key_down != down) {
        s->gpio_key_down = down;
        miband_gpio_set_input(&s->gpio, BEST1502P_CROWN_BUTTON_PIN, !down);
        miband_gpio_raise_edge(&s->gpio, BEST1502P_CROWN_BUTTON_PIN);
    }
}

/* HX3510M subset used by Q65's optical crown driver. The driver reads
 * the motion register and then fetches the two 16-bit signed axes as
 * separate byte reads. Keep one coherent sample until the final read. */
static void best1502p_q65_ots_start(void *opaque, bool read)
{
    Best1502pMachineState *s = opaque;
    s->ots.select_register = !read;
}

static void best1502p_q65_ots_write(void *opaque, uint8_t value)
{
    Best1502pMachineState *s = opaque;
    if (s->ots.select_register) {
        s->ots.reg = value;
        s->ots.select_register = false;
    } else {
        s->ots.registers[s->ots.reg++] = value;
    }
}

static uint8_t best1502p_q65_ots_read(void *opaque)
{
    Best1502pMachineState *s = opaque;
    uint16_t motion = s->ots.sample;
    uint8_t reg = s->ots.reg++;

    switch (reg) {
    case 0x00:
        return 0x35; /* Product ID */
    case 0x02:
        return motion ? 0x80 : 0;
    case 0x06:
        return 0; /* Y low */
    case 0x07:
        return motion; /* X low */
    case 0x08:
        return 0; /* Y high */
    case 0x09:
        if (s->ots.sample) {
            s->ots.sample = 0;
            miband_gpio_set_input(&s->gpio, BEST1502P_OTS_IRQ_PIN, true);
            timer_del(s->ots.timer);
            if (s->ots.count) {
                timer_mod(s->ots.timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30);
            }
        }
        return motion >> 8; /* X high, latched before acknowledging IRQ */
    default:
        return s->ots.registers[reg];
    }
}

static void best1502p_q65_ots_stop(void *opaque)
{
}

static void best1502p_q65_ots_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;
    timer_del(s->ots.timer);
    memset(s->ots.registers, 0, sizeof(s->ots.registers));
    s->ots.reg = 0;
    s->ots.select_register = true;
    s->ots.sample = 0;
    s->ots.head = s->ots.count = 0;
    miband_gpio_set_input(&s->gpio, BEST1502P_OTS_IRQ_PIN, true);
}

/* HX3507 uses a GPIO chip select across separate SSP send/receive
 * operations. The first byte is the address, with bit 7 set for a write. */
static void best1502p_p65_ots_cs(void *opaque, bool output, bool high)
{
    Best1502pMachineState *s = opaque;
    bool selected = output && !high;

    if (selected && !s->ots.spi_selected) {
        s->ots.select_register = true;
    }
    s->ots.spi_selected = selected;
}

static uint32_t best1502p_p65_ots_transfer(void *opaque, uint32_t value)
{
    Best1502pMachineState *s = opaque;

    if (!s->ots.spi_selected) {
        return 0xff;
    }
    if (s->ots.select_register) {
        s->ots.reg = value & 0x7f;
        s->ots.spi_write = !!(value & 0x80);
        s->ots.select_register = false;
        return 0;
    }
    if (s->ots.spi_write) {
        best1502p_q65_ots_write(s, value);
        return 0;
    }
    if (s->ots.reg == 0x03) {
        /* The HX3507 scan command completes immediately. */
        return s->ots.registers[s->ots.reg++] & ~1;
    }
    return best1502p_q65_ots_read(s);
}

static void best1502p_p65_ots_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;

    miband_spi_reset(&s->crown_spi[0]);
    miband_spi_reset(&s->crown_spi[1]);
    s->ots.spi_selected = s->ots.spi_write = false;
    s->gpio_key_down = false;
    miband_gpio_set_input(&s->gpio, BEST1502P_CROWN_BUTTON_PIN, true);
    best1502p_q65_ots_reset(s);
}

static void best1502p_q65_ots_tick(void *opaque)
{
    Best1502pMachineState *s = opaque;
    if (s->ots.sample) {
        /* If the guest disabled the sensor, discard expired motion so it
         * cannot block the queue or replay after the next wake. */
        s->ots.sample = 0;
        s->ots.head = s->ots.count = 0;
        miband_gpio_set_input(&s->gpio, BEST1502P_OTS_IRQ_PIN, true);
        return;
    }
    if (!s->ots.count) {
        return;
    }
    /* Q65 filters the first delta after a direction change. Leave enough
     * motion for the second sample to cross the guest's scroll threshold. */
    /* P65 rejects raw motion magnitudes above 220. */
    s->ots.sample = s->ots.queue[s->ots.head] * (s->p65_spi_crown ? 128 : 225);
    s->ots.head = (s->ots.head + 1) % ARRAY_SIZE(s->ots.queue);
    s->ots.count--;
    miband_gpio_set_input(&s->gpio, BEST1502P_OTS_IRQ_PIN, false);
    miband_gpio_raise_edge(&s->gpio, BEST1502P_OTS_IRQ_PIN);
    timer_mod(s->ots.timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 350);
}

static void best1502p_get_crown_pending(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint32_t pending = s->ots.count + !!s->ots.sample;

    visit_type_uint32(v, name, &pending, errp);
}

static void best1502p_set_crown_steps(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    int32_t steps;
    unsigned samples;

    if (!visit_type_int32(v, name, &steps, errp)) {
        return;
    }
    if (!s->initialized || !s->ots.timer) {
        error_setg(errp, "optical crown is unavailable");
        return;
    }
    if (steps < -8 || steps > 8 || !steps) {
        error_setg(errp, "crown-steps must be in -8..-1 or 1..8");
        return;
    }
    /* Two samples per step so an isolated detent passes the firmware's
     * start-of-motion filter and produces an update. */
    samples = 2 * abs(steps);
    if (samples > ARRAY_SIZE(s->ots.queue) - s->ots.count) {
        error_setg(errp, "optical crown queue is full");
        return;
    }
    for (unsigned i = 0; i < samples; i++) {
        unsigned tail = (s->ots.head + s->ots.count) % ARRAY_SIZE(s->ots.queue);
        s->ots.queue[tail] = steps > 0 ? 1 : -1;
        s->ots.count++;
    }
    if (!s->ots.sample && !timer_pending(s->ots.timer)) {
        timer_mod(s->ots.timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }
}

static void best1502p_q65_buttons_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;

    s->power_key_down = s->gpio_key_down = false;
    miband_gpio_set_input(&s->gpio, BEST1502P_CROWN_BUTTON_PIN, true);
    best1502p_ispi_power_key_reset(&s->ispi_state);
}

static void best1502p_touch_irq(void *opaque, bool asserted)
{
    Best1502pMachineState *s = opaque;
    miband_gpio_set_input(&s->gpio, s->touch_irq_pin, !asserted);
    if (asserted) {
        miband_gpio_raise_edge(&s->gpio, s->touch_irq_pin);
    }
}

static void best1502p_nand_init(Best1502pMachineState *s, MemoryRegion *sysmem)
{
    if (!s->resource_image) {
        return;
    }
    /* Experimental external NAND binding: geometry and identity are supplied
     * by the board launch profile, never inferred from the resource file. */
    if (!s->nand_id || s->nand_id > 0xffffff ||
        s->nand_page_size != 2048 || s->nand_spare_size > 128 ||
        !s->nand_pages_per_block ||
        (s->nand_pages_per_block & (s->nand_pages_per_block - 1)) ||
        !s->nand_page_count || s->nand_page_count > 0x1000000 ||
        s->nand_page_count % s->nand_pages_per_block) {
        error_report("resource-image requires qualified 2KiB NAND geometry and JEDEC ID");
        exit(1);
    }
    GError *err = NULL;
    s->resource_map = g_mapped_file_new(s->resource_image, false, &err);
    if (!s->resource_map) {
        error_report("cannot map resource image: %s", err->message);
        g_error_free(err);
        exit(1);
    }
    size_t length = g_mapped_file_get_length(s->resource_map);
    const uint8_t *image = (const uint8_t *)g_mapped_file_get_contents(s->resource_map);
    if (length < 16 || (s->yaffs_inband ? length % s->nand_page_size != 0 :
                        memcmp(image, "-rom1fs-", 8) != 0) ||
        length > (uint64_t)s->nand_page_size * s->nand_page_count) {
        error_report("resource-image must match the configured filesystem and fit the NAND");
        exit(1);
    }
    MiBandNandGeometry geometry = {
        .page_size = s->nand_page_size, .spare_size = s->nand_spare_size,
        .pages_per_block = s->nand_pages_per_block,
        .page_count = s->nand_page_count,
        .jedec_id = {s->nand_id >> 16, s->nand_id >> 8, s->nand_id},
    };
    s->nand = miband_nand_new(&geometry);
    miband_nand_set_resource(s->nand, image, length, 0, false);
    memory_region_init_ram(&s->nand_cache, NULL, "best1502p.nand-cache",
                           0x10000, &error_fatal);
    memory_region_add_subregion(sysmem, 0x30000000, &s->nand_cache);
    memory_region_init_alias(&s->nand_cache_c, NULL, "best1502p.nand-cache-c",
                             &s->nand_cache, 0, 0x10000);
    memory_region_add_subregion(sysmem, 0x34000000, &s->nand_cache_c);
    miband_flash_init(&s->nand_ctrl[1], miband_nand_endpoint(s->nand),
                       memory_region_get_ram_ptr(&s->nand_cache), 0x10000);
    /* reference native bread trace: GPDMA ch0, FIFO 0x40500008 -> SRAM,
     * control 0x88089200 (512 words). Keep this opt-in with the NAND. */
    miband_dma_init(&s->nand_dma, &address_space_memory);
    miband_flash_connect_dma(&s->nand_ctrl[1], (MiBandFlashDmaCallbacks) {
        .opaque = &s->nand_dma,
        .read = miband_dma_flash_rx, .write = miband_dma_flash_tx,
    });
    s->nand_mmio_state = (Best1502pMmio) {.machine = s, .base = 0x40500000};
    memory_region_init_io(&s->nand_region, OBJECT(s), &best1502p_nand_ops,
                          &s->nand_mmio_state, "best1502p.nand-controller", 0x1000);
    memory_region_add_subregion_overlap(sysmem, 0x40500000, &s->nand_region, 2);
}

static char *best1502p_get_resource(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->resource_image);
}

static char *best1502p_get_flash_state(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->flash_state);
}

static void best1502p_set_flash_state(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    g_free(s->flash_state);
    s->flash_state = g_strdup(value);
}

static void best1502p_restore(void *opaque, unsigned type, unsigned address,
                              const uint8_t *data, unsigned size)
{
    Best1502pMachineState *s = opaque;
    if (type == MB_STORE_NOR) {
        /* Replay the seed and later NOR records into the shared flash backing.
         * All XIP/cached/noncached aliases and the SPI reader use this buffer.
         * The store validates record bounds before calling us. */
        assert(address <= BEST1502P_FLASH_SIZE &&
               size <= BEST1502P_FLASH_SIZE - address);
        memcpy((uint8_t *)memory_region_get_ram_ptr(&s->flash) + address,
               data, size);
        memory_region_set_dirty(&s->flash, address, size);
    } else if (type == MB_STORE_PAGE) {
        miband_nand_restore_page(s->nand, address, data, size);
    } else if (type == MB_STORE_ERASE) {
        miband_nand_restore_erase(s->nand, address);
    }
}

static void best1502p_nor_changed(void *opaque, uint32_t address, unsigned size)
{
    Best1502pMachineState *s = opaque;

    memory_region_set_dirty(&s->flash, address, size);
    miband_store_append(s->store, MB_STORE_NOR, address,
                        s->nor_state.backing + address, size);
}

static void best1502p_storage_shutdown(Notifier *notifier, void *data)
{
    Best1502pMachineState *s = container_of(notifier, Best1502pMachineState,
                                             storage_shutdown);
    ShutdownCause cause = *(ShutdownCause *)data;

    s->storage_commit_on_exit = shutdown_action != SHUTDOWN_ACTION_PAUSE &&
        (cause == SHUTDOWN_CAUSE_HOST_QMP_QUIT ||
         cause == SHUTDOWN_CAUSE_GUEST_SHUTDOWN ||
         cause == SHUTDOWN_CAUSE_GUEST_RESET);
}

static void best1502p_storage_exit(Notifier *notifier, void *data)
{
    Best1502pMachineState *s = container_of(notifier, Best1502pMachineState,
                                             storage_exit);

    /* QEMU's exit notifiers also run on fatal exit(). Only commit after an
     * orderly shutdown request has been processed by the main loop. */
    if (s->storage_commit_on_exit) {
        miband_store_close(s->store);
    }
}

static void best1502p_open_storage(Best1502pMachineState *s)
{
    if (!s->flash_state) {
        return;
    }
    if (!s->nand || !miband_nand_store_compatible(s->nand) ||
        s->nand_pages_per_block != 64) {
        error_report("reference persistent storage requires compatible external NAND");
        exit(EXIT_FAILURE);
    }
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    uint8_t digest[32];
    gsize length = sizeof(digest);
    char *image = NULL;
    gsize image_size = 0;
    if (!g_file_get_contents(MACHINE(s)->kernel_filename, &image, &image_size, NULL) ||
        image_size > BEST1502P_FLASH_SIZE - s->flash_offset) {
        error_report("cannot read AP seed for reference storage");
        exit(EXIT_FAILURE);
    }
    uint8_t *ap = g_malloc(BEST1502P_FLASH_SIZE);
    memset(ap, 0xff, BEST1502P_FLASH_SIZE);
    memcpy(ap + s->flash_offset, image, image_size);
    g_free(image);
    g_checksum_update(sum, (const guchar *)"best1502p-nand-v1", 16);
    g_checksum_update(sum, ap, BEST1502P_FLASH_SIZE);
    g_checksum_update(sum, (const guchar *)g_mapped_file_get_contents(s->resource_map),
                       g_mapped_file_get_length(s->resource_map));
    g_checksum_get_digest(sum, digest, &length);
    g_checksum_free(sum);
    s->store = miband_store_open_geometry(s->flash_state, digest, ap,
        BEST1502P_FLASH_SIZE, s->nand_page_size + s->nand_spare_size,
        s->nand_page_count, best1502p_restore, s);
    g_free(ap);
    miband_nand_set_store(s->nand, s->store);
    if (g_strcmp0(g_getenv("MIBAND_NAND_WRITEBACK"), "1") == 0) {
        miband_store_defer_nand(s->store);
        s->storage_shutdown.notify = best1502p_storage_shutdown;
        qemu_register_shutdown_notifier(&s->storage_shutdown);
        s->storage_exit.notify = best1502p_storage_exit;
        qemu_add_exit_notifier(&s->storage_exit);
    }
    best1502p_ispi_open_rtc(&s->ispi_state, s->flash_state, digest);
}

static char *best1502p_get_sensor_image(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->sensor_image);
}

static void best1502p_set_sensor_image(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    g_free(s->sensor_image);
    s->sensor_image = g_strdup(value);
}

static void best1502p_set_resource(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    g_free(s->resource_image);
    s->resource_image = g_strdup(value);
}

static void best1502p_charger_reset(void *opaque)
{
    miband_charger_reset(opaque);
}

static void best1502p_charger_environment(void *opaque, unsigned level,
                                         bool charging, bool cable_changed)
{
    best1502p_ispi_charger_input(&BEST1502P_MACHINE(opaque)->ispi_state, charging);
}

static void best1502p_charger_irq_reset(void *opaque)
{
    best1502p_ispi_charger_reset(&BEST1502P_MACHINE(opaque)->ispi_state);
}

static void best1502p_display_init(Best1502pMachineState *s, MemoryRegion *sysmem)
{
    if (!s->display_width && !s->display_height) {
        return;
    }
    if (!s->display_width || !s->display_height ||
        s->display_width > 1024 || s->display_height > 1024) {
        error_report("reference display dimensions must both be in 1..1024");
        exit(1);
    }
    s->display_bridge = miband_display_bridge_new(s->display_width,
                                                  s->display_height);
    if (s->panel_id > 0xffffff) {
        error_report("panel-id must fit the three DCS identity bytes");
        exit(1);
    }
    s->panel = miband_panel_new(s->panel_id, s->display_width, s->display_height);
    /* reference trace: GPIO bank2 bit1 (pin65), NVIC priority44/enable44.
     * The board pin is opt-in; use the guest's actual enable/mask/ACK. */
    miband_gpio_connect_irq(&s->gpio,
                            qdev_get_gpio_in(DEVICE(&s->armv7m), 44));
    miband_panel_connect_te(s->panel, s, best1502p_panel_te);
    miband_panel_connect_display(s->panel, s->display_bridge,
                                 miband_display_bridge_present);
    miband_lcdc_init(&s->lcdc, miband_panel_endpoint(s->panel), 24,
                     s->display_width, s->display_height,
                     memory_region_get_ram_ptr(&s->psram), BEST1502P_PSRAM_SIZE,
                     memory_region_get_ram_ptr(&s->ram), BEST1502P_RAM_SIZE);
    miband_lcdc_connect_irq(&s->lcdc,
                            qdev_get_gpio_in(DEVICE(&s->armv7m), 67));
    memory_region_init_io(&s->lcdc_region, OBJECT(s), &best1502p_lcdc_ops,
                          s, "best1502p.lcdc", 0x400);
    memory_region_add_subregion_overlap(sysmem, 0x40200000,
                                        &s->lcdc_region, 4);
    miband_gpu_init(&s->gpu,
                    memory_region_get_ram_ptr(&s->psram), BEST1502P_PSRAM_SIZE,
                    memory_region_get_ram_ptr(&s->ram), BEST1502P_RAM_SIZE,
                    false, true);
    if (s->best1502x) {
        miband_gpu_set_bus(&s->gpu, 0x40220000, 0x265, 0x2000, 0x413, 1,
                           NULL, NULL);
    }
    /* BEST1502P uses texels (gcFEATURE_VG_MATH_PRECISION_FIX). The X AP
     * submits normalized UVs, e.g. steps of 1/208 and 1/196 for a padded
     * 208 x 196 INDEX8 texture. */
    s->gpu.texture_texel_coordinates = !s->best1502x;
    miband_gpu_connect_irq(&s->gpu, qdev_get_gpio_in(DEVICE(&s->armv7m), 70));
    miband_gpu_connect_lcdc(&s->gpu, &s->lcdc, false);
    memory_region_init_io(&s->gpu_region, OBJECT(s), &best1502p_gpu_ops,
                          s, "best1502p.gpu", 0x1000);
    memory_region_add_subregion_overlap(sysmem, 0x40220000,
                                        &s->gpu_region, 4);
    /* The observed reference read/write packet and FIFO layouts match this DSI
     * transport. Panel state stays board-owned; its IRQ route is unqualified. */
    object_initialize_child(OBJECT(s), "dsi", &s->dsi, TYPE_BEST1700_DSI);
    Best1700DsiPanelEndpoint endpoint = {
        .opaque = s, .write = best1502p_dsi_panel_write,
        .read = best1502p_dsi_panel_read,
    };
    best1700_dsi_connect_panel(&s->dsi, &endpoint);
    sysbus_realize(SYS_BUS_DEVICE(&s->dsi), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, 0x40230000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->dsi), 0), 4);
    if (s->charger_model) {
        if (s->charger_i2c_bus >= MIBAND_I2C_COUNT ||
            !s->charger_probe_revision || s->charger_probe_revision > UINT8_MAX) {
            error_report("charger requires a valid I2C bus and probe revision");
            exit(1);
        }
        miband_charger_init(&s->charger, true, 75, false,
                            s->charger_probe_revision, s->charger_device_id);
        MiBandChargerSignals signals = {
            .opaque = s,
            .environment_changed = best1502p_charger_environment,
            .reset_irq = best1502p_charger_irq_reset,
        };
        miband_charger_connect(&s->charger, &signals);
        s->touch_i2c[s->charger_i2c_bus].charger = &s->charger;
        qemu_register_reset(best1502p_charger_reset, &s->charger);
    }
    if (s->touch_chip_id) {
        if (s->touch_chip_id > UINT16_MAX || s->touch_i2c_bus >= MIBAND_I2C_COUNT ||
            !s->touch_address || s->touch_address > 0x7f || s->touch_irq_pin >= 96) {
            error_report("reference touch requires explicit chip-id, I2C bus/address and GPIO pin");
            exit(1);
        }
        miband_zinitix_init(&s->touch, s->touch_chip_id, best1502p_touch_irq, s);
        if (s->touch_sleep_gesture > 1) {
            error_report("touch-sleep-gesture must be 0 (AF protocol) or 1 (command5 double tap)");
            exit(1);
        }
        s->touch.sleep_gesture = s->touch_sleep_gesture;
        if (s->q65_buttons) {
            /* Q65 firmware pulses the active-low touch reset on resume. */
            miband_gpio_connect_output(&s->gpio, BEST1502P_Q65_TOUCH_RESET_PIN,
                                       miband_zinitix_reset_line, &s->touch);
        }
        miband_gpio_set_input(&s->gpio, s->touch_irq_pin, true);
        s->touch_i2c[s->touch_i2c_bus].endpoint =
            miband_zinitix_endpoint(&s->touch, s->touch_address);
        miband_touch_input_init(&s->touch_input, miband_zinitix_report, &s->touch,
                                s->display_width, s->display_height, NULL);
        s->touch_input.report_clocked = miband_zinitix_report_clocked;
    }
}

/* Unmodelled-register tracing is capped (default 4096 accesses); a
 * diagnostic run may raise it with BEST1502P_MMIO_TRACE_LIMIT. */
static uint32_t best1502p_mmio_trace_limit(void)
{
    static uint32_t limit;

    if (!limit) {
        const char *value = getenv("BEST1502P_MMIO_TRACE_LIMIT");
        limit = value ? (uint32_t)strtoul(value, NULL, 0) : 4096;
        if (!limit) {
            limit = 4096;
        }
    }
    return limit;
}

static uint64_t best1502p_mmio_read(void *opaque, hwaddr offset,
                                    unsigned size)
{
    Best1502pMmio *mmio = opaque;
    uint32_t index = offset >> 2;
    uint32_t value = index < ARRAY_SIZE(mmio->words) ? mmio->words[index] : 0;
    uint64_t gpio_value;

    if (mmio->machine->media.ram && mmio->base + offset == 0x40000098 && size == 4) {
        return mmio->machine->media.pending;
    }
    if (mmio->machine->bt_enabled &&
        (miband_bt_mailbox_read(&mmio->machine->bt, mmio->base + offset,
                               size, &gpio_value) ||
         miband_bt_read(&mmio->machine->bt, mmio->base + offset,
                        size, &gpio_value))) {
        return gpio_value;
    }

    if (mmio->machine->p65_media && size == 4 &&
        mmio->base == BEST1502P_MMIO_BASE) {
        uint32_t pending = best1700_hifi4_pending(mmio->machine->p65_media);
        switch (offset) {
        case 0x98: case 0x9c:
            return (value & ~0x22u) | ((pending >> 5) & 2u) |
                   ((pending >> 4) & 0x20u);
        case 0xb8: case 0xbc:
            return (value & ~0x22u) | ((pending & (1u << 3)) << 2) | ((pending & 1u) << 1);
        }
    }
    if (mmio->machine->p65_spi_crown &&
        miband_spi_read(mmio->machine->crown_spi, mmio->base + offset,
                        size, &gpio_value)) {
        return gpio_value;
    }
    if (miband_i2c_read(mmio->machine->touch_i2c, mmio->base + offset,
                        size, &gpio_value)) {
        return gpio_value;
    }
    if (mmio->machine->nand &&
        miband_dma_read(&mmio->machine->nand_dma, mmio->base + offset,
                        size, &gpio_value)) {
        return gpio_value;
    }
    if (mmio->machine->nand && mmio->base + offset >= 0x40500000 &&
        mmio->base + offset < 0x40501000 &&
        miband_flash_read(mmio->machine->nand_ctrl, mmio->base + offset,
                          mmio->base + offset == 0x40500010 ? 4 : size, &gpio_value)) {
        /* The X variant extracts TX free slots from STATUS[12:8]. */
        if (mmio->machine->best1502x && mmio->base + offset == 0x4050000c) {
            return (gpio_value & 0xff) | ((gpio_value >> 1) & 0x1f00);
        }
        return gpio_value;
    }

    if (mmio->machine->o65_crown && size == 4 &&
        mmio->base + offset == O65_KEY_LEVEL) {
        return (value & ~(1u << 31)) |
               (mmio->machine->o65_ots.down ? 1u << 31 : 0);
    }
    if (mmio->machine->q65_buttons && size == 4 &&
        mmio->base + offset == BEST1502P_POWER_KEY_LEVEL) {
        return (value & ~(1u << 31)) |
               (mmio->machine->power_key_down ? 1u << 31 : 0);
    }

    if (mmio->machine->display_width &&
        miband_gpio_read(&mmio->machine->gpio, mmio->base + offset,
                         size, &gpio_value)) {
        return gpio_value;
    }

    if (size != 4 || (offset & 3)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid MMIO read offset=%08" HWADDR_PRIx
                      " size=%u\n", offset, size);
        return 0;
    }
    if (mmio->traces++ < best1502p_mmio_trace_limit()) {
        uint32_t pc = current_cpu ? CPU_GET_CLASS(current_cpu)->get_pc(current_cpu) : 0;
        qemu_log_mask(LOG_UNIMP,
                      "best1502p MMIO read %08" HWADDR_PRIx
                      " -> %08x pc=%08x\n", mmio->base + offset, value,
                      pc);
    }
    return value;
}

static void best1502p_mmio_write(void *opaque, hwaddr offset,
                                 uint64_t value, unsigned size)
{
    Best1502pMmio *mmio = opaque;
    uint32_t index = offset >> 2;

    if (mmio->machine->media.ram && size == 4) {
        best1502x_media_write(&mmio->machine->media, mmio->base + offset, value);
    }
    if (mmio->machine->bt_enabled &&
        (miband_bt_mailbox_write(&mmio->machine->bt, mmio->base + offset,
                                size, value) ||
         miband_bt_write(&mmio->machine->bt, mmio->base + offset,
                         size, value))) {
        return;
    }

    if (mmio->machine->p65_media && size == 4 &&
        mmio->base == BEST1502P_MMIO_BASE) {
        Best1700Hifi4Endpoint *peer = mmio->machine->p65_media;
        switch (offset) {
        case 0xb8:
            if (value & 0x20u) {
                best1700_hifi4_start(peer, 0);
                best1700_hifi4_set(peer, 1u << 3);
            }
            if (value & 2u) {
                best1700_hifi4_set(peer, 1u << 0);
            }
            value &= ~0x22u;
            break;
        case 0xbc:
            best1700_hifi4_clear(peer, ((value & 0x20u) ? 1u << 3 : 0) |
                                      ((value & 2u) ? 1u << 0 : 0));
            value &= ~0x22u;
            break;
        case 0x98:
            best1700_hifi4_set(peer, ((value & 0x20u) << 4) |
                                        ((value & 2u) << 5));
            value &= ~0x22u;
            break;
        case 0x9c:
            best1700_hifi4_clear(peer, ((value & 0x20u) << 4) |
                                        ((value & 2u) << 5));
            value &= ~0x22u;
            break;
        }
    }
    if (mmio->machine->p65_spi_crown &&
        miband_spi_write(mmio->machine->crown_spi, mmio->base + offset,
                         size, value)) {
        return;
    }
    if (miband_i2c_write(mmio->machine->touch_i2c, mmio->base + offset,
                         size, value)) {
        return;
    }
    if (mmio->machine->nand &&
        miband_dma_write(&mmio->machine->nand_dma, mmio->base + offset,
                         size, value)) {
        return;
    }
    if (mmio->machine->nand && mmio->base + offset >= 0x40500000 &&
        mmio->base + offset < 0x40501000 &&
        size <= 4) {
        bool handled = miband_flash_write(mmio->machine->nand_ctrl,
                                          mmio->base + offset, size, value);
        if (handled || (mmio->base + offset == 0x40500008 && size < 4)) {
            return;
        }
    }

    if (mmio->machine->display_width &&
        miband_gpio_write(&mmio->machine->gpio, mmio->base + offset,
                          size, value)) {
        return;
    }

    if (size != 4 || (offset & 3)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid MMIO write offset=%08" HWADDR_PRIx
                      " size=%u value=%08" PRIx64 "\n", offset, size, value);
        return;
    }
    if (index < ARRAY_SIZE(mmio->words)) {
        mmio->words[index] = value;
    }
    if (mmio->traces++ < best1502p_mmio_trace_limit()) {
        uint32_t pc = current_cpu ? CPU_GET_CLASS(current_cpu)->get_pc(current_cpu) : 0;
        qemu_log_mask(LOG_UNIMP,
                      "best1502p MMIO write %08" HWADDR_PRIx " <- %08" PRIx64
                      " pc=%08x\n", mmio->base + offset, value, pc);
    }
}

static const MemoryRegionOps best1502p_mmio_ops = {
    .read = best1502p_mmio_read,
    .write = best1502p_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps best1502p_nand_ops = {
    .read = best1502p_mmio_read,
    .write = best1502p_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t best1502p_ispi_mmio_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    Best1502pIspi *ispi = opaque;
    uint64_t value = 0;

    if (!best1502p_ispi_read(ispi, offset, size, &value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid ISPI read offset=%08" HWADDR_PRIx
                      " size=%u\n", offset, size);
    }
    return value;
}

static void best1502p_ispi_mmio_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    Best1502pIspi *ispi = opaque;

    if (!best1502p_ispi_write(ispi, offset, size, value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid ISPI write offset=%08" HWADDR_PRIx
                      " size=%u value=%08" PRIx64 "\n", offset, size,
                      value);
    }
}

static const MemoryRegionOps best1502p_ispi_ops = {
    .read = best1502p_ispi_mmio_read,
    .write = best1502p_ispi_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t best1502p_spi_mmio_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    Best1502pSpi *spi = opaque;
    uint64_t value = 0;

    if (!best1502p_spi_read(spi, offset, size, &value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid SPI read offset=%08" HWADDR_PRIx
                      " size=%u\n", offset, size);
    }
    return value;
}

static void best1502p_spi_mmio_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    Best1502pSpi *spi = opaque;

    if (!best1502p_spi_write(spi, offset, size, value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid SPI write offset=%08" HWADDR_PRIx
                      " size=%u value=%08" PRIx64 "\n", offset, size,
                      value);
    }
}

static const MemoryRegionOps best1502p_spi_ops = {
    .read = best1502p_spi_mmio_read,
    .write = best1502p_spi_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t best1502p_psram_mmio_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    Best1502pPsram *psram = opaque;
    uint64_t value = 0;

    if (!best1502p_psram_read(psram, offset, size, &value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid PSRAM read offset=%08" HWADDR_PRIx
                      " size=%u\n", offset, size);
    }
    return value;
}

static void best1502p_psram_mmio_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    Best1502pPsram *psram = opaque;

    if (!best1502p_psram_write(psram, offset, size, value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid PSRAM write offset=%08" HWADDR_PRIx
                      " size=%u value=%08" PRIx64 "\n", offset, size,
                      value);
    }
}

static const MemoryRegionOps best1502p_psram_ops = {
    .read = best1502p_psram_mmio_read,
    .write = best1502p_psram_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t best1502p_memsc_mmio_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    Best1502pMemsc *memsc = opaque;
    uint64_t value = 0;

    if (!best1502p_memsc_read(memsc, offset, size, &value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid MEMSC read offset=%08" HWADDR_PRIx
                      " size=%u\n", offset, size);
    }
    return value;
}

static void best1502p_memsc_mmio_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    Best1502pMemsc *memsc = opaque;

    if (!best1502p_memsc_write(memsc, offset, size, value)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1502p invalid MEMSC write offset=%08" HWADDR_PRIx
                      " size=%u value=%08" PRIx64 "\n", offset, size,
                      value);
    }
}

static const MemoryRegionOps best1502p_memsc_ops = {
    .read = best1502p_memsc_mmio_read,
    .write = best1502p_memsc_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void best1502p_get_gpadc_input(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    unsigned channel = (uintptr_t)opaque;
    visit_type_uint32(v, name, &BEST1502P_MACHINE(obj)->gpadc_input[channel], errp);
}

static void best1502p_set_gpadc_input(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    unsigned channel = (uintptr_t)opaque;
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value > UINT16_MAX && value != UINT32_MAX) {
        error_setg(errp, "%s must be 0..65535 or 4294967295 (disconnected)", name);
        return;
    }
    if (s->initialized) {
        best1502p_ispi_set_adc_input(&s->ispi_state, channel, value);
    }
    s->gpadc_input[channel] = value;
}

static void best1502p_get_charger_device_id(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    visit_type_uint32(v, name, &BEST1502P_MACHINE(obj)->charger_device_id, errp);
}

static void best1502p_set_charger_device_id(Object *obj, Visitor *v,
                                           const char *name, void *opaque,
                                           Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (s->initialized) {
        error_setg(errp, "charger-device-id is startup-only");
        return;
    }
    if (value > UINT8_MAX) {
        error_setg(errp, "charger-device-id must fit in one byte");
        return;
    }
    s->charger_device_id = value;
}

static void best1502p_get_vector(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint32_t value = !strcmp(name, "boot-sp") ? s->boot_sp : s->boot_pc;
    visit_type_uint32(v, name, &value, errp);
}

static void best1502p_set_vector(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint32_t value;
    bool stack = !strcmp(name, "boot-sp");

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (stack) {
        if ((value & 7) || value < BEST1502P_RAM_BASE ||
            value > BEST1502P_RAM_BASE + BEST1502P_RAM_SIZE) {
            error_setg(errp, "boot-sp must be aligned inside best1502p AP RAM");
            return;
        }
        s->boot_sp = value;
    } else {
        uint32_t pc = value & ~1u;
        if (!(value & 1) ||
            !((pc >= BEST1502P_XIP_BASE && pc < BEST1502P_XIP_BASE + BEST1502P_FLASH_SIZE) ||
              (pc >= BEST1502P_NC_BASE && pc < BEST1502P_NC_BASE + BEST1502P_FLASH_SIZE) ||
              (pc >= BEST1502P_C_BASE && pc < BEST1502P_C_BASE + BEST1502P_FLASH_SIZE))) {
            error_setg(errp, "boot-pc must be a Thumb address in best1502p XIP");
            return;
        }
        s->boot_pc = value;
    }
}

static void best1502p_get_flash_offset(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    visit_type_uint32(v, name, &BEST1502P_MACHINE(obj)->flash_offset, errp);
}

static void best1502p_set_flash_offset(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value >= BEST1502P_FLASH_SIZE || value & 0xfff) {
        error_setg(errp, "flash-offset must be a 4 KiB aligned AP offset");
        return;
    }
    s->flash_offset = value;
}

static void best1502p_get_charger_state(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    int64_t level = s->charger.level;
    bool charging = s->charger.charging;
    bool level_adjustable = s->best1502x && s->o65_virtual_gauge;

    if (!s->initialized || !s->charger_model) {
        error_setg(errp, "charger model is unavailable");
        return;
    }
    if (!visit_start_struct(v, name, NULL, 0, errp)) {
        return;
    }
    if (visit_type_int(v, "level", &level, errp) &&
        visit_type_bool(v, "charging", &charging, errp) &&
        visit_type_bool(v, "level-adjustable", &level_adjustable, errp)) {
        visit_check_struct(v, errp);
    }
    visit_end_struct(v, NULL);
}

static void best1502p_set_charger_state(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    int64_t level;
    bool charging;
    bool valid;

    if (!s->initialized || !s->charger_model) {
        error_setg(errp, "charger model is unavailable");
        return;
    }
    if (!visit_start_struct(v, name, NULL, 0, errp)) {
        return;
    }
    valid = visit_type_int(v, "level", &level, errp) &&
            visit_type_bool(v, "charging", &charging, errp) &&
            visit_check_struct(v, errp);
    visit_end_struct(v, NULL);
    if (!valid) {
        return;
    }
    if (level < 0 || level > 100) {
        error_setg(errp, "charger level must be an integer between 0 and 100");
        return;
    }
    if (level != s->charger.level &&
        !(s->best1502x && s->o65_virtual_gauge)) {
        error_setg(errp, "battery percentage is unavailable: the guest fuel gauge is not connected to a modeled ADC source");
        return;
    }
    miband_charger_apply(&s->charger, level, charging);
}

static char *best1502p_get_firmware(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->firmware_profile);
}

static char *best1502p_get_media_chardev(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->media_chardev);
}

static void best1502p_set_media_chardev(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "media-chardev is startup-only");
        return;
    }
    g_free(s->media_chardev);
    s->media_chardev = g_strdup(value);
}

static char *best1502p_get_netdev(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->netdev);
}

static void best1502p_set_netdev(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "netdev is startup-only");
        return;
    }
    g_free(s->netdev);
    s->netdev = g_strdup(value);
}

static char *best1502p_get_bt_backend(Object *obj, Error **errp)
{
    /* Session credentials are startup-only; never return them through QOM. */
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    return g_strdup(!s->bt_enabled ? "disabled" :
                    s->bt.host_requested ? "physical" : "synthetic");
}

static void best1502p_bt_exit(Notifier *notifier, void *data)
{
    Best1502pMachineState *s = container_of(notifier, Best1502pMachineState, bt_exit);
    miband_bt_shutdown(&s->bt);
}

static void best1502p_bt_init(Best1502pMachineState *s, const char *backend)
{
    DeviceState *armv7m = DEVICE(&s->armv7m);

    /* BEST1502P retains the BES1503 intersys register/descriptor ABI;
     * reference best1503.c wires TX32/33 and RX34/35 for both SoCs.
     * Its extra SRAM banks extend the valid descriptor range to 2 MiB. */
    miband_bt_init(&s->bt, &address_space_memory,
                   memory_region_get_ram_ptr(&s->bt_ram));
    s->bt.ap_ram_end = BEST1502P_RAM_BASE + BEST1502P_RAM_SIZE;
    s->bt.control_channel_one = true;
    s->bt.fc32_status_only = s->bt_fc32_status_only;
    miband_bt_set_synthetic_peer_passive(&s->bt, true);
    for (unsigned ch = 0; ch < 2; ch++) {
        miband_bt_connect_tx_irq(&s->bt, ch,
            qdev_get_gpio_in(armv7m, 32 + ch));
        miband_bt_connect_rx_irq(&s->bt, ch,
            qdev_get_gpio_in(armv7m, 34 + ch));
    }
    miband_bt_set_backend(&s->bt, backend);
}

static void best1502p_bt_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;
    if (!s->bt_initial_reset_seen) {
        s->bt_initial_reset_seen = true;
        return;
    }
    if (!s->bt.host_requested) {
        for (unsigned ch = 0; ch < 2; ch++) {
            qemu_set_irq(s->bt.tx_done[ch], 0);
            qemu_set_irq(s->bt.rx_data[ch], 0);
        }
        /* The local peer has no external session to preserve. Drop its
         * timers, connection and mailbox state before rebuilding it. */
        miband_bt_shutdown(&s->bt);
        best1502p_bt_init(s, "synthetic");
        return;
    }
    /* A controller/session belongs to one launch. Never let the guest reuse
     * live connections and stale mailbox state after resetting its host. */
    vm_stop(RUN_STATE_SHUTDOWN);
    miband_bt_shutdown(&s->bt);
    error_report("best1502p: reset invalidated HCI session; restart the instance");
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void best1502p_set_bt_backend(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "bt-backend is startup-only");
        return;
    }
    g_free(s->bt_backend);
    s->bt_backend = g_strdup(value);
}

static char *best1502p_get_bt_synthetic_pop_ap_packet(Object *obj,
                                                       Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint8_t packet[MIBAND_BT_PACKET_MAX];
    unsigned channel = 0;
    unsigned length = miband_bt_pop_synthetic_ap_packet(&s->bt, packet,
                                                         sizeof(packet),
                                                         &channel);
    char *text = g_malloc(3 + length * 2);

    g_snprintf(text, 3, "%u:", channel);
    for (unsigned i = 0; i < length; i++) {
        g_snprintf(text + 2 + i * 2, 3, "%02x", packet[i]);
    }
    text[2 + length * 2] = '\0';
    return text;
}

static int best1502p_hex_digit(char c);

static int best1502p_hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void best1502p_set_bt_synthetic_inject(Object *obj, const char *value,
                                                Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    uint8_t packet[MIBAND_BT_PACKET_MAX];
    unsigned digits = 0, length = 0, channel = 0;
    int high = -1;
    const char *hex = value ? value : "";

    if (!s->bt.as) {
        error_setg(errp, "synthetic peer injection requires an initialized BT controller");
        return;
    }
    if (hex[0] && hex[0] >= '0' && hex[0] <= '1' && hex[1] == ':') {
        channel = (unsigned)(hex[0] - '0');
        hex += 2;
    }
    for (const char *p = hex; *p; p++) {
        int digit = best1502p_hex_digit(*p);
        if (digit < 0) {
            if (g_ascii_isspace(*p) || *p == ':' || *p == '-') continue;
            error_setg(errp, "bt-synthetic-inject must be hexadecimal HCI bytes");
            return;
        }
        if (++digits > sizeof(packet) * 2) {
            error_setg(errp, "bt-synthetic-inject packet is too large");
            return;
        }
        if (high < 0) high = digit;
        else {
            packet[length++] = (uint8_t)((high << 4) | digit);
            high = -1;
        }
    }
    if (!digits || high >= 0 ||
        !miband_bt_inject_hci(&s->bt, channel, packet, length)) {
        error_setg(errp, "bt-synthetic-inject packet could not be queued");
    }
}

static void best1502p_set_firmware(Object *obj, const char *value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "firmware-profile is startup-only"); return;
    }
    g_free(s->firmware_profile);
    s->firmware_profile = g_strdup(value);
}

static bool best1502p_get_best1502x(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->best1502x;
}

static void best1502p_set_best1502x(Object *obj, bool enabled, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "best1502x is startup-only");
        return;
    }
    s->best1502x = enabled;
}

static bool best1502p_get_yaffs_inband(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->yaffs_inband;
}

static void best1502p_set_yaffs_inband(Object *obj, bool enabled, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "yaffs-inband is startup-only");
        return;
    }
    s->yaffs_inband = enabled;
}

static bool best1502p_get_panel_sleeping(Object *obj, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (!s->panel) {
        error_setg(errp, "display panel is not initialized");
        return false;
    }
    MiBandPanelEndpoint panel = miband_panel_endpoint(s->panel);
    return panel.status(panel.opaque).sleeping;
}

static bool best1502p_get_skip_binding(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->diag_skip_binding;
}

static void best1502p_set_skip_binding(Object *obj, bool value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "diag-skip-binding is startup-only"); return;
    }
    s->diag_skip_binding = value;
}

/* Studio feeds the selected capacity through O65's soft gauge callback. */
static bool best1502p_get_virtual_gauge(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->o65_virtual_gauge;
}

static void best1502p_set_virtual_gauge(Object *obj, bool value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "o65-virtual-gauge is startup-only");
        return;
    }
    s->o65_virtual_gauge = value;
}

static bool best1502p_get_crown(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->o65_crown;
}

static void best1502p_set_crown(Object *obj, bool value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "o65-crown is startup-only");
        return;
    }
    s->o65_crown = value;
}

static bool best1502p_get_charger_model(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->charger_model;
}

static void best1502p_set_charger_model(Object *obj, bool value, Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->initialized) {
        error_setg(errp, "charger-model is startup-only");
        return;
    }
    s->charger_model = value;
}

static void best1502p_media_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;
    best1700_hifi4_reset(s->p65_media);
}

static char *best1502p_get_media_status(Object *obj, Error **errp)
{
    return best1700_hifi4_status_json(BEST1502P_MACHINE(obj)->p65_media);
}

static char *best1502p_get_p65_media_chardev(Object *obj, Error **errp)
{
    return g_strdup(BEST1502P_MACHINE(obj)->p65_media_chardev);
}

static void best1502p_set_p65_media_chardev(Object *obj, const char *value,
                                      Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    if (s->p65_media || phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "p65-media-chardev is startup-only");
        return;
    }
    g_free(s->p65_media_chardev);
    s->p65_media_chardev = g_strdup(value);
}

static bool best1502p_get_motion_mailbox(Object *obj, Error **errp)
{
    return BEST1502P_MACHINE(obj)->motion_mailbox;
}

static void best1502p_set_motion_mailbox(Object *obj, bool enabled,
                                        Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);

    if (s->initialized) {
        error_setg(errp, "motion-mailbox is startup-only");
        return;
    }
    s->motion_mailbox = enabled;
}

static void best1502p_set_imu_motion(Object *obj, const char *value,
                                     Error **errp)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    int32_t axes[6];
    uint8_t available;

    if (!s->motion_mailbox) {
        error_setg(errp, "Motion mailbox is disabled");
        return;
    }
    if (miband_motion_parse(value, &available, axes, errp)) {
        s->motion_available = available;
        memcpy(s->motion_axes, axes, sizeof(axes));
        s->motion_sequence++;
    }
}

static uint64_t best1502p_motion_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1502pMachineState *s = opaque;

    switch (addr) {
    case 0x00:
        return BEST1502P_MOTION_ABI;
    case 0x04:
        return s->motion_sequence;
    case 0x08:
        return s->motion_available;
    default:
        if (addr >= 0x0c && addr < 0x0c + sizeof(s->motion_axes)) {
            return (uint32_t)s->motion_axes[(addr - 0x0c) / 4];
        }
        return 0;
    }
}

static void best1502p_motion_write(void *opaque, hwaddr addr,
                                    uint64_t value, unsigned size)
{
    /* Input is driven by the host, and the guest cannot change the frame. */
}

static const MemoryRegionOps best1502p_motion_ops = {
    .read = best1502p_motion_read,
    .write = best1502p_motion_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void best1502p_motion_reset(void *opaque)
{
    Best1502pMachineState *s = opaque;

    s->motion_available = 0;
    memset(s->motion_axes, 0, sizeof(s->motion_axes));
    s->motion_sequence++;
}

static void best1502p_init(MachineState *machine)
{
    bes_runtime_config_lock();
    Best1502pMachineState *s = BEST1502P_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *armv7m;
    const uint32_t vectors[] = { s->boot_sp, s->boot_pc };
    uint32_t code_base = BEST1502P_XIP_BASE + s->flash_offset;

    if (!machine->kernel_filename) {
        error_report("miband-best1502p requires -kernel vela_ap.bin");
        exit(EXIT_FAILURE);
    }
    if ((s->boot_pc & ~1u) < code_base ||
        (s->boot_pc & ~1u) >= BEST1502P_XIP_BASE + BEST1502P_FLASH_SIZE) {
        error_setg(&error_fatal, "boot-pc must lie in selected best1502p XIP");
        return;
    }

    /* reference's early loader patches the exception table at +0x40.  Keep this
     * bootstrap page writable; the supplied SP/PC are the initial reset
     * values and are not a replacement for the firmware's own vector setup. */
    memory_region_init_ram(&s->vectors, NULL, "best1502p.vectors",
                           0x1000, &error_fatal);
    memory_region_add_subregion(sysmem, 0, &s->vectors);
    memcpy(memory_region_get_ram_ptr(&s->vectors), vectors, sizeof(vectors));

    memory_region_init_rom(&s->flash, NULL, "best1502p.ap-xip",
                           BEST1502P_FLASH_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_XIP_BASE, &s->flash);
    memset(memory_region_get_ram_ptr(&s->flash), 0xff, BEST1502P_FLASH_SIZE);
    memory_region_init_alias(&s->flash_nc, NULL, "best1502p.ap-nc",
                             &s->flash, 0, BEST1502P_FLASH_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_NC_BASE, &s->flash_nc);
    memory_region_init_alias(&s->flash_c, NULL, "best1502p.ap-cached",
                             &s->flash, 0, BEST1502P_FLASH_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_C_BASE, &s->flash_c);

    memory_region_init_ram(&s->ram, NULL, "best1502p.ap-ram",
                           BEST1502P_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_RAM_BASE, &s->ram);
    if (s->sensor_image && *s->sensor_image) {
        /* With a sensor hub present the AP maps its RAM after AP RAM
         * (hal_cmu_sens_ram_cfg) and stages the hub boot data there. */
        memory_region_init_ram(&s->sens_ram, NULL, "best1502p.sens-ram",
                               0x00200000u, &error_fatal);
        memory_region_add_subregion(sysmem, BEST1502P_RAM_BASE + BEST1502P_RAM_SIZE,
                                    &s->sens_ram);
    }
    memory_region_init_alias(&s->ramx, NULL, "best1502p.ap-ramx",
                             &s->ram, 0, BEST1502P_RAM_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_RAMX_BASE, &s->ramx);
    memory_region_init_ram(&s->psram, NULL, "best1502p.ap-psram",
                           BEST1502P_PSRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_PSRAM_BASE, &s->psram);
    memory_region_init_alias(&s->psram_nc, NULL, "best1502p.ap-psram-nc",
                             &s->psram, 0, BEST1502P_PSRAM_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_PSRAM_NC_BASE, &s->psram_nc);
    memory_region_init_alias(&s->psram_c, NULL, "best1502p.ap-psram-c",
                             &s->psram, 0, BEST1502P_PSRAM_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_PSRAM_C_BASE, &s->psram_c);
    memory_region_init_alias(&s->psram_x, NULL, "best1502p.ap-psram-x",
                             &s->psram, 0, BEST1502P_PSRAM_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_PSRAM_X_BASE, &s->psram_x);

    /* The AP firmware shares a small Bluetooth controller RAM aperture at
     * 0xc0000000.  reference reaches it through the same address used by the
     * BEST1503 board model; leave the contents in a distinct RAM region so
     * AP/BT hand-off data survives normal guest accesses. */
    memory_region_init_ram(&s->bt_ram, NULL, "best1502p.bt-ram",
                           BEST1502P_BT_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_BT_RAM_BASE, &s->bt_ram);

    /* The Bluetooth controller has a separate 2 MiB RAM aperture.  The
     * firmware copies its controller image here before bringing up RPTUN;
     * keep it independent from the AP-visible BT exchange RAM. */
    memory_region_init_ram(&s->btc_ram, NULL, "best1502p.btc-ram",
                           BEST1502P_BTC_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_BTC_RAM_BASE, &s->btc_ram);

    /* The controller publishes its crash/register snapshot through this
     * small shared window during startup. */
    memory_region_init_ram(&s->bt_cpudump, NULL, "best1502p.bt-cpudump",
                           BEST1502P_BT_CPUDUMP_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_BT_CPUDUMP_BASE, &s->bt_cpudump);

    /* Keep the controller register aperture observable while its detailed
     * BT IP model is brought up from SDK evidence. */
    s->bt_regs_state = (Best1502pMmio) { .machine = s,
                                         .base = BEST1502P_BT_REG_BASE };
    memory_region_init_io(&s->bt_regs, NULL, &best1502p_mmio_ops,
                          &s->bt_regs_state, "best1502p.bt-registers",
                          BEST1502P_BT_REG_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_BT_REG_BASE, &s->bt_regs);

    memory_region_init_ram(&s->bt_exchange, NULL, "best1502p.bt-exchange",
                           BEST1502P_BT_EXCH_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, BEST1502P_BT_EXCH_BASE, &s->bt_exchange);

    s->bt_digital_state = (Best1502pMmio) { .machine = s,
                                             .base = BEST1502P_BT_DIGITAL_BASE };
    memory_region_init_io(&s->bt_digital, NULL, &best1502p_mmio_ops,
                          &s->bt_digital_state, "best1502p.bt-digital",
                          BEST1502P_BT_REG_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_BT_DIGITAL_BASE, &s->bt_digital);

    s->bt_cmu_state = (Best1502pMmio) { .machine = s,
                                        .base = BEST1502P_BT_CMU_BASE };
    memory_region_init_io(&s->bt_cmu, NULL, &best1502p_mmio_ops,
                          &s->bt_cmu_state, "best1502p.bt-cmu",
                          BEST1502P_BT_REG_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_BT_CMU_BASE, &s->bt_cmu);

    s->bt_rf_state = (Best1502pMmio) { .machine = s,
                                       .base = BEST1502P_BT_RF_BASE };
    memory_region_init_io(&s->bt_rf, NULL, &best1502p_mmio_ops,
                          &s->bt_rf_state, "best1502p.bt-rf",
                          BEST1502P_BT_REG_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_BT_RF_BASE, &s->bt_rf);

    best1502p_psram_init(&s->psram_ctrl_state,
                         BEST1502P_PSRAM_CTRL_BASE,
                         memory_region_get_ram_ptr(&s->psram),
                         BEST1502P_PSRAM_SIZE);
    memory_region_init_io(&s->psram_ctrl, NULL, &best1502p_psram_ops,
                          &s->psram_ctrl_state, "best1502p.psram-controller",
                          BEST1502P_PSRAM_CTRL_SIZE);
    memory_region_add_subregion_overlap(sysmem, BEST1502P_PSRAM_CTRL_BASE,
                                        &s->psram_ctrl, 3);

    best1502p_memsc_init(&s->aon_memsc_state, BEST1502P_AON_MEMSC_BASE, 0);
    memory_region_init_io(&s->aon_memsc, NULL, &best1502p_memsc_ops,
                          &s->aon_memsc_state, "best1502p.aon-memsc",
                          BEST1502P_MEMSC_COUNT * sizeof(uint32_t));
    memory_region_add_subregion_overlap(sysmem, BEST1502P_AON_MEMSC_BASE,
                                        &s->aon_memsc, 3);
    best1502p_memsc_init(&s->cmu_memsc_state, BEST1502P_CMU_MEMSC_BASE, 1);
    memory_region_init_io(&s->cmu_memsc, NULL, &best1502p_memsc_ops,
                          &s->cmu_memsc_state, "best1502p.cmu-memsc",
                          BEST1502P_MEMSC_COUNT * sizeof(uint32_t));
    memory_region_add_subregion_overlap(sysmem, BEST1502P_CMU_MEMSC_BASE,
                                        &s->cmu_memsc, 3);

    /* reference firmware uses the AON watchdog aperture during clock/power setup.
     * It writes the lock and control words, then reads them back while
     * deciding whether the watchdog is available.  Keep this small window
     * stateful instead of letting the broad fallback MMIO return zero. */
    s->aon_wdt_state = (Best1502pMmio) { .machine = s,
                                        .base = BEST1502P_AON_WDT_BASE };
    memory_region_init_io(&s->aon_wdt, NULL, &best1502p_mmio_ops,
                          &s->aon_wdt_state, "best1502p.aon-wdt",
                          BEST1502P_AON_WDT_SIZE);
    memory_region_add_subregion_overlap(sysmem, BEST1502P_AON_WDT_BASE,
                                        &s->aon_wdt, 3);

    memset(&s->mmio_state, 0, sizeof(s->mmio_state));
    s->mmio_state.machine = s;
    s->mmio_state.base = BEST1502P_MMIO_BASE;
    memory_region_init_io(&s->mmio, NULL, &best1502p_mmio_ops,
                          &s->mmio_state, "best1502p.mmio", BEST1502P_MMIO_SIZE);
    memory_region_add_subregion(sysmem, BEST1502P_MMIO_BASE, &s->mmio);
    best1502p_aon_reset_init(&s->aon_reset, sysmem);

    if (s->bt_fc32_status_only > 1) {
        error_report("bt-fc32-status-only must be 0 or 1");
        exit(EXIT_FAILURE);
    }
    if (s->o65_crown && (s->p65_spi_crown || s->q65_buttons)) {
        error_report("o65-crown conflicts with other crown controllers");
        exit(1);
    }
    if (s->p65_spi_crown > 1 || (s->p65_spi_crown && s->q65_buttons)) {
        error_report("p65-spi-crown must be 0 or 1 and is exclusive with q65-buttons");
        exit(EXIT_FAILURE);
    }
    if (s->q65_buttons > 1) {
        error_report("q65-buttons must be 0 or 1");
        exit(EXIT_FAILURE);
    }
    if (s->aon_alarm_inclusive > 1) {
        error_report("aon-alarm-inclusive must be 0 or 1");
        exit(1);
    }
    /* Q65 programs the requested delay minus one and compares its expiry
     * against channel 0. Use the same clock for both counters in that mode. */
    best1502p_timer_init(&s->timer1_state, &s->timer1,
                         "best1502p.timer1", BEST1502P_TIMER1_BASE, 16384,
                         s->aon_alarm_inclusive ? 16384 : 16000,
                         s->aon_alarm_inclusive);
    memory_region_add_subregion_overlap(sysmem, BEST1502P_TIMER1_BASE,
                                        &s->timer1, 2);

    /* The SDK maps MCU_TIMER1 here; the AP delay helper reads its
     * free-running downcounter after clock setup. */
    best1502p_timer_init(&s->timer0_state, &s->timer0,
                         "best1502p.timer0", BEST1502P_TIMER0_BASE, 6000000, 6000000, false);
    memory_region_add_subregion_overlap(sysmem, BEST1502P_TIMER0_BASE,
                                        &s->timer0, 2);

    best1502p_ispi_init(&s->ispi_state);
    if (s->best1502x) {
        /* BEST1502X reads CS3 register 0 and compares bits 15:4 to 0x152. */
        s->ispi_state.pmu_id = 0x1520;
    }
    best1502p_lpu_init(&s->lpu, sysmem);
    for (unsigned ch = 0; ch < 8; ch++) {
        if (s->gpadc_input[ch] > UINT16_MAX && s->gpadc_input[ch] != UINT32_MAX) {
            error_report("gpadc-raw%u must be 0..65535 or 4294967295 (disconnected)", ch);
            exit(1);
        }
        s->ispi_state.adc_input[ch] = s->gpadc_input[ch];
    }
    memory_region_init_io(&s->ispi, NULL, &best1502p_ispi_ops,
                          &s->ispi_state, "best1502p.ispi",
                          BEST1502P_ISPI_SIZE);
    memory_region_add_subregion_overlap(sysmem, BEST1502P_ISPI_BASE,
                                        &s->ispi, 3);

    best1502p_spi_init(&s->spi0_state, BEST1502P_SPI0_BASE);
    best1502p_nor_init(&s->nor_state,
                       memory_region_get_ram_ptr(&s->flash),
                       BEST1502P_FLASH_SIZE);
    if (!s->nor_jedec_id || s->nor_jedec_id > 0xffffff) {
        error_report("nor-jedec-id must be a non-zero 24-bit JEDEC ID");
        exit(1);
    }
    /* Firmware derives the package size from this ID (two dies): REDMI Watch 6
     * builds expect C8 60 18 (2 x 16 MiB), REDMI Watch 7 C8 60 17 (2 x 8 MiB). */
    s->nor_state.jedec_id[0] = s->nor_jedec_id >> 16;
    s->nor_state.jedec_id[1] = s->nor_jedec_id >> 8;
    s->nor_state.jedec_id[2] = s->nor_jedec_id;
    if (s->best1502x) {
        /* Single 8 MiB die, JEDEC C8 60 17, three-byte RDID. */
        s->nor_state.single_die = true;
        s->nor_state.jedec_id[2] = 0x17;
    }
    best1502p_spi_set_nor(&s->spi0_state, &s->nor_state);
    if (s->nor_jedec_id == 0xc86017) {
        /* Q65 programs the two dies as a single 512-byte logical page. */
        s->nor_state.sector_size = 8192;
        s->nor_state.write_opaque = s;
        s->nor_state.changed = best1502p_nor_changed;
        qemu_register_reset(best1502p_spi_reset, &s->spi0_state);
    }
    memory_region_init_io(&s->spi0, NULL, &best1502p_spi_ops,
                          &s->spi0_state, "best1502p.spi0",
                          BEST1502P_SPI0_SIZE);
    memory_region_add_subregion_overlap(sysmem, BEST1502P_SPI0_BASE,
                                        &s->spi0, 3);
    /* REDMI Watch 7 drives an NFC front end over the same SPI controller
     * type at 0x50160000. No device answers: transfers complete and reads
     * return zero, so the driver's probe fails instead of spinning on the
     * transmit FIFO. REDMI Watch 6 never touches this controller. */
    best1502p_spi_init(&s->spi_ext_state, 0x50160000u);
    memory_region_init_io(&s->spi_ext, NULL, &best1502p_spi_ops,
                          &s->spi_ext_state, "best1502p.spi-ext",
                          BEST1502P_SPI0_SIZE);
    memory_region_add_subregion_overlap(sysmem, 0x50160000u, &s->spi_ext, 3);
    if (s->sensor_image && *s->sensor_image) {
        /* The sensor hub boots from its own 8 MiB NOR on this controller;
         * the AP opens it (sensor_hub_open) before starting that core. */
        const uint32_t sensor_size = 8 * 1024 * 1024;
        g_autofree gchar *contents = NULL;
        gsize length = 0;
        g_autoptr(GError) err = NULL;

        if (!g_file_get_contents(s->sensor_image, &contents, &length, &err) ||
            length > sensor_size) {
            error_report("cannot load sensor-image: %s",
                         err ? err->message : "larger than the 8 MiB sensor NOR");
            exit(1);
        }
        s->sensor_flash = g_malloc(sensor_size);
        memset(s->sensor_flash, 0xff, sensor_size);
        memcpy(s->sensor_flash, contents, length);
        best1502p_nor_init(&s->sensor_nor_state, s->sensor_flash, sensor_size);
        s->sensor_nor_state.jedec_id[0] = 0xc8;
        s->sensor_nor_state.jedec_id[1] = 0x60;
        s->sensor_nor_state.jedec_id[2] = 0x17;
        best1502p_spi_set_nor(&s->spi_ext_state, &s->sensor_nor_state);
    }

    /* SDK cache control windows are outside the peripheral aperture.  Map
     * them as observable register banks so cache setup can proceed without a
     * bus fault; detailed cache semantics remain a separate SoC task. */
    /* BEST1502X boot code accesses two separate cache register banks. */
    uint32_t icache = s->best1502x ? 0x07ffa000u : BEST1502P_ICACHE_BASE;
    uint32_t dcache = s->best1502x ? 0x07ffc000u : BEST1502P_DCACHE_BASE;
    uint32_t cache_size = s->best1502x ? 0x1000 : BEST1502P_CACHE_SIZE;
    s->icache_state = (Best1502pMmio) { .machine = s,
                                        .base = icache };
    memory_region_init_io(&s->icache_mmio, NULL, &best1502p_mmio_ops,
                          &s->icache_state, "best1502p.icache", cache_size);
    memory_region_add_subregion(sysmem, icache, &s->icache_mmio);
    s->dcache_state = (Best1502pMmio) { .machine = s,
                                        .base = dcache };
    memory_region_init_io(&s->dcache_mmio, NULL, &best1502p_mmio_ops,
                          &s->dcache_state, "best1502p.dcache", cache_size);
    memory_region_add_subregion(sysmem, dcache, &s->dcache_mmio);

    s->sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(s->sysclk, 100000000);
    s->refclk = clock_new(OBJECT(machine), "REFCLK");
    /* board_late_initialize selects external SysTick at 16000 Hz. */
    clock_set_hz(s->refclk, 16000);

    object_initialize_child(OBJECT(machine), "uart1", &s->uart1, TYPE_PL011);
    qdev_prop_set_chr(DEVICE(&s->uart1), "chardev", serial_hd(0));
    qdev_connect_clock_in(DEVICE(&s->uart1), "clk", s->sysclk);
    sysbus_realize(SYS_BUS_DEVICE(&s->uart1), &error_fatal);
    memory_region_add_subregion_overlap(
        sysmem, BEST1502P_UART1_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->uart1), 0), 2);

    object_initialize_child(OBJECT(machine), "uart2", &s->uart2, TYPE_PL011);
    if (serial_hd(1)) {
        qdev_prop_set_chr(DEVICE(&s->uart2), "chardev", serial_hd(1));
    }
    qdev_connect_clock_in(DEVICE(&s->uart2), "clk", s->sysclk);
    sysbus_realize(SYS_BUS_DEVICE(&s->uart2), &error_fatal);
    memory_region_add_subregion_overlap(
        sysmem, BEST1502P_UART2_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->uart2), 0), 2);

    object_initialize_child(OBJECT(machine), "armv7m", &s->armv7m,
                            TYPE_ARMV7M);
    armv7m = DEVICE(&s->armv7m);
    qdev_prop_set_uint32(armv7m, "num-irq", 128);
    qdev_prop_set_string(armv7m, "cpu-type", machine->cpu_type);
    /* BEST1502P exposes eight unified MPU regions. */
    qdev_prop_set_uint32(armv7m, "mpu-ns-regions", BEST1502P_MPU_REGIONS);
    qdev_prop_set_uint32(armv7m, "mpu-s-regions", BEST1502P_MPU_REGIONS);
    qdev_connect_clock_in(armv7m, "cpuclk", s->sysclk);
    qdev_connect_clock_in(armv7m, "refclk", s->refclk);
    object_property_set_link(OBJECT(&s->armv7m), "memory",
                             OBJECT(sysmem), &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(&s->armv7m), &error_fatal);
    if (s->p65_media_chardev && *s->p65_media_chardev) {
        static const char ap_sha256[] =
            "a19b601477569765103eaf468b937bd8026b4d68ffa5c896bde222a79e475858";
        g_autoptr(GMappedFile) image = NULL;
        g_autofree char *digest = NULL;

        if (g_strcmp0(s->firmware_profile, "redmi-watch6-p65-a19b6014") ||
            s->flash_offset != 0xc0000) {
            error_report("p65-media-chardev requires the P65 3.100.043 profile");
            exit(EXIT_FAILURE);
        }
        image = g_mapped_file_new(machine->kernel_filename, false, NULL);
        if (image) {
            digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                (const guchar *)g_mapped_file_get_contents(image),
                g_mapped_file_get_length(image));
        }
        if (g_strcmp0(digest, ap_sha256)) {
            error_report("p65-media-chardev: AP image hash mismatch");
            exit(EXIT_FAILURE);
        }
        s->p65_media = best1502p_media_new(&address_space_memory,
                                           s->p65_media_chardev,
                                           qdev_get_gpio_in(armv7m, 37),
                                           qdev_get_gpio_in(armv7m, 49),
                                           &error_fatal);
        qemu_register_reset(best1502p_media_reset, s);
    }
    if (s->o65_crown) {
        if (!s->best1502x) {
            error_report("o65-crown requires BEST1502X");
            exit(1);
        }
        miband_keyboard_register(armv7m, Q_KEY_CODE_HOME, o65_button, &error_fatal);
        miband_gpio_connect_output(&s->gpio, O65_SDIO, o65_data, s);
        miband_gpio_connect_output(&s->gpio, O65_SDIO + 1, o65_clock, s);
        miband_gpio_connect_output(&s->gpio, O65_SDIO + 2, o65_select, s);
        s->o65_ots.timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, o65_motion, s);
        object_property_add(OBJECT(s), "crown-pending", "uint32", o65_pending, NULL, NULL, NULL);
        object_property_add(OBJECT(s), "crown-steps", "int32", NULL, o65_steps, NULL, NULL);
        qemu_register_reset(o65_reset, s);
        o65_reset(s);
    }
    bool o65_virtual = s->best1502x && s->bt_backend &&
                       g_str_has_prefix(s->bt_backend, "virtual-h4:");
    if (s->bt_backend) {
        if (o65_virtual) {
            /* O65 probes the auxiliary BT register bank during startup.
             * Model register storage only. No physical RF calibration. */
            memory_region_init_ram(&s->bt_aux, NULL, "best1502x.bt-aux",
                                   0x1000, &error_fatal);
            memory_region_add_subregion(sysmem, 0xd0340000, &s->bt_aux);
        }
        best1502p_bt_init(s, s->bt_backend);
        s->bt_enabled = true;
        s->bt_exit.notify = best1502p_bt_exit;
        qemu_add_exit_notifier(&s->bt_exit);
        qemu_register_reset(best1502p_bt_reset, s);
        g_clear_pointer(&s->bt_backend, g_free);
    }
    /* BES AP I2C routing, also recorded by qemu-miwear best1503.c.
     * I2C7's route is unqualified; retain MMIO without guessing its IRQ. */
    static const unsigned i2c_irqs[] = { 14, 29, 64, 65, 53, 54, 55 };
    miband_i2c_init(s->touch_i2c);
    for (unsigned i = 0; i < MIBAND_I2C_COUNT; i++) {
        if (i < ARRAY_SIZE(i2c_irqs)) {
            miband_i2c_connect_irq(&s->touch_i2c[i],
                                  qdev_get_gpio_in(armv7m, i2c_irqs[i]));
        }
        miband_i2c_expose_bus(&s->touch_i2c[i], armv7m, i);
        qemu_register_reset(miband_i2c_reset, &s->touch_i2c[i]);
    }
    /* reference UART table: UART1 0x4000c000 -> IRQ18, UART2 0x4000d000
     * -> IRQ26. Route PL011 RX/TX/error status through the AP NVIC. */
    s->uart_irq[0] = (Best1502pUartIrq) {
        .uart = &s->uart1, .nvic = qdev_get_gpio_in(armv7m, 18),
        .console_rx_wake = o65_virtual,
    };
    s->uart_irq[1] = (Best1502pUartIrq) {
        .uart = &s->uart2, .nvic = qdev_get_gpio_in(armv7m, 26),
    };
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->uart1), 0,
                       qemu_allocate_irq(best1502p_uart_irq, &s->uart_irq[0], 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->uart2), 0,
                       qemu_allocate_irq(best1502p_uart_irq, &s->uart_irq[1], 0));
    /* The X AP programs the fast timer pair for delayed DSI wake and
     * framebuffer submission. Its timer table routes channels to IRQ12/13. */
    if (s->best1502x) {
        best1502p_timer_init(&s->timer2_state, &s->timer2,
                             "best1502x.timer2", BEST1502X_TIMER2_BASE,
                             6000000, 6000000, false);
        memory_region_add_subregion_overlap(sysmem, BEST1502X_TIMER2_BASE,
                                            &s->timer2, 2);
        for (unsigned ch = 0; ch < 2; ch++) {
            s->timer2_state.channel[ch].irq = qdev_get_gpio_in(armv7m, 12 + ch);
        }
    }
    /* The AP selects AON channel 1 on IRQ 46. */
    s->timer1_state.channel[1].irq = qdev_get_gpio_in(armv7m, 46);
    if (s->p65_spi_crown) {
        miband_spi_init(s->crown_spi);
        s->crown_spi[0].software_cs_transfer = best1502p_p65_ots_transfer;
        s->crown_spi[0].software_cs_opaque = s;
        miband_gpio_connect_output(&s->gpio, BEST1502P_P65_OTS_CS_PIN,
                                   best1502p_p65_ots_cs, s);
        s->ots.timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1502p_q65_ots_tick, s);
        qemu_register_reset(best1502p_p65_ots_reset, s);
        best1502p_p65_ots_reset(s);
        miband_keyboard_register(armv7m, Q_KEY_CODE_HOME, best1502p_crown_gpio_key,
                                 &error_fatal);
    }
    if (s->p65_spi_crown || s->q65_buttons) {
        object_property_add(OBJECT(s), "crown-pending", "uint32",
                            best1502p_get_crown_pending, NULL, NULL, NULL);
        object_property_add(OBJECT(s), "crown-steps", "int32", NULL,
                            best1502p_set_crown_steps, NULL, NULL);
    }
    /* The unified PMU handler uses external interrupt 42. Charger insertion
     * and removal are enabled/acknowledged through the ISPI register bus. */
    best1502p_ispi_connect_pmu_irq(&s->ispi_state, qdev_get_gpio_in(armv7m, 42));
    if (s->media_chardev) {
        Chardev *chr = qemu_chr_find(s->media_chardev);
        if (!s->best1502x || !chr) {
            error_report("media-chardev requires BEST1502X and a valid chardev");
            exit(EXIT_FAILURE);
        }
        best1502x_media_init(&s->media, chr,
                             memory_region_get_ram_ptr(&s->ram),
                             qdev_get_gpio_in(armv7m, 36));
    }
    if (s->q65_buttons) {
        if (s->touch_chip_id && s->touch_i2c_bus == BEST1502P_Q65_OTS_BUS) {
            error_report("Q65 optical crown needs a dedicated I2C endpoint on bus 3");
            exit(1);
        }
        s->ots.timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1502p_q65_ots_tick, s);
        s->touch_i2c[BEST1502P_Q65_OTS_BUS].endpoint = (MiBandI2cEndpoint) {
            .address = BEST1502P_Q65_OTS_ADDRESS,
            .opaque = s,
            .start = best1502p_q65_ots_start,
            .write = best1502p_q65_ots_write,
            .read = best1502p_q65_ots_read,
            .stop = best1502p_q65_ots_stop,
            .reset = best1502p_q65_ots_reset,
        };
        best1502p_q65_ots_reset(s);
        miband_keyboard_register(armv7m, Q_KEY_CODE_HOME, best1502p_crown_gpio_key,
                                 &error_fatal);
        miband_keyboard_register(armv7m, Q_KEY_CODE_END, best1502p_q65_power_key,
                                 &error_fatal);
        qemu_register_reset(best1502p_q65_buttons_reset, s);
        best1502p_q65_buttons_reset(s);
    }
    best1502p_display_init(s, sysmem);
    best1502p_nand_init(s, sysmem);
    if (s->diag_skip_binding) {
        miband_binding_ui_install_at(machine->kernel_filename,
                                     s->firmware_profile, code_base);
    }
    armv7m_load_kernel(ARM_CPU(first_cpu),
                       s->diag_skip_binding ? NULL : machine->kernel_filename,
                       code_base, BEST1502P_FLASH_SIZE - s->flash_offset);
    best1502p_open_storage(s);
    if (s->netdev) {
        miband_net_machine_init(machine, get_system_memory(), s->netdev,
                                &error_fatal);
    }
    if (s->motion_mailbox) {
        memory_region_init_io(&s->motion_mmio, OBJECT(s),
                              &best1502p_motion_ops, s,
                              "best1502p.motion-mailbox", 0x1000);
        memory_region_add_subregion_overlap(sysmem, BEST1502P_MOTION_BASE,
                                            &s->motion_mmio, 2);
        qemu_register_reset(best1502p_motion_reset, s);
    }
    s->initialized = true;
}

static void best1502p_class_init(ObjectClass *oc, void *data)
{
    static const char * const cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m33"), NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);
    bes_runtime_config_property(oc);
    object_class_property_add_str(oc, "bt-backend", best1502p_get_bt_backend,
                                  best1502p_set_bt_backend);
    object_class_property_add_str(oc, "bt-synthetic-inject", NULL,
                                  best1502p_set_bt_synthetic_inject);
    object_class_property_add_str(oc, "bt-synthetic-pop-ap-packet",
                                  best1502p_get_bt_synthetic_pop_ap_packet, NULL);

    mc->desc = "BES best1502p AP bring-up machine (Cortex-M33)";
    mc->init = best1502p_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m33");
    mc->valid_cpu_types = cpu_types;
    mc->default_ram_size = BEST1502P_RAM_SIZE;
    mc->max_cpus = 1;
    object_class_property_add_str(oc, "p65-media-chardev",
                                  best1502p_get_p65_media_chardev,
                                  best1502p_set_p65_media_chardev);
    object_class_property_add_str(oc, "p65-media-status",
                                  best1502p_get_media_status, NULL);
    object_class_property_add_str(oc, "firmware-profile", best1502p_get_firmware,
                                  best1502p_set_firmware);
    object_class_property_add_bool(oc, "best1502x",
                                   best1502p_get_best1502x,
                                   best1502p_set_best1502x);
    object_class_property_add_bool(oc, "yaffs-inband",
                                   best1502p_get_yaffs_inband,
                                   best1502p_set_yaffs_inband);
    object_class_property_add_bool(oc, "panel-sleeping",
                                   best1502p_get_panel_sleeping, NULL);
    object_class_property_add_bool(oc, "diag-skip-binding", best1502p_get_skip_binding,
                                   best1502p_set_skip_binding);
    object_class_property_add_str(oc, "resource-image", best1502p_get_resource,
                                  best1502p_set_resource);
    object_class_property_add_str(oc, "media-chardev",
                                  best1502p_get_media_chardev,
                                  best1502p_set_media_chardev);
    object_class_property_add_str(oc, "sensor-image", best1502p_get_sensor_image,
                                  best1502p_set_sensor_image);
    object_class_property_add_str(oc, "netdev", best1502p_get_netdev,
                                  best1502p_set_netdev);
    object_class_property_add_bool(oc, "motion-mailbox",
                                   best1502p_get_motion_mailbox,
                                   best1502p_set_motion_mailbox);
    object_class_property_add_str(oc, "imu-motion", NULL,
                                  best1502p_set_imu_motion);
    object_class_property_add_str(oc, "flash-state", best1502p_get_flash_state,
                                  best1502p_set_flash_state);
    object_class_property_add(oc, "boot-sp", "uint32",
                              best1502p_get_vector, best1502p_set_vector,
                              NULL, NULL);
    object_class_property_add(oc, "boot-pc", "uint32",
                              best1502p_get_vector, best1502p_set_vector,
                              NULL, NULL);
    object_class_property_add(oc, "flash-offset", "uint32",
                              best1502p_get_flash_offset,
                              best1502p_set_flash_offset, NULL, NULL);
    object_class_property_add_bool(oc, "o65-crown", best1502p_get_crown,
                                   best1502p_set_crown);
    object_class_property_add_bool(oc, "o65-virtual-gauge",
                                   best1502p_get_virtual_gauge,
                                   best1502p_set_virtual_gauge);
    object_class_property_add_bool(oc, "charger-model",
                                   best1502p_get_charger_model,
                                   best1502p_set_charger_model);
    object_class_property_add(oc, "charger-state", "MiBandChargerState",
                              best1502p_get_charger_state,
                              best1502p_set_charger_state, NULL, NULL);
    object_class_property_add(oc, "charger-device-id", "uint32",
                              best1502p_get_charger_device_id,
                              best1502p_set_charger_device_id, NULL, NULL);
}

static void best1502p_instance_init(Object *obj)
{
    Best1502pMachineState *s = BEST1502P_MACHINE(obj);
    s->boot_sp = BEST1502P_RAM_BASE + BEST1502P_RAM_SIZE - 0x20;
    /* The AP package carries a 0xc0000-byte loader prefix.  Its first
     * Thumb stub is therefore executed at XIP+flash_offset+0x10. */
    s->boot_pc = BEST1502P_XIP_BASE + 0x000c0000u + 0x11;
    s->flash_offset = 0x000c0000u;
    s->display_te_pin = UINT32_MAX;
    s->charger_device_id = 0x1e;
    object_property_add_uint32_ptr(obj, "charger-i2c-bus", &s->charger_i2c_bus,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "charger-probe-revision",
                                   &s->charger_probe_revision, OBJ_PROP_FLAG_READWRITE);
    for (unsigned ch = 0; ch < 8; ch++) {
        g_autofree char *name = g_strdup_printf("gpadc-raw%u", ch);
        s->gpadc_input[ch] = UINT32_MAX;
        object_property_add(obj, name, "uint32", best1502p_get_gpadc_input,
                             best1502p_set_gpadc_input, NULL, (void *)(uintptr_t)ch);
    }
    object_property_add_uint32_ptr(obj, "nand-id", &s->nand_id, OBJ_PROP_FLAG_READWRITE);
    s->nor_jedec_id = 0xc86018;
    object_property_add_uint32_ptr(obj, "nor-jedec-id", &s->nor_jedec_id, OBJ_PROP_FLAG_READWRITE);
    s->touch_i2c_bus = s->touch_irq_pin = UINT32_MAX;
    object_property_add_uint32_ptr(obj, "touch-chip-id", &s->touch_chip_id, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "touch-i2c-bus", &s->touch_i2c_bus, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "touch-address", &s->touch_address, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "touch-irq-pin", &s->touch_irq_pin, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "touch-sleep-gesture", &s->touch_sleep_gesture, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "nand-page-size", &s->nand_page_size, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "nand-spare-size", &s->nand_spare_size, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "nand-page-count", &s->nand_page_count, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "nand-pages-per-block", &s->nand_pages_per_block, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "p65-spi-crown", &s->p65_spi_crown,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "q65-buttons", &s->q65_buttons,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "bt-fc32-status-only",
                                  &s->bt_fc32_status_only, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "aon-alarm-inclusive", &s->aon_alarm_inclusive,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "display-te-pin", &s->display_te_pin,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "panel-id", &s->panel_id,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "display-width", &s->display_width,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint32_ptr(obj, "display-height", &s->display_height,
                                   OBJ_PROP_FLAG_READWRITE);
}

static const TypeInfo best1502p_info = {
    .name = TYPE_BEST1502P_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Best1502pMachineState),
    .instance_init = best1502p_instance_init,
    .class_init = best1502p_class_init,
};

static void best1502p_register(void)
{
    type_register_static(&best1502p_info);
}

type_init(best1502p_register)
