/* Copyright 2023 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef __CROS_EC_CEC_CHIP_H
#define __CROS_EC_CEC_CHIP_H

#ifdef CONFIG_PLATFORM_EC_CEC_BITBANG_NPCX

#include <stdint.h>

/* NPCX MFT1 counter 1 runs from LFCLK (32.768 kHz), about 30.5 us a tick */
#define CEC_US_TO_TICKS(t) ((int)(((uint64_t)(t) * 32768 + 500000) / 1000000))
#define CEC_TICKS_TO_US(ticks) \
	((int)(((uint64_t)(ticks) * 1000000 + 16384) / 32768))

#else

/* 1:1 conversion between us and ticks for testing purposes */

/* Time in us to timer clock ticks */
#define CEC_US_TO_TICKS(t) (t)
#ifdef CONFIG_CEC_DEBUG
/* Timer clock ticks to us */
#define CEC_TICKS_TO_US(ticks) (ticks)
#endif

#endif /* CONFIG_PLATFORM_EC_CEC_BITBANG_NPCX */

#endif /* __CROS_EC_CEC_CHIP_H */
