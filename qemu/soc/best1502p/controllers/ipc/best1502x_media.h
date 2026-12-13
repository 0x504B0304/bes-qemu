/* BEST1502X MCU <-> CP channel zero, openAMP split rings in shared SRAM. */
#ifndef BEST1502X_MEDIA_H
#define BEST1502X_MEDIA_H

#include "chardev/char-fe.h"
#include "exec/hwaddr.h"
#include "hw/irq.h"
#include "qemu/timer.h"

typedef struct Best1502xMedia {
    CharBackend chr;
    uint8_t *ram;
    qemu_irq rx;
    QEMUTimer *timer;
    uint32_t pending, generation;
    uint16_t consumed[2];
    uint8_t input[16384], output[16384];
    size_t in_len, out_len;
    bool failed;
} Best1502xMedia;

void best1502x_media_init(Best1502xMedia *s, Chardev *chr, uint8_t *ram,
                         qemu_irq rx);
void best1502x_media_write(Best1502xMedia *s, hwaddr addr, uint32_t value);
#endif
