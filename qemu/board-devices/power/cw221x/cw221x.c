/* Limited CW221X-compatible fuel gauge, driven by an external battery scenario.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "cw221x.h"

#define CW_MODE 0x08
#define CW_GPIO_CONFIG 0x0a
#define CW_SOC_ALERT 0x0b
#define CW_TEMP_MAX 0x0c
#define CW_TEMP_MIN 0x0d
#define CW_PROFILE_START 0x10
#define CW_PROFILE_END 0x5f
#define CW_IC_STATE 0xa7
#define CW_READY 0x0c
#define CW_MODE_ACTIVE 0x00
#define CW_MODE_RESTART 0x30

/* Conversion runs whenever the gauge is active. The SOC_ALERT update flag is
 * only a host-owned marker that a profile was written; it does not gate the
 * ADC (the newer driver writes it only after the gauge is already running). */
static bool cw221x_active(Cw221xState *s)
{
    return s->regs[CW_MODE] == CW_MODE_ACTIVE;
}

/* After a restart the first SOC estimate takes soc-init-ms of virtual time.
 * Meanwhile the voltage ADC already reports, SOC reads FFh and IC_STATE lacks
 * the ready mark. */
static bool cw221x_estimating(Cw221xState *s)
{
    return cw221x_active(s) &&
           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->soc_ready_ns;
}

static int cw221x_event(I2CSlave *dev, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        CW221X(dev)->selected = false;
    }
    return 0;
}

static int cw221x_send(I2CSlave *dev, uint8_t data)
{
    Cw221xState *s = CW221X(dev);
    uint8_t reg;

    if (!s->selected) {
        s->pointer = data;
        s->selected = true;
        return 0;
    }
    reg = s->pointer++;
    switch (reg) {
    case CW_MODE:
        if (data != 0 && data != 0x30 && data != 0xf0) {
            qemu_log_mask(LOG_UNIMP, "cw221x: unmodeled mode 0x%02x\n", data);
            return -1;
        }
        if (data == CW_MODE_RESTART) {
            s->soc_ready_ns = INT64_MAX; /* restart discards the estimate */
        } else if (data == CW_MODE_ACTIVE && s->soc_ready_ns == INT64_MAX) {
            s->soc_ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                              (int64_t)s->soc_init_ms * SCALE_MS;
        }
        s->regs[reg] = data;
        return 0;
    case CW_GPIO_CONFIG:
    case CW_SOC_ALERT:
    case CW_TEMP_MAX: /* Alert thresholds; alert pin/IRQ is not modeled. */
    case CW_TEMP_MIN:
    case CW_PROFILE_START ... CW_PROFILE_END:
        s->regs[reg] = data;
        return 0;
    case 0x02 ... 0x06: /* Measurements cannot be forged by register writes. */
    case 0x0e ... 0x0f:
    case 0xa4 ... 0xa7:
        return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "cw221x: unmodeled register write 0x%02x\n", reg);
        return -1;
    }
}

static uint8_t cw221x_recv(I2CSlave *dev)
{
    Cw221xState *s = CW221X(dev);
    uint8_t reg = s->pointer++;
    bool active = cw221x_active(s);
    bool estimating = cw221x_estimating(s);
    uint16_t voltage = active ? s->voltage_mv * 16 / 5 : 0;
    uint16_t soc = !active ? 0 : estimating ? 0xffff : s->capacity_pct * 256;

    switch (reg) {
    case 0x00:
        /* CHIP_ID. CW2217/CW2218 report A0h; OS4 firmware rejects the gauge
         * on mismatch. The 3.x driver only prints it, and its shipmode path
         * only distinguishes B1h (OM70X0X) from anything else. */
        return 0xa0;
    case 0x02:
        return voltage >> 8;
    case 0x03:
        return voltage;
    case 0x04:
        return soc >> 8;
    case 0x05:
        return soc;
    case 0x06:
        return (s->temperature_decic + 400) / 5;
    case 0x0e ... 0x0f:
        return 0; /* Static battery scenario has no modeled current flow. */
    case CW_MODE:
    case CW_GPIO_CONFIG:
    case CW_SOC_ALERT:
    case CW_TEMP_MAX:
    case CW_TEMP_MIN:
    case CW_PROFILE_START ... CW_PROFILE_END:
        return s->regs[reg];
    case 0xa4:
    case 0xa5:
    case 0xa6:
        /* Cycle count and SOH are retained in the guest-written profile. */
        return s->regs[0x50 + reg - 0xa4];
    case CW_IC_STATE:
        return active && !estimating ? CW_READY : 0;
    default:
        /* The firmware does not validate its diagnostic ID/version reads.
         * Leave these explicitly unknown instead of inventing a silicon ID. */
        qemu_log_mask(LOG_UNIMP, "cw221x: unmodeled register read 0x%02x\n", reg);
        return 0xff;
    }
}

static void cw221x_reset(DeviceState *dev)
{
    Cw221xState *s = CW221X(dev);

    memset(s->regs, 0, sizeof(s->regs));
    /* An unconfigured, sleeping simulation state makes the guest upload its
     * own battery profile. This is not a physical power-on register table. */
    s->regs[CW_MODE] = 0xf0;
    s->regs[0x52] = 100;
    /* Threshold power-on values are not established; FFh is what the earlier
     * model returned for these then-unimplemented reads. */
    s->regs[CW_TEMP_MAX] = 0xff;
    s->regs[CW_TEMP_MIN] = 0xff;
    s->soc_ready_ns = INT64_MAX;
    s->pointer = 0;
    s->selected = false;
}

static void cw221x_realize(DeviceState *dev, Error **errp)
{
    Cw221xState *s = CW221X(dev);

    if (s->voltage_mv > 5000 || s->capacity_pct > 100 ||
        s->temperature_decic < -400 || s->temperature_decic > 875 ||
        s->temperature_decic % 5) {
        error_setg(errp, "cw221x: invalid battery scenario (mV, percent, 0.1 C)");
    }
    if (s->soc_init_ms == 0 || s->soc_init_ms > 4000) {
        error_setg(errp, "cw221x: soc-init-ms must be 1..4000");
    }
}

static Property cw221x_properties[] = {
    DEFINE_PROP_UINT32("voltage-mv", Cw221xState, voltage_mv, 4000),
    DEFINE_PROP_UINT32("capacity-pct", Cw221xState, capacity_pct, 75),
    DEFINE_PROP_INT32("temperature-decic", Cw221xState, temperature_decic, 250),
    DEFINE_PROP_UINT32("soc-init-ms", Cw221xState, soc_init_ms, 500),
    DEFINE_PROP_END_OF_LIST(),
};

/* Streams without this subsection come from before the estimate latency was
 * modeled, or were saved once the estimate was available: treat as ready. */
static int cw221x_pre_load(void *opaque)
{
    CW221X(opaque)->soc_ready_ns = 0;
    return 0;
}

static bool cw221x_soc_init_needed(void *opaque)
{
    return CW221X(opaque)->soc_ready_ns > qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static const VMStateDescription vmstate_cw221x_soc_init = {
    .name = "cw221x/soc-init",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cw221x_soc_init_needed,
    .fields = (VMStateField[]) {
        VMSTATE_INT64(soc_ready_ns, Cw221xState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cw221x = {
    .name = "cw221x",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = cw221x_pre_load,
    .fields = (VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Cw221xState),
        VMSTATE_UINT8_ARRAY(regs, Cw221xState, 256),
        VMSTATE_UINT8(pointer, Cw221xState),
        VMSTATE_BOOL(selected, Cw221xState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * []) {
        &vmstate_cw221x_soc_init,
        NULL
    },
};

static void cw221x_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);

    dc->desc = "CW221X-compatible fuel gauge (limited register model)";
    dc->realize = cw221x_realize;
    dc->reset = cw221x_reset;
    dc->vmsd = &vmstate_cw221x;
    device_class_set_props(dc, cw221x_properties);
    ic->event = cw221x_event;
    ic->send = cw221x_send;
    ic->recv = cw221x_recv;
}

static const TypeInfo cw221x_info = {
    .name = TYPE_CW221X,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Cw221xState),
    .class_init = cw221x_class_init,
};

static void cw221x_register_types(void)
{
    type_register_static(&cw221x_info);
}

type_init(cw221x_register_types)
