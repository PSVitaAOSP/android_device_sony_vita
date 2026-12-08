/* What main.c offers the other parts of the boot loader (hdmi_mirror.c). */
#ifndef BOOTLOADER_H
#define BOOTLOADER_H

#include <stdint.h>

void LOG(const char *fmt, ...);

/* Busy-waits on the Vita OS's system time (long-range timer 5, 1 MHz, still running) */
void wait_us(uint32_t us);

#endif
