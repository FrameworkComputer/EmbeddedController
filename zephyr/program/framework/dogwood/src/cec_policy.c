/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

/*
 * HDMI CEC power policy for hosts that do not drive CEC. The EC is a
 * playback device on the bus:
 * - Host boot or resume turns the TV on and selects our input.
 * - Host shutdown or suspend puts the TV in standby if it shows our input.
 * - Selecting our input on the TV boots or wakes the host.
 *
 * The EC cannot read the EDID, so it learns its physical address. The
 * input the TV settles on for PICK_SETTLE, within LEARN_WINDOW after the
 * host turned on, is ours unless another device reports it. A later
 * settled input in the same window replaces it. The address is kept in
 * flash. The TV is polled every POLL_INTERVAL, and after a missed poll
 * (cable moved) the next settled input replaces the address. Moving away
 * from it to the same input on two boots in a row also replaces it. It is
 * forgotten when another device reports it.
 *
 * Without a physical address only the TV on and standby parts work.
 * EC_CMD_CEC_CONTROL and the cecpolicy console command turn features off.
 * Policy state only changes in the hook task.
 */

#include "board_host_command.h"
#include "cec.h"
#include "chipset.h"
#include "console.h"
#include "flash_storage.h"
#include "hooks.h"
#include "host_command.h"
#include "timer.h"
#include "util.h"

#include <zephyr/kernel.h>

#define CPRINTS(format, args...) cprints(CC_CEC, format, ##args)

#define CEC_PORT 0
#define TV_ADDR 0x0
#define NUM_LOGICAL_ADDRS 15
#define PHYS_UNKNOWN 0xffff
#define DEVICE_TYPE_PLAYBACK 4
#define CEC_VERSION_1_4 0x05
#define ABORT_UNRECOGNIZED 0

/* An input switch this soon after the host turned on can be ours */
#define LEARN_WINDOW (120 * SECOND)
/* Learn once the TV stays on a candidate input this long */
#define PICK_SETTLE (10 * SECOND)
#define POLL_INTERVAL (5 * SECOND)
/* Longest frame with all resends and free time, about 2 s */
#define TX_RESULT_TIMEOUT (3 * SECOND)
/* Shutdown also passes S3, so a suspend is real only if it lasts this long */
#define SUSPEND_SETTLE (3 * SECOND)
#define TXQ_LEN 4
#define RXQ_LEN 4

enum tx_kind {
	TX_MSG,
	TX_TV_POLL,
	TX_LA_POLL,
};

struct cec_msg {
	enum tx_kind kind;
	uint8_t len;
	uint8_t buf[MAX_CEC_MSG_LEN];
};

/* Playback device logical addresses, claimed in this order */
static const uint8_t playback_las[] = { 4, 8, 11 };

/* Filled from the CEC task, drained in the hook task */
K_MSGQ_DEFINE(cec_rxq, sizeof(struct cec_msg), RXQ_LEN, 4);
K_MSGQ_DEFINE(cec_tx_results, sizeof(bool), 2, 1);

static struct cec_msg txq[TXQ_LEN];
static int txq_head;
static int txq_count;
/* A sent message waits for its result */
static bool tx_waiting;
static enum tx_kind tx_kind;

/* EC_CEC_CONTROL_* bits, each turns a feature off */
static uint8_t settings;
/* Set by the host command or console, applied in the hook task */
static uint8_t new_settings;
static bool cec_on;
static uint8_t my_la = CEC_UNREGISTERED_ADDR;
static unsigned int la_try;
static uint16_t phys_addr = PHYS_UNKNOWN;
/* The input the TV last switched to, and when */
static uint16_t tv_path = PHYS_UNKNOWN;
static uint64_t tv_path_since;
/* The last poll of the TV was not acknowledged */
static bool tv_missed;
/* The TV shows our input, as far as we know */
static bool owns_tv;
/* Physical addresses other devices reported, by logical address */
static uint16_t other_phys[NUM_LOGICAL_ADDRS];
/* Next logical address to ask for its physical address */
static int discover_next = NUM_LOGICAL_ADDRS;
/* Learning window after we turned the TV on, and its last input switch */
static bool window_open;
/* Cable moved, or learned in this window: a pick replaces the address */
static bool window_replace;
static uint16_t window_pick = PHYS_UNKNOWN;
/* Address the user moved to from a known address in the last window */
static uint16_t pending_fix = PHYS_UNKNOWN;

static void cec_tx_timeout(void);
DECLARE_DEFERRED(cec_tx_timeout);

static void cec_tx_deferred(void);
DECLARE_DEFERRED(cec_tx_deferred);

static void cec_tx_deferred(void)
{
	const struct cec_drv *drv = cec_config[CEC_PORT].drv;
	struct cec_msg *m = &txq[txq_head];
	bool sent;

	if (txq_count == 0 || tx_waiting)
		return;

	sent = drv->send(CEC_PORT, m->buf, m->len) == EC_SUCCESS;
	if (sent) {
		tx_waiting = true;
		tx_kind = m->kind;
		txq_head = (txq_head + 1) % TXQ_LEN;
		txq_count--;
		hook_call_deferred(&cec_tx_timeout_data, TX_RESULT_TIMEOUT);
		return;
	}
	hook_call_deferred(&cec_tx_deferred_data, 50 * MSEC);
}

static void cec_queue_raw(uint8_t header, const uint8_t *data, int len,
			  enum tx_kind kind)
{
	struct cec_msg *m = &txq[(txq_head + txq_count) % TXQ_LEN];

	if (!cec_on)
		return;
	if (txq_count == TXQ_LEN) {
		CPRINTS("CEC tx queue full");
		return;
	}
	m->kind = kind;
	m->buf[0] = header;
	if (len > 0)
		memcpy(&m->buf[1], data, len);
	m->len = len + 1;
	txq_count++;
	hook_call_deferred(&cec_tx_deferred_data, 0);
}

static void cec_queue(uint8_t dest, const uint8_t *data, int len)
{
	cec_queue_raw(my_la << 4 | dest, data, len, TX_MSG);
}

static bool host_on(void)
{
	return chipset_in_state(CHIPSET_STATE_ON);
}

static bool phys_known(void)
{
	return phys_addr != PHYS_UNKNOWN;
}

static bool claimed_by_other(uint16_t addr)
{
	for (int i = 0; i < NUM_LOGICAL_ADDRS; i++) {
		if (other_phys[i] == addr)
			return true;
	}
	return false;
}

/* Could be our input: not the TV, not unknown, not another device's */
static bool learnable(uint16_t addr)
{
	return addr != 0 && addr != PHYS_UNKNOWN && !claimed_by_other(addr);
}

static void send_active_source(void)
{
	const uint8_t msg[] = { CEC_MSG_ACTIVE_SOURCE, phys_addr >> 8,
				phys_addr & 0xff };

	if (!phys_known())
		return;
	cec_queue(CEC_BROADCAST_ADDR, msg, sizeof(msg));
	owns_tv = true;
}

static void report_physical_address(void)
{
	const uint8_t msg[] = { CEC_MSG_REPORT_PHYSICAL_ADDRESS, phys_addr >> 8,
				phys_addr & 0xff, DEVICE_TYPE_PLAYBACK };

	if (phys_known())
		cec_queue(CEC_BROADCAST_ADDR, msg, sizeof(msg));
}

static void cec_flash_save(void)
{
	flash_storage_update(FLASH_FLAGS_CEC_PHYS_ADDR_HI, phys_addr >> 8);
	flash_storage_update(FLASH_FLAGS_CEC_PHYS_ADDR_LO, phys_addr & 0xff);
	flash_storage_update(FLASH_FLAGS_CEC_SETTINGS, settings);
	flash_storage_commit();
}

static void phys_addr_learn(uint16_t addr)
{
	CPRINTS("CEC learned phys %04x", addr);
	phys_addr = addr;
	pending_fix = PHYS_UNKNOWN;
	report_physical_address();
	cec_flash_save();
}

static void phys_addr_forget(const char *why)
{
	if (!phys_known())
		return;
	CPRINTS("CEC forget phys %04x: %s", phys_addr, why);
	phys_addr = PHYS_UNKNOWN;
	pending_fix = PHYS_UNKNOWN;
	owns_tv = false;
	cec_flash_save();
}

/* The TV stayed on the window's pick for PICK_SETTLE */
static void cec_pick_settled(void)
{
	uint16_t pick = window_pick;
	bool confirmed = pick == phys_addr;
	bool fix_again = pick == pending_fix;
	/* A device may have reported the pick after the switch */
	bool claimed = claimed_by_other(pick);

	if (pick == PHYS_UNKNOWN || confirmed || claimed)
		return;
	if (!phys_known() || fix_again || window_replace) {
		phys_addr_learn(pick);
		window_replace = true;
		/* The TV repeats Set Stream Path until someone answers */
		if (tv_path == pick && host_on())
			send_active_source();
		return;
	}
	pending_fix = pick;
}
DECLARE_DEFERRED(cec_pick_settled);

static void cec_window_end(void)
{
	bool no_move = window_pick == PHYS_UNKNOWN || window_pick == phys_addr;

	window_open = false;
	window_replace = false;
	window_pick = PHYS_UNKNOWN;
	if (no_move)
		pending_fix = PHYS_UNKNOWN;
}
DECLARE_DEFERRED(cec_window_end);

static void close_learn_window(void)
{
	hook_call_deferred(&cec_window_end_data, -1);
	hook_call_deferred(&cec_pick_settled_data, -1);
	cec_window_end();
}

/* Ask the other logical addresses for their physical address, one by one */
static void cec_discover(void);
DECLARE_DEFERRED(cec_discover);

static void cec_discover(void)
{
	const uint8_t msg[] = { CEC_MSG_GIVE_PHYSICAL_ADDRESS };
	int la = discover_next;
	bool done = la >= NUM_LOGICAL_ADDRS;
	bool busy = txq_count > 0 || tx_waiting;
	bool skip = la == my_la;

	if (done)
		return;
	if (busy) {
		hook_call_deferred(&cec_discover_data, 50 * MSEC);
		return;
	}
	if (!skip)
		cec_queue(la, msg, sizeof(msg));
	discover_next++;
	hook_call_deferred(&cec_discover_data, 50 * MSEC);
}

static void start_discovery(void)
{
	memset(other_phys, 0xff, sizeof(other_phys));
	discover_next = 1;
	hook_call_deferred(&cec_discover_data, 0);
}

static void open_learn_window(void)
{
	window_open = true;
	window_replace = false;
	window_pick = PHYS_UNKNOWN;
	hook_call_deferred(&cec_window_end_data, LEARN_WINDOW);
	start_discovery();
}

/* The TV often switches before our next poll sees it, count that switch */
static void learn_after_replug(void)
{
	bool recent = get_time().val - tv_path_since < LEARN_WINDOW;

	open_learn_window();
	window_replace = true;
	if (recent && learnable(tv_path)) {
		window_pick = tv_path;
		hook_call_deferred(&cec_pick_settled_data, PICK_SETTLE);
	}
}

/* The TV switched its input to addr */
static void input_switched(uint8_t from, uint16_t addr)
{
	bool candidate = from == TV_ADDR && learnable(addr);
	bool ours = phys_known() && addr == phys_addr;
	bool wake = !(settings & EC_CEC_CONTROL_NO_WAKE);
	bool off = chipset_in_state(CHIPSET_STATE_ANY_OFF);
	bool suspended = chipset_in_state(CHIPSET_STATE_ANY_SUSPEND);
	bool moved = addr != tv_path;

	owns_tv = ours;
	tv_path = addr;
	if (moved) {
		tv_path_since = get_time().val;
		CPRINTS("CEC TV input %04x", addr);
	}
	/* The TV repeats the same switch every few seconds, do not restart */
	if (window_open && (candidate || ours) && addr != window_pick) {
		window_pick = addr;
		hook_call_deferred(&cec_pick_settled_data, PICK_SETTLE);
	}
	if (!ours)
		return;

	CPRINTS("CEC input selected");
	if (host_on())
		send_active_source();
	if (off && wake) {
		CPRINTS("CEC power on");
		chipset_power_on();
	}
	if (suspended && wake)
		host_set_single_event(EC_HOST_EVENT_POWER_BUTTON);
}

static void send_osd_name(uint8_t to)
{
	static const char name[] = "Framework";
	uint8_t msg[sizeof(name)] = { CEC_MSG_SET_OSD_NAME };

	memcpy(&msg[1], name, sizeof(name) - 1);
	cec_queue(to, msg, sizeof(msg));
}

static void handle_rx(const uint8_t *msg, uint8_t len)
{
	const uint8_t power[] = { CEC_MSG_REPORT_POWER_STATUS,
				  host_on() ? 0 : 1 };
	const uint8_t version[] = { CEC_MSG_CEC_VERSION, CEC_VERSION_1_4 };
	uint8_t from = msg[0] >> 4;
	uint8_t dest = msg[0] & 0xf;
	bool direct = dest == my_la && dest != CEC_BROADCAST_ADDR;
	uint8_t op;
	uint16_t addr;
	uint16_t new_addr;

	if (len < 2)
		return;
	op = msg[1];
	addr = len >= 4 ? (msg[2] << 8) | msg[3] : PHYS_UNKNOWN;
	new_addr = len >= 6 ? (msg[4] << 8) | msg[5] : PHYS_UNKNOWN;

	switch (op) {
	case CEC_MSG_ACTIVE_SOURCE:
		owns_tv = phys_known() && addr == phys_addr;
		break;
	case CEC_MSG_SET_STREAM_PATH:
		input_switched(from, addr);
		break;
	case CEC_MSG_ROUTING_CHANGE:
		input_switched(from, new_addr);
		break;
	case CEC_MSG_REPORT_PHYSICAL_ADDRESS:
		if (from == my_la)
			break;
		if (from < NUM_LOGICAL_ADDRS)
			other_phys[from] = addr;
		if (phys_known() && addr == phys_addr)
			phys_addr_forget("claimed by another device");
		break;
	case CEC_MSG_REQUEST_ACTIVE_SOURCE:
		if (owns_tv && host_on())
			send_active_source();
		break;
	case CEC_MSG_STANDBY:
		owns_tv = false;
		break;
	case CEC_MSG_FEATURE_ABORT:
		break;
	case CEC_MSG_GIVE_PHYSICAL_ADDRESS:
		if (direct)
			report_physical_address();
		break;
	case CEC_MSG_GIVE_DEVICE_POWER_STATUS:
		if (direct)
			cec_queue(from, power, sizeof(power));
		break;
	case CEC_MSG_GIVE_OSD_NAME:
		if (direct)
			send_osd_name(from);
		break;
	case CEC_MSG_GET_CEC_VERSION:
		if (direct)
			cec_queue(from, version, sizeof(version));
		break;
	default: {
		const uint8_t abort[] = { CEC_MSG_FEATURE_ABORT, op,
					  ABORT_UNRECOGNIZED };

		if (direct)
			cec_queue(from, abort, sizeof(abort));
		break;
	}
	}
}

static void cec_rx_deferred(void)
{
	struct cec_msg m;

	while (k_msgq_get(&cec_rxq, &m, K_NO_WAIT) == 0)
		handle_rx(m.buf, m.len);
}
DECLARE_DEFERRED(cec_rx_deferred);

void board_cec_rx(int port, const uint8_t *msg, uint8_t msg_len)
{
	struct cec_msg m = { .len = MIN(msg_len, MAX_CEC_MSG_LEN) };

	memcpy(m.buf, msg, m.len);
	if (k_msgq_put(&cec_rxq, &m, K_NO_WAIT))
		CPRINTS("CEC rx queue full");
	hook_call_deferred(&cec_rx_deferred_data, 0);
}

/* The driver ACKs its own address, and 15 is also the broadcast address */
static int set_logical_addr(uint8_t la)
{
	uint8_t drv_la = la == CEC_UNREGISTERED_ADDR ? CEC_INVALID_ADDR : la;

	my_la = la;
	return cec_config[CEC_PORT].drv->set_logical_addr(CEC_PORT, drv_la);
}

static void la_claim(uint8_t la)
{
	set_logical_addr(la);
	report_physical_address();
	/* EC reset or CEC turned on with the host running */
	if (host_on())
		open_learn_window();
}

/* Poll the next playback address from itself. An ACK means it is taken. */
static void la_poll_next(void)
{
	uint8_t la = playback_las[la_try];

	cec_queue_raw(la << 4 | la, NULL, 0, TX_LA_POLL);
}

static void la_poll_done(bool taken)
{
	bool last = la_try == ARRAY_SIZE(playback_las) - 1;

	if (!taken) {
		la_claim(playback_las[la_try]);
		return;
	}
	if (last) {
		la_claim(CEC_UNREGISTERED_ADDR);
		return;
	}
	la_try++;
	la_poll_next();
}

/* No result from the driver: retry an address poll, drop anything else */
static void cec_tx_timeout(void)
{
	bool la_poll = tx_kind == TX_LA_POLL;

	tx_waiting = false;
	tx_kind = TX_MSG;
	if (la_poll)
		la_poll_next();
	hook_call_deferred(&cec_tx_deferred_data, 0);
}

static void tx_result(bool acked)
{
	enum tx_kind kind = tx_kind;
	bool tv_poll = kind == TX_TV_POLL;
	/* The TV answers again after a missed poll: cable moved */
	bool back = tv_poll && acked && tv_missed;

	/* A late result after the timeout, or a send by the AP */
	if (!tx_waiting)
		return;
	hook_call_deferred(&cec_tx_timeout_data, -1);
	tx_waiting = false;
	tx_kind = TX_MSG;
	if (tv_poll)
		tv_missed = !acked;
	if (kind == TX_LA_POLL)
		la_poll_done(acked);
	if (back)
		CPRINTS("CEC TV back");
	if (back && host_on())
		learn_after_replug();
	hook_call_deferred(&cec_tx_deferred_data, 0);
}

static void cec_tx_result_deferred(void)
{
	bool acked;

	while (k_msgq_get(&cec_tx_results, &acked, K_NO_WAIT) == 0)
		tx_result(acked);
}
DECLARE_DEFERRED(cec_tx_result_deferred);

void board_cec_tx_done(int port, bool acked)
{
	k_msgq_put(&cec_tx_results, &acked, K_NO_WAIT);
	hook_call_deferred(&cec_tx_result_deferred_data, 0);
}

static void cec_suspend_settled(void);
DECLARE_DEFERRED(cec_suspend_settled);

static void cec_host_on(void)
{
	const uint8_t msg[] = { CEC_MSG_IMAGE_VIEW_ON };
	bool tv_on = !(settings & EC_CEC_CONTROL_NO_TV_ON);

	hook_call_deferred(&cec_suspend_settled_data, -1);
	if (!cec_on)
		return;
	open_learn_window();
	if (!tv_on)
		return;
	cec_queue(TV_ADDR, msg, sizeof(msg));
	owns_tv = true;
	send_active_source();
}
DECLARE_HOOK(HOOK_CHIPSET_RESUME, cec_host_on, HOOK_PRIO_DEFAULT);

static void tv_standby(bool allowed)
{
	const uint8_t msg[] = { CEC_MSG_STANDBY };

	CPRINTS("CEC host off, TV %s", owns_tv ? "ours" : "not ours");
	if (!owns_tv || !allowed)
		return;
	cec_queue(TV_ADDR, msg, sizeof(msg));
	owns_tv = false;
}

static void cec_suspend_settled(void)
{
	bool suspended = chipset_in_state(CHIPSET_STATE_ANY_SUSPEND);

	if (suspended)
		tv_standby(!(settings & EC_CEC_CONTROL_NO_TV_OFF_SUSPEND));
}

static void cec_host_suspend(void)
{
	close_learn_window();
	hook_call_deferred(&cec_suspend_settled_data, SUSPEND_SETTLE);
}
DECLARE_HOOK(HOOK_CHIPSET_SUSPEND, cec_host_suspend, HOOK_PRIO_DEFAULT);

static void cec_host_shutdown(void)
{
	close_learn_window();
	hook_call_deferred(&cec_suspend_settled_data, -1);
	tv_standby(!(settings & EC_CEC_CONTROL_NO_TV_OFF_SHUTDOWN));
}
DECLARE_HOOK(HOOK_CHIPSET_SHUTDOWN, cec_host_shutdown, HOOK_PRIO_DEFAULT);

/* A header only message to the TV. No ACK means the cable or TV is gone. */
static void cec_poll_tv(void);
DECLARE_DEFERRED(cec_poll_tv);

static void cec_poll_tv(void)
{
	if (!cec_on)
		return;
	if (txq_count == 0)
		cec_queue_raw(my_la << 4 | TV_ADDR, NULL, 0, TX_TV_POLL);
	hook_call_deferred(&cec_poll_tv_data, POLL_INTERVAL);
}

static void cec_policy_on(void)
{
	const struct cec_drv *drv = cec_config[CEC_PORT].drv;

	cec_on = set_logical_addr(CEC_UNREGISTERED_ADDR) == EC_SUCCESS &&
		 drv->set_enable(CEC_PORT, 1) == EC_SUCCESS;
	CPRINTS("CEC policy %s, phys %04x", cec_on ? "on" : "failed",
		phys_addr);
	if (!cec_on)
		return;
	la_try = 0;
	tv_missed = false;
	la_poll_next();
	hook_call_deferred(&cec_poll_tv_data, POLL_INTERVAL);
}

static void cec_policy_off(void)
{
	cec_on = false;
	txq_count = 0;
	tx_waiting = false;
	tx_kind = TX_MSG;
	hook_call_deferred(&cec_tx_timeout_data, -1);
	owns_tv = false;
	close_learn_window();
	hook_call_deferred(&cec_poll_tv_data, -1);
	hook_call_deferred(&cec_discover_data, -1);
	cec_config[CEC_PORT].drv->set_enable(CEC_PORT, 0);
	CPRINTS("CEC policy off");
}

/* Bring the bus up or release it to match EC_CEC_CONTROL_OFF */
static void cec_apply_settings(void)
{
	bool want_on = !(settings & EC_CEC_CONTROL_OFF);

	if (want_on && !cec_on)
		cec_policy_on();
	if (!want_on && cec_on)
		cec_policy_off();
}

static void cec_policy_enable(void)
{
	int hi = flash_storage_get(FLASH_FLAGS_CEC_PHYS_ADDR_HI);
	int lo = flash_storage_get(FLASH_FLAGS_CEC_PHYS_ADDR_LO);

	/* Flash defaults to 0, and 0.x.x.x is the TV */
	if (hi > 0)
		phys_addr = hi << 8 | lo;
	settings = flash_storage_get(FLASH_FLAGS_CEC_SETTINGS) &
		   EC_CEC_CONTROL_MASK;
	cec_apply_settings();
}
DECLARE_DEFERRED(cec_policy_enable);

static void cec_policy_init(void)
{
	/* After cec_init, which runs at HOOK_PRIO_LAST */
	hook_call_deferred(&cec_policy_enable_data, 500 * MSEC);
}
DECLARE_HOOK(HOOK_INIT, cec_policy_init, HOOK_PRIO_DEFAULT);

static void cec_settings_deferred(void)
{
	settings = new_settings;
	cec_apply_settings();
	cec_flash_save();
}
DECLARE_DEFERRED(cec_settings_deferred);

static void cec_forget_deferred(void)
{
	phys_addr_forget("host request");
}
DECLARE_DEFERRED(cec_forget_deferred);

static enum ec_status hc_cec_control(struct host_cmd_handler_args *args)
{
	const struct ec_params_cec_control *p = args->params;
	struct ec_response_cec_control *r = args->response;
	bool set = p->cmd == EC_CEC_CONTROL_SET;
	bool forget = p->cmd == EC_CEC_CONTROL_FORGET;
	bool bad_cmd = p->cmd > EC_CEC_CONTROL_FORGET;
	bool bad_bits = set && (p->settings & ~EC_CEC_CONTROL_MASK);

	if (bad_cmd || bad_bits)
		return EC_RES_INVALID_PARAM;
	if (set) {
		new_settings = p->settings;
		hook_call_deferred(&cec_settings_deferred_data, 0);
	}
	if (forget)
		hook_call_deferred(&cec_forget_deferred_data, 0);

	r->phys_addr = forget ? PHYS_UNKNOWN : phys_addr;
	r->settings = set ? p->settings : settings;
	args->response_size = sizeof(*r);
	return EC_RES_SUCCESS;
}
DECLARE_HOST_COMMAND(EC_CMD_CEC_CONTROL, hc_cec_control, EC_VER_MASK(0));

static int cmd_cec_policy(int argc, const char **argv)
{
	bool set = argc == 3 && !strcasecmp(argv[1], "set");
	bool forget = argc == 2 && !strcasecmp(argv[1], "forget");
	char *e;
	int v;

	if (argc > 1 && !set && !forget)
		return EC_ERROR_PARAM1;
	if (set) {
		v = strtoi(argv[2], &e, 0);
		if (*e || v < 0 || (v & ~EC_CEC_CONTROL_MASK))
			return EC_ERROR_PARAM2;
		new_settings = v;
		hook_call_deferred(&cec_settings_deferred_data, 0);
	}
	if (forget)
		hook_call_deferred(&cec_forget_deferred_data, 0);

	ccprintf("settings 0x%02x, CEC %s, LA %d, phys %04x, TV %s\n", settings,
		 cec_on ? "on" : "off", my_la, phys_addr,
		 owns_tv ? "ours" : "not ours");
	return EC_SUCCESS;
}
DECLARE_CONSOLE_COMMAND(cecpolicy, cmd_cec_policy, "[set <bits> | forget]",
			"HDMI CEC policy, set bits turn features off");
