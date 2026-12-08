/*
 * gralloc.vita's buffer handle, shared with hwcomposer.vita, which scans the
 * framebuffer target out of its dma-buf.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VITA_HANDLE_H
#define VITA_HANDLE_H

#include <stdint.h>
#include <cutils/native_handle.h>
#include <system/graphics.h>

#define HANDLE_MAGIC    0x56475241      /* "ARGV" */

struct vita_handle {
    native_handle_t nh;

    /* fds */
    int fd;                     /* dma-buf */

    /* ints */
    int magic;
    int width;
    int height;
    int format;
    int stride;                 /* pixels */
    int size;                   /* bytes */
    int usage;
    int pid;                    /* the process that mapped map_base */
    uint64_t map_base __attribute__((aligned(8)));  /* CPU mapping in that process */
};

#define HANDLE_NUM_FDS  1
#define HANDLE_NUM_INTS \
    ((sizeof(struct vita_handle) - sizeof(native_handle_t)) / sizeof(int) - HANDLE_NUM_FDS)

static inline struct vita_handle *vita_handle(buffer_handle_t h)
{
    struct vita_handle *vh = (struct vita_handle *)h;

    if (!vh || vh->nh.version != sizeof(native_handle_t) ||
        vh->nh.numFds != HANDLE_NUM_FDS || vh->nh.numInts != (int)HANDLE_NUM_INTS ||
        vh->magic != HANDLE_MAGIC)
        return NULL;
    return vh;
}

#endif
