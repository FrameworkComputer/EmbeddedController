/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

/*
 * CEC bitbang timer backend for NPCX. Edges come from a GPIO interrupt on
 * gpio-in and are timestamped with the system cycle counter. Timeouts use
 * MFT1 counter 1 on LFCLK with its TA input disabled, so MFT1 port B
 * (TB1, counter 2) stays with the tachometer driver.
 */

#include "cec.h"
#include "cec_bitbang_chip.h"
#include "driver/cec/bitbang.h"
#include "gpio_signal.h"

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dt-bindings/sensor/npcx_tach.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/atomic.h>

#include <cmsis_core.h>
#include <soc.h>

#define CEC_NPCX_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(cros_ec_cec_bitbang)
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(cros_ec_cec_bitbang) == 1,
	     "NPCX CEC backend supports a single bitbang port");
BUILD_ASSERT(DT_NODE_HAS_STATUS(DT_NODELABEL(tach1), okay),
	     "NPCX CEC backend needs tach1 (MFT1) enabled");
BUILD_ASSERT(DT_PROP(DT_NODELABEL(tach1), port) == NPCX_TACH_PORT_B,
	     "NPCX CEC backend needs MFT1 counter 1, tach1 must use port B");
BUILD_ASSERT(DT_NODE_HAS_PROP(CEC_NPCX_NODE, interrupts),
	     "NPCX CEC backend needs the MFT1 interrupt in the cec node");

#define CEC_NPCX_PORT CEC_PORT_ID(CEC_NPCX_NODE)
#define CEC_NPCX_IRQ DT_IRQN(CEC_NPCX_NODE)
#define MFT ((struct tach_reg *)DT_REG_ADDR(DT_NODELABEL(tach1)))

#define MFT_MDSEL_DUAL_CAPTURE 4
#define MFT_CLKSEL_NONE 0
#define MFT_CLKSEL_LFCLK 4

#define CEC_IN GPIO_DT_FROM_NODE(DT_PHANDLE(CEC_NPCX_NODE, gpio_in))

/*
 * gpio-in sees slow edges through an RC filter and one bus edge can cross
 * the input threshold several times. Ignore edges this soon after the last
 * accepted edge or expired timeout. CEC allows a 250 us rise, the shortest
 * valid interval is 300 us with tolerance. 244 us is 8 LFCLK ticks.
 */
#define CEC_SETTLE_US 244

static struct gpio_callback cec_in_cb;

/* Cycle count of the last accepted edge or expired timeout */
static uint32_t ref_cyc;
/* Cycle count the armed timeout expires at */
static uint32_t deadline_cyc;
/* Ticks from the previous reference to the last accepted edge */
static int cap_ticks;
static enum cec_cap_edge want_edge;
/* Software interrupt, a transfer has been initiated by the host */
static atomic_t sw_interrupt;

void cec_tmr_cap_start(int port, enum cec_cap_edge edge, int timeout)
{
	struct tach_reg *const mft = MFT;
	bool timeout_on = timeout > 0;

	want_edge = edge;

	if (timeout_on) {
		int32_t left;

		deadline_cyc =
			ref_cyc + k_us_to_cyc_floor32(CEC_TICKS_TO_US(timeout));
		left = (int32_t)(deadline_cyc - k_cycle_get_32());
		mft->TCNT1 = MAX(
			CEC_US_TO_TICKS(k_cyc_to_us_floor32(MAX(left, 0))), 1);
	}
	mft->TECLR = BIT(NPCX_TECLR_TCCLR);
	WRITE_BIT(mft->TIEN, NPCX_TIEN_TCIEN, timeout_on);

	SET_FIELD(mft->TCKC, NPCX_TCKC_C1CSEL_FIELD, MFT_CLKSEL_LFCLK);
}

void cec_tmr_cap_stop(int port)
{
	struct tach_reg *const mft = MFT;

	want_edge = CEC_CAP_EDGE_NONE;
	mft->TIEN &= ~BIT(NPCX_TIEN_TCIEN);
	SET_FIELD(mft->TCKC, NPCX_TCKC_C1CSEL_FIELD, MFT_CLKSEL_NONE);
}

int cec_tmr_cap_get(int port)
{
	return cap_ticks;
}

void cec_debounce_enable(int port)
{
}

void cec_debounce_disable(int port)
{
}

static void cec_in_isr(const struct device *dev, struct gpio_callback *cb,
		       uint32_t pins)
{
	unsigned int key = irq_lock();
	uint32_t now = k_cycle_get_32();
	int level = gpio_pin_get_raw(CEC_IN->port, CEC_IN->pin);
	uint32_t since_us = k_cyc_to_us_floor32(now - ref_cyc);
	bool settled = since_us >= CEC_SETTLE_US;
	bool falling = want_edge == CEC_CAP_EDGE_FALLING && level == 0;
	bool rising = want_edge == CEC_CAP_EDGE_RISING && level == 1;

	if (settled && (falling || rising)) {
		cap_ticks = CEC_US_TO_TICKS(since_us);
		ref_cyc = now;
		cec_event_cap(CEC_NPCX_PORT);
	}
	irq_unlock(key);
}

static void cec_mft_isr(const void *arg)
{
	struct tach_reg *const mft = MFT;
	unsigned int key = irq_lock();
	bool timeout = (mft->TECTRL & BIT(NPCX_TECTRL_TCPND)) &&
		       (mft->TIEN & BIT(NPCX_TIEN_TCIEN));

	mft->TECLR = BIT(NPCX_TECLR_TCCLR);

	if (timeout) {
		ref_cyc = deadline_cyc;
		cec_event_timeout(CEC_NPCX_PORT);
	}

	if (atomic_cas(&sw_interrupt, 1, 0))
		cec_event_tx(CEC_NPCX_PORT);
	irq_unlock(key);
}

/* Called by the driver only when the bus is idle */
__override void cec_update_interrupt_time(int port)
{
	ref_cyc = k_cycle_get_32();
}

void cec_trigger_send(int port)
{
	/* Elevate to interrupt context */
	atomic_set(&sw_interrupt, 1);
	NVIC_SetPendingIRQ(CEC_NPCX_IRQ);
}

/*
 * Deep sleep stops the cycle counter that times edges, and its wake up
 * delays the first edge. Stay out of it while CEC is enabled, so the bus
 * also works with the host off.
 */
void cec_enable_timer(int port)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	ref_cyc = k_cycle_get_32();
	gpio_pin_interrupt_configure_dt(CEC_IN, GPIO_INT_EDGE_BOTH);
	irq_enable(CEC_NPCX_IRQ);
}

void cec_disable_timer(int port)
{
	irq_disable(CEC_NPCX_IRQ);
	gpio_pin_interrupt_configure_dt(CEC_IN, GPIO_INT_DISABLE);
	cec_tmr_cap_stop(port);
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
}

void cec_init_timer(int port)
{
	struct tach_reg *const mft = MFT;

	/*
	 * MFT1 is clocked and in mode 5 already if the tach driver owns
	 * port B. Set the mode anyway, it is the same value. TA stays off.
	 */
	SET_FIELD(mft->TMCTRL, NPCX_TMCTRL_MDSEL_FIELD, MFT_MDSEL_DUAL_CAPTURE);

	IRQ_CONNECT(CEC_NPCX_IRQ, DT_IRQ(CEC_NPCX_NODE, priority), cec_mft_isr,
		    NULL, 0);

	gpio_init_callback(&cec_in_cb, cec_in_isr, BIT(CEC_IN->pin));
	gpio_add_callback(CEC_IN->port, &cec_in_cb);
}
