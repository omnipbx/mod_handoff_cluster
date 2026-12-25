/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 2.0 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either expressed or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * FreeSWITCH Modular Media Switching Software Library / Soft-Soft Application
 *
 * hc_dhac.c -- mod_handoff_cluster <-> libdhac bridge (migration step 5b-2)
 *
 * libdhac is now the authoritative cluster engine:
 *   - the module keeps only I/O (sockets) and drives the library through
 *     dhac_engine_on_packet() / dhac_engine_tick();
 *   - the library emits datagrams through the send_udp callback (real send);
 *   - after every tick the library state is mirrored into hc_globals so the
 *     existing CLI/event code keeps working;
 *   - a peer cache (hc_globals.peers) is refreshed from dhac_ctx_get_peers();
 *   - the former hc_membership / hc_handshake / hc_markers entry points are
 *     provided as thin shims backed by the library getters.
 */

#include "hc_dhac.h"

#include <string.h>
#include <dhac_wire.h>

static dhac_ctx_t *hc_dhac_ctx = NULL;
static switch_mutex_t *hc_dhac_lock = NULL;
static volatile int hc_dhac_live = 0;

static uint64_t hc_dhac_last_diverge_ms = 0;

/*
 * Last maintenance intent pushed into the engine (-1 = never). The module owns
 * the operator intent (anchor file + CLI); libdhac owns the state machine. We
 * forward the intent on change so the engine enters/leaves MAINTENANCE (the
 * engine does not read the anchor itself).
 */
static int hc_dhac_maint_pushed = -1;

/*
 * Last quarantine intent pushed into the engine (-1 = never). Same contract as
 * maintenance: the module owns the operator intent (anchor + CLI), libdhac owns
 * the state machine and never reads the anchor itself.
 */
static int hc_dhac_quar_pushed = -1;

/* ------------------------------------------------------------------------- */
/* Async event queue (step 5c)                                                */
/* ------------------------------------------------------------------------- */
/*
 * libdhac fires on_event/on_failover_consider from inside dhac_engine_tick(),
 * i.e. while hc_dhac_lock is held. Firing ESL events or running state-actions
 * there would execute host callbacks under the engine lock. Instead the
 * callbacks only enqueue a small record; the tick thread drains the queue
 * AFTER releasing hc_dhac_lock, so switch_event_fire() and the state-action /
 * takeover bindings run outside the engine lock.
 */
typedef struct hc_dhac_evq_item {
	int                 kind;      /* 0 = event, 1 = failover-consider */
	dhac_event_type_t   type;
	dhac_state_t        old_state;
	dhac_state_t        new_state;
	uint32_t            epoch;
	uint32_t            tenure;
	char                assignment[DHAC_HASH_HEX_LEN];
	char                peer_uuid[64];
	uint32_t            peer_node_id;
	int64_t             skew_delta_ms;
	uint64_t            skew_bound_ms;
	int                 skew_pct;
	char                reason[64];
	dhac_redist_result_t redist;
} hc_dhac_evq_item_t;

#define HC_DHAC_EVQ_MAX 128
static hc_dhac_evq_item_t hc_dhac_evq[HC_DHAC_EVQ_MAX];
static int hc_dhac_evq_head = 0;
static int hc_dhac_evq_tail = 0;
static int hc_dhac_evq_count = 0;
static uint64_t hc_dhac_evq_drops = 0;
static switch_mutex_t *hc_dhac_evq_lock = NULL;

static void hc_dhac_evq_push(const hc_dhac_evq_item_t *it)
{
	if (!hc_dhac_evq_lock) {
		return;
	}
	switch_mutex_lock(hc_dhac_evq_lock);
	if (hc_dhac_evq_count >= HC_DHAC_EVQ_MAX) {
		hc_dhac_evq_drops++;
	} else {
		hc_dhac_evq[hc_dhac_evq_tail] = *it;
		hc_dhac_evq_tail = (hc_dhac_evq_tail + 1) % HC_DHAC_EVQ_MAX;
		hc_dhac_evq_count++;
	}
	switch_mutex_unlock(hc_dhac_evq_lock);
}

/* ------------------------------------------------------------------------- */
/* Logging                                                                   */
/* ------------------------------------------------------------------------- */

static void hc_dhac_log_cb(void *ud, dhac_log_level_t level, const char *msg)
{
	switch_log_level_t sl = SWITCH_LOG_DEBUG;

	(void)ud;
	/* `debug off` suppresses the engine's DEBUG chatter; INFO and above pass. */
	if (level == DHAC_LOG_DEBUG && !hc_globals.debug) {
		return;
	}
	switch (level) {
	case DHAC_LOG_INFO:    sl = SWITCH_LOG_INFO; break;
	case DHAC_LOG_NOTICE:  sl = SWITCH_LOG_NOTICE; break;
	case DHAC_LOG_WARNING: sl = SWITCH_LOG_WARNING; break;
	case DHAC_LOG_ERROR:   sl = SWITCH_LOG_ERROR; break;
	case DHAC_LOG_CRIT:    sl = SWITCH_LOG_CRIT; break;
	default:               sl = SWITCH_LOG_DEBUG; break;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, sl, "HAC/dhac: %s\n", msg);
}

/* ------------------------------------------------------------------------- */
/* debug raw: decode+log every pulse on the wire (spec 13.3, `debug raw`)      */
/* ------------------------------------------------------------------------- */

static void hc_dhac_hex8(const uint8_t *b, char out[17])
{
	static const char hx[] = "0123456789abcdef";
	int i;

	for (i = 0; i < 8; i++) {
		out[i * 2] = hx[b[i] >> 4];
		out[i * 2 + 1] = hx[b[i] & 0x0f];
	}
	out[16] = '\0';
}

/*
 * Decode with the same public codec the receiver uses (key == NULL => structure
 * only, MAC not verified). Called from the I/O callbacks, which is where the
 * module sees the actual wire bytes now that libdhac owns the codec.
 */
static void hc_dhac_dump_pulse(const char *dir, const uint8_t *buf, size_t len)
{
	dhac_pulse_t p;
	char ah[17], ak[17];

	if (!hc_globals.dump_pulse || !buf || len < 4) {
		return;
	}
	memset(&p, 0, sizeof(p));
	if (dhac_pulse_decode(buf, len, NULL, 0, &p) != DHAC_PULSE_OK) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
						  "HAC/dhac[%s]: len=%zu (undecodable: magic=%02x%02x ver=%u)\n",
						  dir, len, buf[0], buf[1], buf[2]);
		return;
	}
	hc_dhac_hex8(p.f.assignment_hash, ah);
	hc_dhac_hex8(p.f.ack, ak);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
		"HAC/dhac[%s]: type=0x%02x hs=%u role=%u node_id=%08x epoch=%u seq=%u "
		"tenure=%u ts=%llu ah=%s ack=%s ext=%u\n",
		dir, p.f.msg_type, p.f.hs_state, p.f.role, p.f.node_id, p.f.epoch,
		p.f.seq, p.f.tenure, (unsigned long long)p.f.ts, ah, ak,
		(unsigned)p.ext_len);
}

/* ------------------------------------------------------------------------- */
/* send_udp: real emit on the module sockets (channel 0=cluster, 1=observer) */
/* ------------------------------------------------------------------------- */

/*
 * Cache of resolved destination addresses. It must comfortably exceed the
 * largest stable working set (cluster members + observer/proxy recipients +
 * multicast groups): DHAC_MAX_NODES (64) slots plus proxy/observer peers. A
 * miss allocates a switch_sockaddr_t from the module pool and the previous
 * entry cannot be freed, so if the working set were larger than the cache every
 * round-robin pass would leak (FIFO eviction => a miss on every access).
 * hc_dhac_addrs_preseed() fills the cache once at engine start / reload so the
 * runtime send path always hits.
 */
#define HC_DHAC_ADDR_CACHE (DHAC_MAX_NODES * 3 + 8)

struct hc_dhac_addr {
	char ip[64];
	uint16_t port;
	int channel;
	switch_sockaddr_t *sa;
};

static struct hc_dhac_addr hc_dhac_addrs[HC_DHAC_ADDR_CACHE];
static int hc_dhac_addr_n = 0;

static switch_sockaddr_t *hc_dhac_resolve(const char *ip, uint16_t port, int channel)
{
	int i;

	if (zstr(ip)) {
		return NULL;
	}
	for (i = 0; i < hc_dhac_addr_n; i++) {
		if (hc_dhac_addrs[i].port == port && hc_dhac_addrs[i].channel == channel &&
			!strcmp(hc_dhac_addrs[i].ip, ip)) {
			return hc_dhac_addrs[i].sa;
		}
	}
	if (hc_dhac_addr_n >= HC_DHAC_ADDR_CACHE) {
		hc_dhac_addr_n = 0;   /* simple reset: the set is tiny and stable */
	}
	{
		struct hc_dhac_addr *e = &hc_dhac_addrs[hc_dhac_addr_n];

		if (switch_sockaddr_info_get(&e->sa, ip, SWITCH_UNSPEC, (switch_port_t)port,
									 0, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
			return NULL;
		}
		switch_copy_string(e->ip, ip, sizeof(e->ip));
		e->port = port;
		e->channel = channel;
		hc_dhac_addr_n++;
		return e->sa;
	}
}

/*
 * Resolve every configured destination once, at engine start / reload, so the
 * hot send path (hc_dhac_resolve) only ever hits the cache and never allocates
 * a new pool object per packet. Mirrors exactly the addresses the engine sends
 * to: cluster members + cluster multicast (channel 0) and observer/proxy
 * recipients + observer multicast (channel 1).
 */
void hc_dhac_addrs_preseed(void)
{
	hc_config_t *c = &hc_globals.config;
	hc_member_t *m;
	hc_proxy_member_t *pm;

	for (m = c->members; m; m = m->next) {
		if (!zstr(m->node_ip)) {
			hc_dhac_resolve(m->node_ip, (uint16_t)c->port, 0);
		}
	}
	for (pm = c->proxy.members; pm; pm = pm->next) {
		if (!zstr(pm->node_ip)) {
			hc_dhac_resolve(pm->node_ip, (uint16_t)c->proxy.port, 1);
		}
	}
	if (!c->unicast_only && !zstr(c->multicast_address)) {
		hc_dhac_resolve(c->multicast_address, (uint16_t)c->port, 0);
	}
	if (c->proxy.enabled && !c->proxy.unicast_only &&
		!zstr(c->proxy.multicast_address)) {
		hc_dhac_resolve(c->proxy.multicast_address, (uint16_t)c->proxy.port, 1);
	}
}

static int hc_dhac_send_cb(void *ud, int channel, const char *dst_ip,
						   uint16_t dst_port, const uint8_t *buf, size_t len)
{
	switch_socket_t *sock;
	switch_sockaddr_t *sa;
	size_t sent = len;

	(void)ud;

	if (!hc_dhac_live) {
		return 0;
	}

	sock = (channel == 1) ? hc_globals.proxy_sock : hc_globals.sock;
	if (!sock) {
		return -1;
	}
	sa = hc_dhac_resolve(dst_ip, dst_port, channel);
	if (!sa) {
		return -1;
	}
	hc_dhac_dump_pulse("tx", buf, len);
	if (switch_socket_sendto(sock, sa, 0, (void *)buf, &sent) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}
	/*
	 * The engine owns the send path now; refresh the module's publish
	 * telemetry here so `status` still shows when the last PULSE / PROBE went
	 * out. msg_type is byte 3 of the v3 envelope (hc_pulse.h == dhac_wire.h).
	 */
	if (channel == 0 && len >= 4) {
		uint64_t now = hc_mono_ms();

		if (buf[3] == HC_MSG_PULSE) {
			hc_globals.last_pulse_ms = now;
		} else if (buf[3] == HC_MSG_PROBE_REQ || buf[3] == HC_MSG_STATE_REQ) {
			hc_globals.last_probe_sent_ms = now;
		}
	}
	return (int)sent;
}

/* ------------------------------------------------------------------------- */
/* Local metrics / endpoints (consumed when the library builds a pulse)       */
/* ------------------------------------------------------------------------- */

static void hc_dhac_get_metrics_cb(void *ud, dhac_metrics_t *out)
{
	(void)ud;
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->cpu_idle_pct = hc_globals.load_idle_pct;
	out->load_units = hc_globals.local_sessions;
	out->capacity_limit = hc_globals.load_session_limit;
	out->has_load_units = 1;
}

static int hc_dhac_get_endpoints_cb(void *ud, dhac_endpoint_t *out_eps, int max_eps)
{
	int i;
	int n = 0;

	(void)ud;
	if (!out_eps || max_eps <= 0) {
		return 0;
	}
	/* the subs thread publishes the cache under the same mutex */
	switch_mutex_lock(hc_globals.mutex);
	for (i = 0; i < (int)hc_globals.local_sub_count && n < max_eps; i++) {
		hc_dest_sub_t *s = &hc_globals.local_subs[i];
		dhac_endpoint_t *e = &out_eps[n];

		memset(e, 0, sizeof(*e));
		switch_copy_string(e->name, s->profile, sizeof(e->name));
		switch_copy_string(e->uri, s->uri, sizeof(e->uri));
		switch_copy_string(e->bind_uri, s->bind_uri, sizeof(e->bind_uri));
		switch_copy_string(e->ws_uri, s->ws_bind_uri, sizeof(e->ws_uri));
		switch_copy_string(e->wss_uri, s->wss_bind_uri, sizeof(e->wss_uri));
		n++;
	}
	switch_mutex_unlock(hc_globals.mutex);
	return n;
}

/* ------------------------------------------------------------------------- */
/* Events: 5b-2 mirrors state only. The async ESL dispatch is step 5c.       */
/* ------------------------------------------------------------------------- */

static void hc_dhac_on_event_cb(void *ud, const dhac_event_t *ev)
{
	hc_dhac_evq_item_t it;

	(void)ud;
	if (!ev) {
		return;
	}
	memset(&it, 0, sizeof(it));
	it.kind = 0;
	it.type = ev->type;
	it.old_state = ev->old_state;
	it.new_state = ev->new_state;
	it.epoch = ev->epoch;
	it.tenure = ev->tenure;
	switch_copy_string(it.assignment, ev->assignment_hash, sizeof(it.assignment));
	switch_copy_string(it.peer_uuid, ev->peer_uuid, sizeof(it.peer_uuid));
	it.peer_node_id = ev->peer_node_id;
	it.skew_delta_ms = ev->skew_delta_ms;
	it.skew_bound_ms = ev->skew_bound_ms;
	it.skew_pct = ev->skew_pct;
	switch_copy_string(it.reason, ev->reason, sizeof(it.reason));
	it.redist = ev->redist;
	hc_dhac_evq_push(&it);
}

static void hc_dhac_on_failover_cb(void *ud, const char *dead_uuid,
								   const dhac_redist_result_t *redist)
{
	hc_dhac_evq_item_t it;

	(void)ud;
	if (!redist) {
		return;
	}
	memset(&it, 0, sizeof(it));
	it.kind = 1;
	switch_copy_string(it.peer_uuid, dead_uuid ? dead_uuid : "", sizeof(it.peer_uuid));
	it.redist = *redist;
	hc_dhac_evq_push(&it);
}

/* Dispatch one drained record OUTSIDE the engine lock (step 5c). */
static void hc_dhac_dispatch(const hc_dhac_evq_item_t *it)
{
	if (it->kind == 1) {
		/*
		 * Session-transfer launch (spec 10/11). libdhac already ran formulaV2
		 * for this dead MASTER; the DB claim in mod_handoff_takeover is the
		 * arbiter.   - Case A (single): the slot was refilled by a promoted
		 * SLAVE or a single candidate -- ONLY the designated node acts. If the
		 * share is capped below the whole slot (safe_capacity) it goes out as a
		 * quota'd multi marker, otherwise as a full single marker.
		 *   - Case B (multi): every MASTER with a positive share acts with its
		 *     own `takeover <uuid> <quota>`; several nodes may take the whole
		 *     slot -- the claim serialises them (first wins).
		 */
		const char *self = hc_globals.switchs_uuid;
		uint32_t node_id = 0;
		hc_member_t *m;

		/* the failover-consider record carries no node id; resolve it */
		if ((m = hc_member_find(it->peer_uuid))) {
			node_id = m->node_id;
		}

		/* announce the computed share even when this node takes nothing */
		hc_event_redistribution(it->peer_uuid,
								it->redist.single ? "single" : "multi",
								it->redist.quota_self, it->redist.total,
								it->redist.unallocated, it->redist.candidates);

		if (it->redist.single) {
			if (zstr(it->redist.single_uuid) ||
				strcmp(it->redist.single_uuid, self)) {
				return;   /* another node takes the slot */
			}
			if (it->redist.quota_self > 0 &&
				it->redist.quota_self < it->redist.total) {
				/* safe_capacity capped the share: quota'd multi marker */
				if (hc_dead_master_add(it->peer_uuid, node_id,
									   HC_TLV_RECOVERYS_FROM,
									   it->redist.quota_self)) {
					hc_takeover_launch(it->peer_uuid, HC_TLV_RECOVERYS_FROM,
									   it->redist.quota_self);
				}
			} else {
				/* full slot: single marker, no quota (takeover <src>) */
				if (hc_dead_master_add(it->peer_uuid, node_id,
									   HC_TLV_RECOVERY_FROM,
									   it->redist.total)) {
					hc_takeover_launch(it->peer_uuid, HC_TLV_RECOVERY_FROM, 0);
				}
			}
			return;
		}
		if (it->redist.quota_self > 0) {
			if (hc_dead_master_add(it->peer_uuid, node_id,
								   HC_TLV_RECOVERYS_FROM, it->redist.quota_self)) {
				hc_takeover_launch(it->peer_uuid, HC_TLV_RECOVERYS_FROM,
								   it->redist.quota_self);
			}
		}
		return;
	}
	switch (it->type) {
	case DHAC_EV_STATE_CHANGE:
		hc_globals.state = (hc_state_t)it->new_state;
		hc_event_state((hc_state_t)it->old_state, (hc_state_t)it->new_state,
					   it->assignment);
		hc_state_action_transition((hc_state_t)it->old_state,
								   (hc_state_t)it->new_state);
		break;
	case DHAC_EV_ROLE_CHANGED:
		hc_event_role((hc_state_t)it->new_state, it->epoch, it->assignment, 0, 0);
		break;
	case DHAC_EV_NODE_DEAD:
		/*
		 * DEAD is a derived FD view. The recovery marker (dead_masters[]) is
		 * created by the failover-consider path (kind == 1), not here; this
		 * only announces the transition to ESL consumers.
		 */
		hc_event_node_dead(it->peer_uuid, it->peer_node_id);
		break;
	case DHAC_EV_SKEW:
		hc_event_skew(it->peer_uuid, it->peer_node_id, it->skew_delta_ms,
					  it->skew_bound_ms, it->skew_pct, 0);
		break;
	case DHAC_EV_MAINTENANCE_ON:
		hc_event_maintenance_on();
		break;
	case DHAC_EV_MAINTENANCE_OFF:
		hc_event_maintenance_off();
		break;
	case DHAC_EV_RECOVERY_FROM:
		hc_event_recovery_from("declare", it->peer_uuid, it->epoch, 0, "-");
		break;
	case DHAC_EV_RECOVERYS_FROM:
		hc_event_recoverys_from("declare", it->peer_uuid, 1, it->epoch);
		break;
	case DHAC_EV_RECOVERY_FINISH:
		/* the engine finished this recovery: withdraw the local marker too */
		hc_dead_master_remove(it->peer_uuid);
		hc_event_recovery_finish(it->peer_uuid, "-", 0);
		break;
	case DHAC_EV_REJOIN:
		hc_event_rejoin("rejoin", it->peer_uuid);
		break;
	case DHAC_EV_SAFE_MODE:
		hc_event_safe_mode(it->reason);
		break;
	case DHAC_EV_QUARANTINE_ON:
		hc_event_quarantine("on", it->reason);
		break;
	case DHAC_EV_QUARANTINE_OFF:
		hc_event_quarantine("off", it->reason);
		break;
	case DHAC_EV_REDISTRIBUTION:
		hc_event_redistribution(it->redist.single_uuid,
								it->redist.single ? "single" : "multi",
								it->redist.quota_self, it->redist.total,
								it->redist.unallocated, it->redist.candidates);
		break;
	default:
		break;
	}
}

static void hc_dhac_evq_drain(void)
{
	for (;;) {
		hc_dhac_evq_item_t it;
		int have = 0;

		if (!hc_dhac_evq_lock) {
			return;
		}
		switch_mutex_lock(hc_dhac_evq_lock);
		if (hc_dhac_evq_count > 0) {
			it = hc_dhac_evq[hc_dhac_evq_head];
			hc_dhac_evq_head = (hc_dhac_evq_head + 1) % HC_DHAC_EVQ_MAX;
			hc_dhac_evq_count--;
			have = 1;
		}
		switch_mutex_unlock(hc_dhac_evq_lock);
		if (!have) {
			break;
		}
		hc_dhac_dispatch(&it);
	}
}

static void hc_dhac_on_recovery_batch_cb(void *ud, const dhac_recovery_batch_t *batch)
{
	(void)ud;
	if (!hc_globals.debug || !batch) {
		return;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					  "HAC/dhac: recovery-batch count=%d single=%d\n",
					  batch->count, batch->is_single);
}

/* ------------------------------------------------------------------------- */
/* Config mapping                                                            */
/* ------------------------------------------------------------------------- */

int hc_dhac_config_build(dhac_config_t *out)
{
	hc_config_t *c = &hc_globals.config;
	hc_member_t *m;
	hc_proxy_member_t *pm;
	int k;

	if (!out) {
		return -1;
	}

	dhac_config_init_defaults(out);
	out->abi_version = DHAC_ABI_VERSION;
	out->struct_size = sizeof(dhac_config_t);
	out->node_mode = DHAC_NODE_MEMBER;

	/* identity */
	switch_copy_string(out->self_uuid, hc_globals.switchs_uuid, sizeof(out->self_uuid));
	switch_copy_string(out->self_ip, hc_globals.iface_ip, sizeof(out->self_ip));
	switch_copy_string(out->self_hostname, hc_globals.hostname, sizeof(out->self_hostname));

	/* spec 300: TopoID + node kind, carried in every codec-0x30 pulse (TOPO TLV) */
	out->topo = c->topo;
	out->topo_type = c->topo_type;

	/* transport */
	switch_copy_string(out->group_name, c->group_name ? c->group_name : "",
					   sizeof(out->group_name));
	out->port = (uint16_t)c->port;
	out->unicast_only = c->unicast_only;
	if (c->multicast_address) {
		switch_copy_string(out->multicast_address, c->multicast_address,
						   sizeof(out->multicast_address));
	}
	out->ttl = c->ttl;

	/* consensus */
	out->desired_masters = c->desired_masters;
	out->min_slaves = c->min_slaves;
	out->redistribute_threshold = c->redistribute_threshold;

	/* timers */
	out->heartbeat_interval = c->heartbeat_interval;
	out->failure_threshold = c->failure_threshold;
	out->probe_count = c->probe_count;
	out->probe_interval = c->probe_interval;
	out->tick_interval = c->tick_interval;
	out->anti_flapping = c->anti_flapping;
	out->anti_flapping_threshold = c->anti_flapping_threshold;
	out->flapping_hold = c->flapping_hold;
	out->rejoin_cooldown_wait = c->rejoin_cooldown_wait;
	out->rejoin_master_cooldown = c->rejoin_master_cooldown;
	out->rejoin_finish_timeout = c->rejoin_finish_timeout;
	out->self_drain_timeout = c->self_drain_timeout;
	out->takeover_ttl = c->takeover_ttl;
	out->metrics_interval = c->session_interval;
	out->start_election_timeout = c->start_election_timeout;
	out->t_confirm = c->t_confirm;
	out->t_grace = c->t_grace;
	out->session_interval = c->session_interval;

	/* time and security */
	out->skew_bound = c->skew_bound;
	out->skew_safe_mode = c->skew_safe_mode;
	if (c->security_key) {
		switch_copy_string(out->security_key, c->security_key, sizeof(out->security_key));
	}
	out->fd_params_in_key = c->fd_params_in_key;

	/* observer (second send profile / proxy) */
	out->observer.enabled = c->proxy.enabled;
	out->observer.port = (uint16_t)c->proxy.port;
	out->observer.interval_ms = c->proxy.interval;
	out->observer.setid = (uint8_t)c->proxy.setid;
	if (c->proxy.key) {
		switch_copy_string(out->observer.security_key, c->proxy.key,
						   sizeof(out->observer.security_key));
	}
	k = 0;
	for (pm = c->proxy.members; pm && k < DHAC_MAX_NODES; pm = pm->next) {
		if (pm->node_ip) {
			switch_copy_string(out->observer.targets[k].node_ip, pm->node_ip,
							   sizeof(out->observer.targets[k].node_ip));
			out->observer.targets[k].port = 0;
			k++;
		}
	}
	out->observer.target_count = k;
	/* multicast observer profile (proxy): group address + TTL */
	out->observer_unicast_only = c->proxy.unicast_only;
	out->observer_ttl = c->proxy.ttl;
	if (c->proxy.multicast_address) {
		switch_copy_string(out->observer_multicast_address,
						   c->proxy.multicast_address,
						   sizeof(out->observer_multicast_address));
	}

	/*
	 * Boot identity / nonce epoch. libdhac uses boot_nonce both to derive
	 * boot_id (replay-guard namespace) and as the boot epoch inside the
	 * encrypted-v3 nonce. The envelope accepts a sender restart only when its
	 * boot is STRICTLY GREATER than the last one seen, so boot_nonce must be
	 * monotonic across restarts of the same node, not merely unique.
	 *
	 * Use the wall clock (ms since epoch, monotonic across process restarts
	 * barring an NTP step backwards) shifted left, plus a per-process sequence
	 * to disambiguate create/reload within the same millisecond. This keeps the
	 * value strictly increasing across restarts without any on-disk state.
	 */
	{
		static uint32_t hc_boot_seq;

		out->boot_nonce = (hc_wall_ms() << 20) |
			(uint64_t)(++hc_boot_seq & 0xFFFFFu);
	}

	/* members */
	k = 0;
	for (m = c->members; m && k < DHAC_MAX_NODES; m = m->next) {
		if (m->switchs_uuid) {
			switch_copy_string(out->members[k].node_uuid, m->switchs_uuid,
							   sizeof(out->members[k].node_uuid));
		}
		if (m->node_ip) {
			switch_copy_string(out->members[k].node_ip, m->node_ip,
							   sizeof(out->members[k].node_ip));
		}
		if (m->hostname) {
			switch_copy_string(out->members[k].hostname, m->hostname,
							   sizeof(out->members[k].hostname));
		}
		out->members[k].port = 0;
		k++;
	}
	out->member_count = k;

	return 0;
}

/* ------------------------------------------------------------------------- */
/* Mirror libdhac state into hc_globals + peer cache                          */
/* ------------------------------------------------------------------------- */

static void hc_dhac_peers_update(const dhac_peer_view_t *pv, int n, uint64_t now)
{
	int i;

	if (!hc_globals.peers) {
		return;
	}

	switch_mutex_lock(hc_globals.peers_lock);
	for (i = 0; i < n; i++) {
		const dhac_peer_view_t *v = &pv[i];
		hc_peer_t *p = (hc_peer_t *)switch_core_hash_find(hc_globals.peers, v->node_uuid);

		if (!p) {
			p = malloc(sizeof(*p));
			if (!p) {
				continue;
			}
			memset(p, 0, sizeof(*p));
			switch_copy_string(p->node_uuid, v->node_uuid, sizeof(p->node_uuid));
			switch_core_hash_insert(hc_globals.peers, p->node_uuid, p);
		}
		p->node_id = v->node_id;
		p->role = (hc_state_t)v->role;
		p->epoch = v->epoch;
		p->tenure = v->tenure;
		p->alive = v->alive;
		p->dead_declared = v->dead_declared;
		p->flapping = v->flapping;
		p->missed_pulses = v->missed_pulses;
		p->probes_left = v->probes_left;
		p->last_seen_ms = v->last_seen_age_ms ? (now - v->last_seen_age_ms) : 0;
		p->last_ts = v->last_ts_ms;
		p->skew_ms = v->skew_ms;
		/* handshake + load projection (rich `status`, no wire change) */
		p->hs_state = v->hs_state;
		switch_copy_string(p->hs_ack, v->hs_ack, sizeof(p->hs_ack));
		p->cpu_idle_x100 = v->cpu_idle_x100;
		p->session_limit = v->session_limit;
		p->load_valid = v->load_valid;
		p->sessions = v->sessions;
		p->sessions_valid = v->sessions_valid;
		if (!zstr(v->hostname)) {
			switch_copy_string(p->hostname, v->hostname, sizeof(p->hostname));
		}
		if (!zstr(v->node_ip)) {
			switch_copy_string(p->node_ip, v->node_ip, sizeof(p->node_ip));
		}
	}

	/*
		* Drop peers that are no longer in the engine's view -- after a `reload`
		* that removed a <member>, or a node the engine forgot. Collect the stale
		* keys first (deleting mid-iteration would free the current hash node).
		*/
	{
		switch_hash_index_t *hi = NULL;
		char stale[DHAC_MAX_NODES][64];
		int n_stale = 0, k;

		for (hi = switch_core_hash_first(hc_globals.peers); hi;
			 hi = switch_core_hash_next(&hi)) {
			void *val = NULL;
			hc_peer_t *p;
			int found = 0;

			switch_core_hash_this(hi, NULL, NULL, &val);
			p = (hc_peer_t *)val;
			if (!p) {
				continue;
			}
			for (k = 0; k < n; k++) {
				if (!strcmp(p->node_uuid, pv[k].node_uuid)) {
					found = 1;
					break;
				}
			}
			if (!found && n_stale < DHAC_MAX_NODES) {
				switch_copy_string(stale[n_stale++], p->node_uuid,
								   sizeof(stale[0]));
			}
		}
		for (k = 0; k < n_stale; k++) {
			void *val = switch_core_hash_find(hc_globals.peers, stale[k]);

			if (val) {
				switch_core_hash_delete(hc_globals.peers, stale[k]);
				free(val);
			}
		}
	}
	switch_mutex_unlock(hc_globals.peers_lock);
}

static void hc_dhac_mirror(uint64_t now)
{
	dhac_peer_view_t pv[DHAC_MAX_NODES];
	int n;

	hc_globals.state = (hc_state_t)dhac_ctx_get_state(hc_dhac_ctx);
	hc_globals.epoch = dhac_ctx_get_epoch(hc_dhac_ctx);
	hc_globals.tenure = dhac_ctx_get_tenure(hc_dhac_ctx);
	dhac_ctx_get_assignment_hash(hc_dhac_ctx, hc_globals.assignment_hash);
	switch_copy_string(hc_globals.hs.assignment_hash, hc_globals.assignment_hash,
					   sizeof(hc_globals.hs.assignment_hash));

	/*
	 * The transport/reject counters are owned by the engine now. Mirror them
	 * into hc_globals so the existing `status` output stays live instead of
	 * showing zeros (the engine's own copy is what membership: prints).
	 */
	{
		dhac_stats_t st;

		dhac_ctx_get_stats(hc_dhac_ctx, &st);
		hc_globals.packets_sent = st.packets_sent;
		hc_globals.packets_recv = st.packets_recv;
		hc_globals.packets_dup = st.packets_dup;
		hc_globals.garbage_count = st.garbage_count;
		hc_globals.hmac_fail = st.hmac_fail;
		hc_globals.short_pkt = st.short_pkt;
		hc_globals.bad_magic = st.bad_magic;
		hc_globals.bad_ver = st.bad_ver;
		hc_globals.bad_group = st.bad_group;
		hc_globals.unknown_node = st.unknown_node;
		hc_globals.stale_ts = st.stale_ts;
		hc_globals.malformed_tlv = st.malformed_tlv;
		hc_globals.critical_tlv = st.critical_tlv;
		hc_globals.legacy_v2 = st.legacy_v2;
		hc_globals.ip_mismatch = st.ip_mismatch;
		hc_globals.proxy_sent = st.observer_sent;
		hc_globals.proxy_recv = st.observer_recv;
	}

	/*
	 * Forward the operator maintenance intent to the engine (it is the
	 * authoritative state machine now). Push only on change: set_maintenance()
	 * fires MAINTENANCE_ON/OFF on every call.
	 *
	 * A cloned node (maint_conflict) must NOT be published as MAINTENANCE:
	 * latch SAFE_MODE (sentinel 2) until the conflict is cleared, then push the
	 * real intent. See hc_dhac_live_start() for why the check is on
	 * maint_conflict and not on HC_STATE_SAFE_MODE.
	 */
	{
		int want = hc_globals.maint_intent ? 1 : 0;

		if (hc_globals.maint_conflict) {
			if (hc_dhac_maint_pushed != 2) {
				dhac_ctx_set_safe_mode(hc_dhac_ctx,
									   "maintenance-anchor-conflict");
				hc_dhac_maint_pushed = 2;
			}
		} else if (want != hc_dhac_maint_pushed) {
			dhac_ctx_set_maintenance(hc_dhac_ctx, want);
			hc_dhac_maint_pushed = want;
		}
	}
	/* Quarantine wins over maintenance when both are set (see hs_collect_local). */
	{
		int want = hc_globals.quarantine_intent ? 1 : 0;

		if (want != hc_dhac_quar_pushed) {
			dhac_ctx_set_quarantine(hc_dhac_ctx, want,
									hc_globals.quarantine_reason);
			hc_dhac_quar_pushed = want;
		}
	}

	n = dhac_ctx_get_peers(hc_dhac_ctx, pv, DHAC_MAX_NODES);
	hc_dhac_peers_update(pv, n, now);
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

switch_status_t hc_dhac_shadow_start(void)
{
	dhac_config_t cfg;
	dhac_callbacks_t cbs;
	char err[256];
	char dhac_hash[DHAC_HASH_HEX_LEN];
	char mod_hash[HC_HASH_HEX_LEN];

	if (hc_dhac_ctx) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (!hc_dhac_lock) {
		switch_mutex_init(&hc_dhac_lock, SWITCH_MUTEX_NESTED, hc_globals.pool);
	}
	if (!hc_dhac_evq_lock) {
		switch_mutex_init(&hc_dhac_evq_lock, SWITCH_MUTEX_NESTED, hc_globals.pool);
	}

	if (hc_dhac_config_build(&cfg) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC/dhac: config build failed\n");
		return SWITCH_STATUS_FALSE;
	}

	memset(&cbs, 0, sizeof(cbs));
	cbs.send_udp = hc_dhac_send_cb;
	cbs.log = hc_dhac_log_cb;
	cbs.on_event = hc_dhac_on_event_cb;
	cbs.on_failover_consider = hc_dhac_on_failover_cb;
	cbs.on_recovery_batch = hc_dhac_on_recovery_batch_cb;
	cbs.get_local_metrics = hc_dhac_get_metrics_cb;
	cbs.get_local_endpoints = hc_dhac_get_endpoints_cb;

	err[0] = '\0';
	hc_dhac_ctx = dhac_ctx_create(&cfg, &cbs, NULL, err, sizeof(err));
	if (!hc_dhac_ctx) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC/dhac: context create failed: %s\n",
						  err[0] ? err : "?");
		return SWITCH_STATUS_FALSE;
	}

	dhac_ctx_get_cfg_hash(hc_dhac_ctx, dhac_hash);
	hc_cfg_hash_hex(mod_hash);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC/dhac: CFG_HASH module=%s libdhac=%s (%s)\n",
					  mod_hash, dhac_hash,
					  strcmp(mod_hash, dhac_hash) ? "MISMATCH" : "match");

	/* pre-resolve every configured destination (no per-packet allocation) */
	hc_dhac_addrs_preseed();

	return SWITCH_STATUS_SUCCESS;
}

void hc_dhac_shadow_stop(void)
{
	if (hc_dhac_ctx) {
		if (hc_dhac_lock) {
			switch_mutex_lock(hc_dhac_lock);
		}
		dhac_ctx_destroy(hc_dhac_ctx);
		hc_dhac_ctx = NULL;
		if (hc_dhac_lock) {
			switch_mutex_unlock(hc_dhac_lock);
		}
	}
}

dhac_err_t hc_dhac_reload(char *err_buf, size_t err_len)
{
	dhac_config_t cfg;
	dhac_err_t rc;

	if (err_buf && err_len) {
		err_buf[0] = '\0';
	}
	if (!hc_dhac_ctx) {
		/* engine not created yet: build it from the new configuration */
		return hc_dhac_shadow_start() == SWITCH_STATUS_SUCCESS ?
			DHAC_OK : DHAC_ERR_CONFIG;
	}
	if (hc_dhac_config_build(&cfg) != 0) {
		if (err_buf && err_len) {
			switch_copy_string(err_buf, "config build failed", err_len);
		}
		return DHAC_ERR_CONFIG;
	}
	if (hc_dhac_lock) {
		switch_mutex_lock(hc_dhac_lock);
	}
	rc = dhac_ctx_reload(hc_dhac_ctx, &cfg, err_buf, err_len);
	if (hc_dhac_lock) {
		switch_mutex_unlock(hc_dhac_lock);
	}
	/*
	 * A fresh config may have reset the engine's maintenance/quarantine view;
	 * force the mirror to re-push the operator intent on the next tick.
	 */
	hc_dhac_maint_pushed = -1;
	hc_dhac_quar_pushed = -1;
	/* the member/observer set may have changed: pre-resolve the new addresses */
	if (rc == DHAC_OK) {
		hc_dhac_addrs_preseed();
	}
	return rc;
}

/*
	* Host-driven recovery completion (see dhac_ctx_recovery_done): the module
	* calls this from the takeover_done handler so the engine clears its marker and
	* arms RECOVERY_FINISH. This is the ONLY completion signal -- the engine's
	* takeover_ttl fuse is a safety net that never declares a successful finish.
	*/
void hc_dhac_recovery_done(const char *uuid)
{
	if (!hc_dhac_ctx || zstr(uuid)) {
		return;
	}
	if (hc_dhac_lock) {
		switch_mutex_lock(hc_dhac_lock);
	}
	dhac_ctx_recovery_done(hc_dhac_ctx, uuid);
	if (hc_dhac_lock) {
		switch_mutex_unlock(hc_dhac_lock);
	}
}

void hc_dhac_live_start(void)
{
	if (!hc_dhac_ctx || hc_dhac_live) {
		return;
	}
	hc_dhac_live = 1;
	hc_dhac_last_diverge_ms = 0;
	/*
	 * A node parked by an anchor at load must publish role=MAINTENANCE from the
	 * very first pulse, so seed the engine before the first tick. Only push when
	 * the intent is set: set_maintenance(0) would fire a spurious OFF event.
	 *
	 * A CLONED node (anchor identity mismatch, maint_conflict) is different: it
	 * must stay in SAFE_MODE and out of service until the operator runs
	 * `maintenance reinit`. The anchor sets maint_intent=1, so guard it here
	 * (and in the mirror) to avoid publishing the clone as MAINTENANCE. The
	 * sentinel 2 latches SAFE_MODE until the conflict is cleared. The check is
	 * on maint_conflict only: SAFE_MODE is a hard latch inside the engine, and
	 * `maintenance reinit` clears the conflict BEFORE restarting the transport,
	 * so keying on HC_STATE_SAFE_MODE here would trap the recovered node.
	 */
	if (hc_globals.maint_conflict) {
		dhac_ctx_set_safe_mode(hc_dhac_ctx, "maintenance-anchor-conflict");
		hc_dhac_maint_pushed = 2;
	} else if (hc_globals.maint_intent) {
		dhac_ctx_set_maintenance(hc_dhac_ctx, 1);
		hc_dhac_maint_pushed = 1;
	} else {
		hc_dhac_maint_pushed = 0;
	}
	if (hc_globals.quarantine_intent) {
		dhac_ctx_set_quarantine(hc_dhac_ctx, 1, hc_globals.quarantine_reason);
		hc_dhac_quar_pushed = 1;
	} else {
		hc_dhac_quar_pushed = 0;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC/dhac: engine started (libdhac authoritative)\n");
}

void hc_dhac_live_stop(void)
{
	if (!hc_dhac_live) {
		return;
	}
	hc_dhac_live = 0;
	/* drain the last tick's events so they are not silently dropped */
	hc_dhac_evq_drain();
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC/dhac: engine stopped\n");
}

void hc_dhac_live_packet(int channel, const uint8_t *buf, size_t len,
						 const char *src_ip, uint16_t src_port)
{
	if (!hc_dhac_ctx || !hc_dhac_live || !buf || !len) {
		return;
	}
	hc_dhac_dump_pulse("rx", buf, len);
	switch_mutex_lock(hc_dhac_lock);
	dhac_engine_on_packet(hc_dhac_ctx, channel, buf, len, src_ip, src_port,
						  hc_mono_ms(), hc_wall_ms());
	switch_mutex_unlock(hc_dhac_lock);
}

void hc_dhac_live_tick(void)
{
	uint64_t now;

	if (!hc_dhac_ctx || !hc_dhac_live) {
		return;
	}

	now = hc_mono_ms();
	switch_mutex_lock(hc_dhac_lock);
	dhac_engine_tick(hc_dhac_ctx, now, hc_wall_ms());
	hc_dhac_mirror(now);
	switch_mutex_unlock(hc_dhac_lock);

	/* step 5c: run host callbacks (ESL events, state-actions, takeover)
	 * outside the engine lock, on the tick thread. */
	hc_dhac_evq_drain();
}

/* ------------------------------------------------------------------------- */
/* Compatibility shims for the former core files (hc_membership/handshake/    */
/* markers). Backed by the library getters so the CLI/event code keeps        */
/* working unchanged.                                                         */
/* ------------------------------------------------------------------------- */

int hc_membership_alive_count(void)
{
	int n;

	if (!hc_dhac_ctx) {
		return 1;
	}
	/* libdhac is not thread-safe: serialize with the engine tick */
	if (hc_dhac_lock) {
		switch_mutex_lock(hc_dhac_lock);
	}
	n = dhac_ctx_get_alive_count(hc_dhac_ctx);
	if (hc_dhac_lock) {
		switch_mutex_unlock(hc_dhac_lock);
	}
	return n;
}

int hc_membership_quorum_ok(void)
{
	int n;

	if (!hc_dhac_ctx) {
		return 0;
	}
	if (hc_dhac_lock) {
		switch_mutex_lock(hc_dhac_lock);
	}
	n = dhac_ctx_is_quorum_ok(hc_dhac_ctx);
	if (hc_dhac_lock) {
		switch_mutex_unlock(hc_dhac_lock);
	}
	return n;
}

int hc_membership_dead_count(void)
{
	dhac_stats_t st;
	int dead = 0;
	hc_member_t *m;

	/* DEAD is a derived view: a configured member that is not alive. */
	if (!hc_globals.peers) {
		return 0;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	for (m = hc_globals.config.members; m; m = m->next) {
		hc_peer_t *p = (hc_peer_t *)switch_core_hash_find(hc_globals.peers,
														  m->switchs_uuid);
		if (p && p->dead_declared) {
			dead++;
		}
	}
	switch_mutex_unlock(hc_globals.peers_lock);
	(void)st;
	return dead;
}

int hc_membership_member_seen(const char *uuid)
{
	hc_peer_t *p;

	if (zstr(uuid)) {
		return 0;
	}
	if (!strcmp(uuid, hc_globals.switchs_uuid)) {
		return 1;
	}
	if (!hc_globals.peers) {
		return 0;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	p = (hc_peer_t *)switch_core_hash_find(hc_globals.peers, uuid);
	switch_mutex_unlock(hc_globals.peers_lock);
	return (p && p->last_seen_ms) ? 1 : 0;
}

/* FD verdict as seen by the operator: DEAD > FLAPPING > SUSPECT > ALIVE. */
static const char *hc_dhac_fd_state_str(const hc_peer_t *p)
{
	if (p->dead_declared) {
		return "DEAD";
	}
	if (p->flapping) {
		return "FLAPPING";
	}
	if (p->probes_left > 0) {
		return "SUSPECT";
	}
	return "ALIVE";
}

void hc_membership_dump(switch_stream_handle_t *stream, int json)
{
	switch_hash_index_t *hi = NULL;
	uint64_t now = hc_mono_ms();

	(void)json;
	if (!hc_globals.peers) {
		return;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	for (hi = switch_core_hash_first(hc_globals.peers); hi;
		 hi = switch_core_hash_next(&hi)) {
		void *val = NULL;
		hc_peer_t *p = NULL;

		switch_core_hash_this(hi, NULL, NULL, &val);
		p = (hc_peer_t *)val;
		if (!p) {
			continue;
		}
		stream->write_function(stream,
			"  fd %s %s role=%s last_seen=%llums probes_left=%d",
			p->node_uuid, hc_dhac_fd_state_str(p), hc_state2str(p->role),
			(unsigned long long)hc_age_ms(now, p->last_seen_ms),
			p->probes_left);
		if (p->flap_count > 0) {
			stream->write_function(stream, " flaps=%d", p->flap_count);
		}
		stream->write_function(stream, "\n");
	}
	switch_mutex_unlock(hc_globals.peers_lock);
}

/* membership/handshake threads are gone: the library runs in the tick thread. */
switch_status_t hc_membership_start(void) { return SWITCH_STATUS_SUCCESS; }
void hc_membership_stop(void) { }
switch_status_t hc_handshake_start(void) { return SWITCH_STATUS_SUCCESS; }
void hc_handshake_stop(void) { }

void hc_handshake_dump(switch_stream_handle_t *stream, int json)
{
	dhac_handshake_view_t hs;

	if (!hc_dhac_ctx) {
		return;
	}
	if (hc_dhac_lock) {
		switch_mutex_lock(hc_dhac_lock);
	}
	dhac_ctx_get_handshake(hc_dhac_ctx, &hs);
	if (hc_dhac_lock) {
		switch_mutex_unlock(hc_dhac_lock);
	}
	if (json) {
		stream->write_function(stream,
			"\"handshake\":{\"hs_state\":%u,\"view_count\":%u,\"acks\":%u,"
			"\"majority\":%u,\"maint\":%s,\"view_hash\":\"%s\","
			"\"assignment\":\"%s\",\"ack\":\"%s\",\"committed\":\"%s\"},",
			hs.state, hs.view_count, hs.acks, hs.majority,
			hs.maint ? "true" : "false",
			hs.view_hash, hs.assignment_hash, hs.ack_hash, hs.committed_hash);
		return;
	}
	stream->write_function(stream,
		"handshake: hs_state=%u view_count=%u acks=%u/%u maint=%s "
		"view_hash=%s assignment=%s ack=%s committed=%s\n",
		hs.state, hs.view_count, hs.acks, hs.majority,
		hs.maint ? "on" : "off",
		hs.view_hash, hs.assignment_hash, hs.ack_hash, hs.committed_hash);
}

/* ------------------------------------------------------------------------- */
/* Observability: periodic divergence-free summary (kept for the stand)        */
/* ------------------------------------------------------------------------- */

void hc_dhac_dump_engine(switch_stream_handle_t *stream)
{
	dhac_stats_t st;

	if (!hc_dhac_ctx) {
		stream->write_function(stream, "engine: (not created)\n");
		return;
	}
	dhac_ctx_get_stats(hc_dhac_ctx, &st);
	stream->write_function(stream,
		"engine: state=%d epoch=%u tenure=%u alive=%d quorum=%s\n",
		(int)dhac_ctx_get_state(hc_dhac_ctx),
		dhac_ctx_get_epoch(hc_dhac_ctx),
		dhac_ctx_get_tenure(hc_dhac_ctx),
		dhac_ctx_get_alive_count(hc_dhac_ctx),
		dhac_ctx_is_quorum_ok(hc_dhac_ctx) ? "ok" : "lost");
}

/* ------------------------------------------------------------------------- */
/* Recovery markers (spec 11): the rejoin gate lives inside the library;      */
/* these shims keep the CLI output.                                           */
/* ------------------------------------------------------------------------- */

const char *hc_markers_state_str(int state)
{
	switch (state) {
	case 1: return "wait-single";
	case 2: return "wait-multi";
	case 3: return "settle";
	case 4: return "active";
	default: return "none";
	}
}

void hc_markers_dump(switch_stream_handle_t *stream)
{
	dhac_rejoin_view_t rj;

	if (hc_dhac_ctx) {
		if (hc_dhac_lock) {
			switch_mutex_lock(hc_dhac_lock);
		}
		dhac_ctx_get_rejoin(hc_dhac_ctx, &rj);
		if (hc_dhac_lock) {
			switch_mutex_unlock(hc_dhac_lock);
		}
		stream->write_function(stream, "rejoin: state=%s elapsed=%llums\n",
							   hc_markers_state_str((int)rj.state),
							   (unsigned long long)rj.state_age_ms);
		return;
	}
	stream->write_function(stream, "rejoin: state=%s elapsed=%llums\n",
						   hc_markers_state_str(hc_globals.mk.state), 0ULL);
}
