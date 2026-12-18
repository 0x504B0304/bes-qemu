#ifndef MIBAND_DISPLAY_STREAM_H
#define MIBAND_DISPLAY_STREAM_H
#include "ui/console.h"

/* Chardev a host application attaches to for direct frames and input. */
#define MIBAND_DISPLAY_STREAM_CHARDEV "miband-display"

typedef struct MiBandDisplayStream MiBandDisplayStream;

/* NULL unless the command line created the stream chardev. */
MiBandDisplayStream *miband_display_stream_new(QemuConsole *console,
                                               unsigned width, unsigned height);
/* Rows [first, first + rows) of the console surface changed. */
void miband_display_stream_update(MiBandDisplayStream *stream,
                                  unsigned first, unsigned rows);
#endif
