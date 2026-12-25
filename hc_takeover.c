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
 * Responsibilities:
 *   1. the hc_dead_master[] table -- a local bookkeeping view of the
 *      recoveries the engine (libdhac) announced via on_failover_consider;
 *   2. the async launch of mod_handoff_takeover and the takeover_start /
 *      takeover_done handlers.
 *
 * The quota itself (formulaV2) now lives in libdhac; this file no longer
 * computes it. The table is created ONLY from the engine's failover-consider
 * path -- never by an event. A manual `handoff_takeover takeover <uuid>`
 * therefore publishes nothing: the handlers match by source-switchs_uuid and
 * ignore unknown uuids.
 *
 * Locking: hc_globals.dead_lock guards the table; never peers_lock, never
 * fire an event while holding it. The takeover event handlers run on the
 * bgapi thread, the add on the engine tick thread.
 */

#include "mod_handoff_cluster.h"
#include "hc_dhac.h"
#include <dhac.h>

#include <string.h>

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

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
 * Emit the completion side effects OUTSIDE dead_lock (an event handler may
 * take it). `reason` is only for the log. A type 0x02 entry publishes a
 * recovery_finish burst; a type 0x03 entry just withdraws.
 */
static void hc_dm_emit(const char *uuid, uint8_t type, int started,
					   uint64_t created, const char *reason)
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

	if (found) {
		hc_dm_emit(uuid, type, started, created, reason);
		/*
		 * Tell the authoritative engine the recovery is done so it clears its
		 * marker and arms RECOVERY_FINISH. This is the real completion signal
		 * (the engine's takeover_ttl fuse no longer declares a finish).
		 */
		hc_dhac_recovery_done(uuid);
	}
}

/*
 * Safety fuse (spec 11, takeover-ttl): drop every tracked recovery whose
 * lifetime reaches takeover-ttl. It covers BOTH "never started" (no
 * takeover_start ever arrived) and "started but hung" (takeover_done /
 * RECOVERY_FINISH never came). Without it a stuck entry would block a later
 * death of the same node forever, because hc_dead_master_add() returns 0 for an
 * already-tracked uuid.
 *
 * Runs from the 50 ms tick thread. pulse_count is advanced to the number of
 * heartbeat intervals elapsed, matching the documented "pulse_count *
 * heartbeat-interval" fuse semantics. Side effects are fired OUTSIDE dead_lock.
 */
void hc_dead_master_tick(void)
{
	struct { char uuid[64]; uint8_t type; int started; uint64_t created; }
		expired[HC_MAX_DEAD_MASTERS];
	uint64_t now = hc_mono_ms();
	uint32_t ttl = hc_ttl_ms();
	uint32_t hb = hc_hb_ms();
	int i, j, n = 0;

	if (ttl == 0) {
		return;
	}

	switch_mutex_lock(hc_globals.dead_lock);
	for (i = 0; i < hc_globals.dead_master_count; ) {
		hc_dead_master_t *dm = &hc_globals.dead_masters[i];
		uint64_t age = now - dm->created_ms;

		dm->pulse_count = hb ? (uint32_t)(age / hb) : dm->pulse_count;

		if (age >= (uint64_t)ttl) {
			switch_copy_string(expired[n].uuid, dm->uuid, sizeof(expired[n].uuid));
			expired[n].type = dm->type;
			expired[n].started = dm->started;
			expired[n].created = dm->created_ms;
			n++;
			for (j = i; j < hc_globals.dead_master_count - 1; j++) {
				hc_globals.dead_masters[j] = hc_globals.dead_masters[j + 1];
			}
			hc_globals.dead_master_count--;
			continue;   /* re-check the element shifted into slot i */
		}
		i++;
	}
	/* a type 0x02 entry that timed out still arms the finish burst */
	for (i = 0; i < n; i++) {
		if (expired[i].type == HC_TLV_RECOVERY_FROM) {
			hc_globals.mk.finish_left = HC_FINISH_PULSES;
		}
	}
	switch_mutex_unlock(hc_globals.dead_lock);

	for (i = 0; i < n; i++) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: dead-master %s fuse expired (takeover-ttl=%ums, "
						  "started=%d); dropping the recovery marker\n",
						  expired[i].uuid, ttl, expired[i].started);
		hc_dm_emit(expired[i].uuid, expired[i].type, expired[i].started,
				   expired[i].created, "ttl-expired");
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
