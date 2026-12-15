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
 * hc_takeover.c -- recovery/takeover integration for mod_handoff_cluster
 * (spec 10/11).
 *
 * Two responsibilities:
 *   1. formulaV2 (spec 10.2): turn the survivors' LOAD samples into a
 *      per-node quota, counted in sessions (channels), for the calls of a
 *      dead master. Deterministic on every node, so the shares partition the
 *      dead node's load.
 *   2. the hc_dead_master[] table and the async launch of
 *      mod_handoff_takeover, plus the takeover_start / takeover_done handlers.
 *
 * The table is created ONLY by the cluster's own DEAD detection -- never by
 * an event. A manual `handoff_takeover takeover <uuid>` therefore publishes
 * no marker: the handlers match by source-switchs_uuid and ignore unknown
 * uuids.
 *
 * Locking: hc_globals.dead_lock guards the table; never peers_lock, never
 * fire an event while holding it. The takeover event handlers run on the
 * bgapi thread, the per-PULSE tick on the send thread, the add on the
 * handshake thread.
 */

#include "mod_handoff_cluster.h"
#include <dhac.h>
#include <dhac_waterfill.h>

#include <string.h>
#include <stdlib.h>

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static const char *hc_self_uuid(void)
{
	return hc_globals.uuid_norm[0] ? hc_globals.uuid_norm :
		hc_globals.switchs_uuid;
}

static uint32_t hc_hb_ms(void)
{
	int hb = hc_globals.config.heartbeat_interval > 0 ?
		hc_globals.config.heartbeat_interval : HC_DEF_HEARTBEAT_INTERVAL;

	return (uint32_t)hb;
}

static uint32_t hc_ttl_ms(void)
{
	int t = hc_globals.config.takeover_ttl > 0 ?
		hc_globals.config.takeover_ttl : HC_DEF_TAKEOVER_TTL;

	return (uint32_t)t;
}

/* ------------------------------------------------------------------------- */
/* dead-master table (spec 11)                                               */
/* ------------------------------------------------------------------------- */

static hc_dead_master_t *hc_dm_find_locked(const char *uuid)
{
	int i;

	for (i = 0; i < hc_globals.dead_master_count; i++) {
		if (!strcmp(hc_globals.dead_masters[i].uuid, uuid)) {
			return &hc_globals.dead_masters[i];
		}
	}
	return NULL;
}

int hc_dead_master_add(const char *uuid, uint32_t node_id, uint8_t type,
					   uint32_t quota)
{
	hc_dead_master_t *dm;
	int rc = 0;

	if (zstr(uuid)) {
		return 0;
	}

	switch_mutex_lock(hc_globals.dead_lock);
	if (hc_dm_find_locked(uuid)) {
		rc = 0;   /* already tracking this death */
	} else if (hc_globals.dead_master_count >= HC_MAX_DEAD_MASTERS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: dead-master table is full, dropping %s\n", uuid);
		rc = 0;
	} else {
		dm = &hc_globals.dead_masters[hc_globals.dead_master_count++];
		memset(dm, 0, sizeof(*dm));
		switch_copy_string(dm->uuid, uuid, sizeof(dm->uuid));
		dm->node_id = node_id;
		dm->type = type;
		dm->quota = quota;
		dm->created_ms = hc_mono_ms();
		rc = 1;
	}
	switch_mutex_unlock(hc_globals.dead_lock);

	return rc;
}

static void hc_dm_remove_locked(const char *uuid)
{
	int i, j;

	for (i = 0; i < hc_globals.dead_master_count; i++) {
		if (!strcmp(hc_globals.dead_masters[i].uuid, uuid)) {
			for (j = i; j < hc_globals.dead_master_count - 1; j++) {
				hc_globals.dead_masters[j] = hc_globals.dead_masters[j + 1];
			}
			hc_globals.dead_master_count--;
			return;
		}
	}
}

void hc_dead_master_remove(const char *uuid)
{
	if (zstr(uuid)) {
		return;
	}
	switch_mutex_lock(hc_globals.dead_lock);
	hc_dm_remove_locked(uuid);
	switch_mutex_unlock(hc_globals.dead_lock);
}

/*
 * Finish one recovery: remove the entry and emit the completion side effects
 * OUTSIDE dead_lock (an event handler may take it). A single (0x02) entry arms
 * the recovery_finish burst; a multi (0x03) entry just withdraws.
 */
static void hc_dm_complete(const char *uuid, const char *reason)
{
	uint8_t type = 0;
	int started = 0;
	uint64_t created = 0;
	int found = 0;

	switch_mutex_lock(hc_globals.dead_lock);
	{
		hc_dead_master_t *dm = hc_dm_find_locked(uuid);

		if (dm) {
			type = dm->type;
			started = dm->started;
			created = dm->created_ms;
			hc_dm_remove_locked(uuid);
			if (type == HC_TLV_RECOVERY_FROM) {
				hc_globals.mk.finish_left = HC_FINISH_PULSES;
			}
			found = 1;
		}
	}
	switch_mutex_unlock(hc_globals.dead_lock);

	if (!found) {
		return;
	}

	{
		uint64_t dur = created ? hc_mono_ms() - created : 0;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "HAC: dead-master %s done (%s, type=0x%02x, started=%d, "
						  "duration=%llums)\n", uuid, zstr(reason) ? "-" : reason,
						  type, started, (unsigned long long)dur);
		if (type == HC_TLV_RECOVERY_FROM) {
			hc_event_recovery_from("finish", uuid, hc_globals.epoch, 0, NULL);
			hc_event_recovery_finish(uuid, "single", dur);
		} else {
			hc_event_recoverys_from("withdraw", uuid, 1, hc_globals.epoch);
		}
	}
}

/*
 * Per-PULSE tick: advance the fuse of every tracked death and complete the
 * ones whose takeover-ttl has expired. Called from the send path, exactly
 * once per cluster PULSE.
 */
void hc_dead_master_tick(void)
{
	char expired[HC_MAX_DEAD_MASTERS][64];
	int n_expired = 0;
	uint64_t hb = hc_hb_ms();
	uint64_t ttl = hc_ttl_ms();
	int i;

	switch_mutex_lock(hc_globals.dead_lock);
	if (hc_globals.mk.finish_left > 0) {
		hc_globals.mk.finish_left--;
	}
	for (i = 0; i < hc_globals.dead_master_count; i++) {
		hc_dead_master_t *dm = &hc_globals.dead_masters[i];

		dm->pulse_count++;
		if ((uint64_t)dm->pulse_count * hb > ttl &&
			n_expired < HC_MAX_DEAD_MASTERS) {
			switch_copy_string(expired[n_expired++], dm->uuid, sizeof(expired[0]));
		}
	}
	switch_mutex_unlock(hc_globals.dead_lock);

	for (i = 0; i < n_expired; i++) {
		hc_dm_complete(expired[i], "takeover-ttl");
	}
}

void hc_dead_master_dump(switch_stream_handle_t *stream, int json)
{
	hc_dead_master_t snap[HC_MAX_DEAD_MASTERS];
	int count, i;
	uint32_t ttl = hc_ttl_ms();
	uint32_t hb = hc_hb_ms();

	if (!stream) {
		return;
	}

	switch_mutex_lock(hc_globals.dead_lock);
	count = hc_globals.dead_master_count;
	if (count > HC_MAX_DEAD_MASTERS) {
		count = HC_MAX_DEAD_MASTERS;
	}
	memcpy(snap, hc_globals.dead_masters, sizeof(snap[0]) * count);
	switch_mutex_unlock(hc_globals.dead_lock);

	if (json) {
		stream->write_function(stream, "\"recovery\":[");
		for (i = 0; i < count; i++) {
			stream->write_function(stream,
				"%s{\"uuid\":\"%s\",\"type\":\"%s\",\"started\":%d,"
				"\"pulse_count\":%u,\"quota\":%u}",
				i ? "," : "", snap[i].uuid,
				snap[i].type == HC_TLV_RECOVERY_FROM ? "recovery_from" :
				"recoverys_from", snap[i].started ? 1 : 0,
				snap[i].pulse_count, snap[i].quota);
		}
		stream->write_function(stream, "]");
		return;
	}

	stream->write_function(stream, "recovery: count=%d ttl=%ums hb=%ums\n",
						   count, ttl, hb);
	for (i = 0; i < count; i++) {
		stream->write_function(stream,
			"  %s type=%s started=%d pulse=%u quota=%u finish_left=%d\n",
			snap[i].uuid,
			snap[i].type == HC_TLV_RECOVERY_FROM ? "recovery_from" :
			"recoverys_from", snap[i].started ? 1 : 0, snap[i].pulse_count,
			snap[i].quota, snap[i].finish_left);
	}
}

/* ------------------------------------------------------------------------- */
/* formulaV2 (spec 10.2)                                                     */
/* ------------------------------------------------------------------------- */

typedef struct hc_cand {
	char uuid[64];
	uint32_t node_id;
	uint64_t weight;        /* (idle_x100)^2 * safe_capacity               */
	uint32_t safe_capacity; /* floor(limit*0.95) - sess, >= 0              */
	int active;
} hc_cand_t;

static int hc_cand_cmp(const void *a, const void *b)
{
	const hc_cand_t *x = (const hc_cand_t *)a;
	const hc_cand_t *y = (const hc_cand_t *)b;

	if (x->node_id < y->node_id) {
		return -1;
	}
	if (x->node_id > y->node_id) {
		return 1;
	}
	return 0;
}

static uint32_t hc_safe_capacity(uint32_t limit, uint32_t sess)
{
	uint32_t max_safe = (uint32_t)(((uint64_t)limit *
									HC_FORMULA_MAX_SESS_RATIO_X100) / 100);

	return max_safe > sess ? max_safe - sess : 0;
}

/*
 * Candidate set = self (if MASTER) + alive MASTER peers, filtered per
 * formulaV2. All values are the broadcast/sampled ones (self included), so
 * every node computes the same allocation map and the shares partition R.
 */
static int hc_build_candidates(const char *dead_uuid, hc_cand_t *c, int max)
{
	int n = 0;
	uint64_t now = hc_mono_ms();
	uint64_t max_age = (uint64_t)(hc_globals.config.failure_threshold > 0 ?
		hc_globals.config.failure_threshold : HC_DEF_FAILURE_THRESHOLD);
	switch_hash_index_t *hi = NULL;

	if (hc_globals.state == HC_STATE_MASTER && n < max &&
		hc_globals.load_idle_pct != 0xFF) {
		uint32_t idle = (uint32_t)hc_globals.load_idle_pct * 100; /* -> x100 */
		uint32_t cap = hc_safe_capacity(hc_globals.load_session_limit,
										hc_globals.local_sessions);

		if (idle >= HC_FORMULA_MIN_CPU_IDLE_X100 &&
			hc_globals.load_session_limit > 0 && cap > 0) {
			memset(&c[n], 0, sizeof(c[n]));
			switch_copy_string(c[n].uuid, hc_self_uuid(), sizeof(c[n].uuid));
			c[n].node_id = hc_globals.node_id;
			c[n].safe_capacity = cap;
			c[n].weight = (uint64_t)idle * idle * cap;
			n++;
		}
	}

	if (hc_globals.peers && n < max) {
		switch_mutex_lock(hc_globals.peers_lock);
		for (hi = switch_core_hash_first(hc_globals.peers); hi && n < max;
			 hi = switch_core_hash_next(&hi)) {
			void *val = NULL;
			hc_peer_t *p;
			uint32_t cap;

			switch_core_hash_this(hi, NULL, NULL, &val);
			p = (hc_peer_t *)val;
			if (!p || !p->alive || p->dead_declared || p->flapping) {
				continue;
			}
			if (p->role != HC_STATE_MASTER || !p->load_valid) {
				continue;
			}
			if (!strcmp(p->node_uuid, dead_uuid)) {
				continue;
			}
			if (p->cpu_idle_x100 < HC_FORMULA_MIN_CPU_IDLE_X100 ||
				p->session_limit == 0) {
				continue;
			}
			if (hc_age_ms(now, p->last_seen_ms) > max_age) {
				continue;
			}
			cap = hc_safe_capacity(p->session_limit,
								   p->sessions_valid ? p->sessions : 0);
			if (cap == 0) {
				continue;
			}
			memset(&c[n], 0, sizeof(c[n]));
			switch_copy_string(c[n].uuid, p->node_uuid, sizeof(c[n].uuid));
			c[n].node_id = p->node_id;
			c[n].safe_capacity = cap;
			c[n].weight = (uint64_t)p->cpu_idle_x100 * p->cpu_idle_x100 * cap;
			n++;
		}
		switch_mutex_unlock(hc_globals.peers_lock);
	}

	return n;
}

uint32_t hc_formula_quota(const char *dead_uuid, uint32_t lost_sessions,
						  hc_redist_result_t *out)
{
	hc_cand_t cand[HC_MAX_NODES];
	int n, i;
	uint32_t R = lost_sessions;
	uint64_t total_free = 0;
	const char *self = hc_self_uuid();

	memset(out, 0, sizeof(*out));
	out->total = R;

	n = hc_build_candidates(dead_uuid, cand, HC_MAX_NODES);
	out->candidates = n;

	qsort(cand, n, sizeof(cand[0]), hc_cand_cmp);

	for (i = 0; i < n; i++) {
		cand[i].active = (cand[i].safe_capacity > 0 && cand[i].weight > 0);
		total_free += cand[i].safe_capacity;
	}

	/*
	 * "No split" (redistribute-threshold): when R is small relative to the
	 * fleet's free capacity, one node (max weight) takes the whole slot, so
	 * the marker is a single recovery_from.
	 */
	if (n > 0 && total_free > 0 &&
		(uint64_t)R * 100 <
		(uint64_t)hc_globals.config.redistribute_threshold * total_free) {
		int best = -1;

		for (i = 0; i < n; i++) {
			if (!cand[i].active) {
				continue;
			}
			if (best < 0 || cand[i].weight > cand[best].weight ||
				(cand[i].weight == cand[best].weight &&
				 cand[i].node_id < cand[best].node_id)) {
				best = i;
			}
		}
		if (best >= 0) {
			out->single = 1;
			switch_copy_string(out->single_uuid, cand[best].uuid,
							   sizeof(out->single_uuid));
			out->unallocated = R > cand[best].safe_capacity ?
				R - cand[best].safe_capacity : 0;
			out->quota_self = !strcmp(cand[best].uuid, self) ? R : 0;
			return out->quota_self;
		}
	}

	/* weighted water-filling with overflow spill (spec 10.2) */
	{
		dhac_wf_node_t wf[HC_MAX_NODES];
		uint32_t alloc[HC_MAX_NODES];

		for (i = 0; i < n; i++) {
			wf[i].node_id = cand[i].node_id;
			wf[i].weight = cand[i].weight;
			wf[i].safe_capacity = cand[i].safe_capacity;
		}
		out->unallocated = dhac_waterfill(wf, n, R, alloc);
		for (i = 0; i < n; i++) {
			if (!strcmp(cand[i].uuid, self)) {
				out->quota_self = alloc[i];
				break;
			}
		}
	}

	return out->quota_self;
}

/* ------------------------------------------------------------------------- */
/* decision + async launch                                                   */
/* ------------------------------------------------------------------------- */

void hc_takeover_launch(const char *dead_uuid, uint8_t type, uint32_t quota)
{
	switch_stream_handle_t stream = { 0 };
	char cmd[256];

	if (zstr(dead_uuid)) {
		return;
	}

	SWITCH_STANDARD_STREAM(stream);
	/*
	 * Two scenarios (spec 10/11):
	 *   single (0x02): the slot was refilled by one node -> move EVERYTHING
	 *     (`takeover <src>` with no quota), so a stale or absent SESSIONS
	 *     sample cannot cap the move;
	 *   multi (0x03): no promotion -> each MASTER takes its formulaV2 share
	 *     (`takeover <src> <quota>`).
	 */
	if (type == HC_TLV_RECOVERY_FROM) {
		switch_snprintf(cmd, sizeof(cmd), "handoff_takeover takeover %s",
						dead_uuid);
	} else {
		switch_snprintf(cmd, sizeof(cmd), "handoff_takeover takeover %s %u",
						dead_uuid, quota);
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: launching takeover %s (mode=%s quota=%u sessions)\n",
					  dead_uuid,
					  type == HC_TLV_RECOVERY_FROM ? "single" : "multi", quota);
	if (switch_api_execute("bgapi", cmd, NULL, &stream) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: bgapi launch failed for %s\n", dead_uuid);
	}
	switch_safe_free(stream.data);
}

/*
 * Decide whether THIS node takes part in recovering dead_uuid and, if so, add
 * the marker entry and launch the async takeover. Called from the markers
 * declare tick for every unhandled dead MASTER.
 */
void hc_takeover_consider(const char *dead_uuid, const hc_assignment_t *a)
{
	hc_peer_t snap;
	hc_member_t *m;
	hc_redist_result_t res;
	uint32_t R = 0, quota = 0, node_id = 0;
	uint8_t type;
	int masters_alive = 0;
	uint32_t max_tenure = 0;
	int i;
	const char *self = hc_self_uuid();

	if (!a || zstr(dead_uuid)) {
		return;
	}

	memset(&snap, 0, sizeof(snap));
	if (hc_peer_snapshot(dead_uuid, &snap) == SWITCH_STATUS_SUCCESS) {
		node_id = snap.node_id;
		if (snap.sessions_valid) {
			R = snap.sessions;
		}
	}
	if ((m = hc_member_find(dead_uuid))) {
		node_id = m->node_id;
	}

	for (i = 0; i < a->count; i++) {
		if (a->role[i] == HC_STATE_MASTER) {
			masters_alive++;
			if (a->tenure[i] > max_tenure) {
				max_tenure = a->tenure[i];
			}
		}
	}

	memset(&res, 0, sizeof(res));
	if (masters_alive >= hc_globals.config.desired_masters) {
		/*
		 * The slot was refilled (6M+2S -> 6M+1S): only the promoted node
		 * covers the dead master completely.
		 */
		if (hc_globals.tenure != max_tenure) {
			return;
		}
		type = HC_TLV_RECOVERY_FROM;
		quota = R;
		res.single = 1;
		res.total = R;
		switch_copy_string(res.single_uuid, self, sizeof(res.single_uuid));
	} else {
		hc_formula_quota(dead_uuid, R, &res);
		if (res.single) {
			if (strcmp(res.single_uuid, self)) {
				return;   /* another node takes the whole slot */
			}
			type = HC_TLV_RECOVERY_FROM;
			quota = R;
		} else {
			if (res.quota_self == 0) {
				return;   /* nothing to take on this node */
			}
			type = HC_TLV_RECOVERYS_FROM;
			quota = res.quota_self;
		}
	}

	if (!hc_dead_master_add(dead_uuid, node_id, type, quota)) {
		return;   /* already tracking this death */
	}

	hc_takeover_launch(dead_uuid, type, quota);

	if (type == HC_TLV_RECOVERY_FROM) {
		hc_event_recovery_from("declare", dead_uuid, hc_globals.epoch, 0, NULL);
	} else {
		hc_event_recoverys_from("declare", dead_uuid, 1, hc_globals.epoch);
	}
	hc_event_redistribution(dead_uuid,
							type == HC_TLV_RECOVERY_FROM ? "single" : "multi",
							quota, res.total, res.unallocated, res.candidates);
}

/* ------------------------------------------------------------------------- */
/* event subscription (spec 11)                                              */
/* ------------------------------------------------------------------------- */

static void hc_takeover_ev(switch_event_t *event)
{
	const char *sub = event ? event->subclass_name : NULL;
	const char *src;

	if (!event || zstr(sub) || hc_globals.shutting_down) {
		return;
	}

	src = switch_event_get_header(event, "source-switchs-uuid");
	if (zstr(src)) {
		src = switch_event_get_header(event, "source");
	}
	if (zstr(src)) {
		return;
	}

	if (!strcmp(sub, HC_HT_EVENT_TAKEOVER_START)) {
		hc_dead_master_t *dm;

		switch_mutex_lock(hc_globals.dead_lock);
		dm = hc_dm_find_locked(src);
		if (dm) {
			dm->started = 1;
		}
		switch_mutex_unlock(hc_globals.dead_lock);
		/* no entry -> a manual takeover: ignore, publish nothing */
	} else if (!strcmp(sub, HC_HT_EVENT_TAKEOVER_DONE)) {
		hc_dm_complete(src, "takeover-done");
	}
}

switch_status_t hc_takeover_bind(void)
{
	hc_globals.shutting_down = 0;

	if (switch_event_bind(HC_MODNAME, SWITCH_EVENT_CUSTOM,
						  HC_HT_EVENT_TAKEOVER_START, hc_takeover_ev, NULL) !=
		SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: cannot bind event %s\n",
						  HC_HT_EVENT_TAKEOVER_START);
	}
	if (switch_event_bind(HC_MODNAME, SWITCH_EVENT_CUSTOM,
						  HC_HT_EVENT_TAKEOVER_DONE, hc_takeover_ev, NULL) !=
		SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: cannot bind event %s\n",
						  HC_HT_EVENT_TAKEOVER_DONE);
	}

	return SWITCH_STATUS_SUCCESS;
}

void hc_takeover_unbind(void)
{
	hc_globals.shutting_down = 1;
	switch_event_unbind_callback(hc_takeover_ev);
}
