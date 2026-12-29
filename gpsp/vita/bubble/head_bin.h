/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BUBBLE_HEAD_BIN_H
#define BUBBLE_HEAD_BIN_H

#include <stddef.h>
#include <stdint.h>

#define HEAD_BIN_SIZE 1072

/* sce_sys/package/head.bin for a content id ("HB0001-VADH00001_00-
 * 0000000000000000", 36 characters): the header of an unsigned package, with
 * its three digests made for it.  0 = `out` filled. */
int head_bin_make(const char *content_id, uint8_t out[HEAD_BIN_SIZE]);

#endif
