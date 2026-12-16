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
 * hc_events.c -- ESL events for mod_handoff_cluster (spec 13.1)
 *
 * Every event carries the same envelope, so an ESL consumer never has to
 * guess which node/epoch/state produced it:
 *
 *   HAC-Node-UUID   local switchs_uuid
 *   HAC-Node-Name   switchname
 *   HAC-Group       group name
 *   HAC-State       local hc_state_t at fire time
 *   HAC-Node-Id     v3 wire identity, 8 hex chars
 *   HAC-Epoch       fencing token at fire time
 *   HAC-Tenure      place in the seniority queue at fire time
 *   HAC-Seq         monotonic per module incarnation (events can repeat)
 *   HAC-Ts          UTC timestamp, ISO 8601
 *
 * Ordering rule: the caller updates hc_globals FIRST and fires the event
 * SECOND. The header snapshot above is therefore what a consumer would see
 * in `status` at that moment, not a half-applied transition.
 *
 * Locking rule: never fire while holding hc_globals.peers_lock. The event
 * dispatcher may run user code (ESL handlers) and a handler that calls
 * `handoff_cluster status` would deadlock on the same mutex.
 */

#include "mod_handoff_cluster.h"

#include <stdarg.h>
#include <string.h>
#include <time.h>

static const char *const hc_event_subclasses[] = {
	HC_EVENT_DEBUG_CHANGED,
	HC_EVENT_STATE_CHANGE,
	HC_EVENT_NODE_DEAD,
	HC_EVENT_TAKEOVER_START,
	HC_EVENT_TAKEOVER_DONE,
	HC_EVENT_TAKEOVER_FAIL,
	HC_EVENT_SKEW,
	HC_EVENT_GARBAGE,
	HC_EVENT_SAFE_MODE,
	HC_EVENT_QUARANTINE,
	HC_EVENT_CONFIG_ERROR,
	HC_EVENT_CONFIG_LOADED,
	HC_EVENT_SUBSYSTEM,
	HC_EVENT_ROLE_CHANGED,
	HC_EVENT_MAINTENANCE_ON,
	HC_EVENT_MAINTENANCE_OFF,
	HC_EVENT_MAINTENANCE_REINIT,
	HC_EVENT_MAINTENANCE_REJECTED,
	HC_EVENT_RECOVERY_FROM,
	HC_EVENT_RECOVERYS_FROM,
	HC_EVENT_RECOVERY_FINISH,
	HC_EVENT_REJOIN,
	HC_EVENT_REDISTRIBUTION,
	HC_EVENT_STATE_ACTION
};

switch_status_t hc_events_reserve_subclasses(void)
{
	size_t i;

	for (i = 0; i < sizeof(hc_event_subclasses) / sizeof(hc_event_subclasses[0]); i++) {
		if (switch_event_reserve_subclass(hc_event_subclasses[i]) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: cannot reserve event subclass %s\n",
							  hc_event_subclasses[i]);
			return SWITCH_STATUS_FALSE;
		}
	}

	return SWITCH_STATUS_SUCCESS;
}

void hc_events_free_subclasses(void)
{
	size_t i;

	for (i = 0; i < sizeof(hc_event_subclasses) / sizeof(hc_event_subclasses[0]); i++) {
		switch_event_free_subclass(hc_event_subclasses[i]);
	}
}

static void hc_event_addf(switch_event_t *ev, const char *name,
						  const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	va_start(ap, fmt);
	switch_vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, name, buf);
}

static void hc_event_add_uuid(switch_event_t *ev, const char *name,
							  const char *uuid)
{
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, name,
								   zstr(uuid) ? "-" : uuid);
}

/*
 * Fresh event with the common envelope. Returns NULL when the event cannot be
 * allocated -- the caller simply does not fire anything (never a crash path).
 */
static switch_event_t *hc_event_new(const char *subclass)
{
	switch_event_t *ev = NULL;
	char ts[32];
	time_t now;
	struct tm tm;
	uint32_t seq;

	if (switch_event_create_subclass(&ev, SWITCH_EVENT_CUSTOM, subclass) !=
		SWITCH_STATUS_SUCCESS) {
		return NULL;
	}

	switch_mutex_lock(hc_globals.mutex);
	seq = ++hc_globals.event_seq;
	switch_mutex_unlock(hc_globals.mutex);

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Node-UUID",
								   zstr(hc_globals.switchs_uuid) ? "-" :
								   hc_globals.switchs_uuid);
	/*
	 * Source identity as the CORE sees it, sampled at fire time. The cached
	 * hc_globals.switchs_uuid is taken once at load (and may have come from
	 * switch.conf.xml); this header answers "which node, by switchs_uuid,
	 * fired the event" even if the core variable was changed afterwards.
	 *
	 * Note: switch_core_get_variable() takes the bare name. The `${...}`
	 * form is fs_cli/ESL syntax and would be looked up literally here.
	 */
	{
		const char *core_uuid = switch_core_get_variable("switchs_uuid");

		hc_event_addf(ev, "HAC-Switchs-UUID", "%s",
					  zstr(core_uuid) ? (zstr(hc_globals.switchs_uuid) ? "-" :
										 hc_globals.switchs_uuid) : core_uuid);
	}
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Node-Name",
								   zstr(hc_globals.switchname) ? "-" :
								   hc_globals.switchname);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Group",
								   hc_globals.config.group_name ?
								   hc_globals.config.group_name : "");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-State",
								   hc_state2str(hc_globals.state));
	hc_event_addf(ev, "HAC-Node-Id", "%08x", hc_globals.node_id);
	hc_event_addf(ev, "HAC-Epoch", "%u", hc_globals.epoch);
	hc_event_addf(ev, "HAC-Tenure", "%u", hc_globals.tenure);
	hc_event_addf(ev, "HAC-Seq", "%u", seq);

	memset(&tm, 0, sizeof(tm));
	now = time(NULL);
	if (!gmtime_r(&now, &tm) ||
		strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm) <= 0) {
		switch_copy_string(ts, "unknown", sizeof(ts));
	}
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Ts", ts);

	return ev;
}

/*
 * Fire a custom event subclass. When event is NULL a fresh event is created
 * and populated with the local node identity; when it is provided the caller
 * has already built it (hc_event_new() was used by the helpers below).
 */
switch_status_t hc_fire_event(const char *subclass, switch_event_t *event)
{
	switch_event_t *ev = event;
	switch_status_t status;

	if (!ev) {
		ev = hc_event_new(subclass);
		if (!ev) {
			return SWITCH_STATUS_FALSE;
		}
	}

	status = switch_event_fire(&ev);

	if (status != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: failed to fire event %s\n", subclass);
	}

	return status;
}

/* ------------------------------------------------------------------------- */
/* Node lifecycle                                                            */
/* ------------------------------------------------------------------------- */

void hc_event_state(hc_state_t old_state, hc_state_t new_state,
					const char *assignment)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_STATE_CHANGE);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Old-State",
								   hc_state2str(old_state));
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-New-State",
								   hc_state2str(new_state));
	hc_event_addf(ev, "HAC-Phase", "%u", hc_globals.hs.state);
	hc_event_addf(ev, "HAC-Epoch", "%u", hc_globals.epoch);
	hc_event_add_uuid(ev, "HAC-Assignment", assignment);
	hc_event_addf(ev, "HAC-Tenure", "%u", hc_globals.tenure);

	hc_fire_event(HC_EVENT_STATE_CHANGE, ev);
}

void hc_event_role(hc_state_t role, uint32_t epoch, const char *assignment,
				   int acks, int majority)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_ROLE_CHANGED);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Role",
								   hc_state2str(role));
	hc_event_addf(ev, "HAC-Epoch", "%u", epoch);
	hc_event_add_uuid(ev, "HAC-Assignment", assignment);
	hc_event_addf(ev, "HAC-Acks", "%d", acks);
	hc_event_addf(ev, "HAC-Majority", "%d", majority);
	hc_event_addf(ev, "HAC-Tenure", "%u", hc_globals.tenure);

	hc_fire_event(HC_EVENT_ROLE_CHANGED, ev);
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

void hc_event_config_error(const char *reason)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_CONFIG_ERROR);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Reason",
								   zstr(reason) ? "config-error" : reason);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Path",
								   hc_globals.config_path[0] ?
								   hc_globals.config_path : HC_CONF_NAME);
	hc_event_addf(ev, "HAC-Mtime", "%ld", hc_globals.config_mtime);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Xml-Error",
								   hc_globals.config_error[0] ?
								   hc_globals.config_error : "-");

	hc_fire_event(HC_EVENT_CONFIG_ERROR, ev);
}

void hc_event_config_loaded(int members)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_CONFIG_LOADED);
	char hash[HC_HASH_HEX_LEN];

	if (!ev) {
		return;
	}

	hc_cfg_hash_hex(hash);
	hc_event_addf(ev, "HAC-Members", "%d", members);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Cfg-Hash", hash);
	hc_event_addf(ev, "HAC-Desired-Masters", "%d",
				  hc_globals.config.desired_masters);

	hc_fire_event(HC_EVENT_CONFIG_LOADED, ev);
}

/* ------------------------------------------------------------------------- */
/* Transport subsystems                                                      */
/* ------------------------------------------------------------------------- */

void hc_event_subsystem_group(const char *action)
{
	hc_config_t *c = &hc_globals.config;
	switch_event_t *ev = hc_event_new(HC_EVENT_SUBSYSTEM);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Subsystem",
								   "group");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Interface",
								   c->interface ? c->interface : "");
	hc_event_addf(ev, "HAC-Port", "%d", c->port);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Mode",
								   c->unicast_only ? "unicast" : "multicast");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Multicast",
								   c->multicast_address ?
								   c->multicast_address : "");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Hmac",
								   hc_globals.group_key_set ? "on" : "off");
	hc_event_addf(ev, "HAC-Session-Interval", "%d",
				  hc_globals.config.session_interval);

	hc_fire_event(HC_EVENT_SUBSYSTEM, ev);
}

void hc_event_subsystem_proxy(const char *action)
{
	hc_proxy_config_t *p = &hc_globals.config.proxy;
	switch_event_t *ev = hc_event_new(HC_EVENT_SUBSYSTEM);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Subsystem",
								   "proxy");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Interface",
								   p->interface ? p->interface : "");
	hc_event_addf(ev, "HAC-Port", "%d", p->port);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Mode",
								   p->unicast_only ? "unicast" : "multicast");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Multicast",
								   p->multicast_address ?
								   p->multicast_address : "");
	hc_event_addf(ev, "HAC-Setid", "%d", p->setid);
	hc_event_addf(ev, "HAC-Interval", "%d", p->interval);

	hc_fire_event(HC_EVENT_SUBSYSTEM, ev);
}

/* ------------------------------------------------------------------------- */
/* Maintenance                                                               */
/* ------------------------------------------------------------------------- */

void hc_event_maintenance_on(void)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_MAINTENANCE_ON);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Anchor",
								   hc_globals.maint_path[0] ?
								   hc_globals.maint_path : "-");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Since",
								   hc_globals.maint_since[0] ?
								   hc_globals.maint_since : "-");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Reason",
								   hc_globals.maint_reason[0] ?
								   hc_globals.maint_reason : "-");

	hc_fire_event(HC_EVENT_MAINTENANCE_ON, ev);
}

void hc_event_maintenance_off(void)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_MAINTENANCE_OFF);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Anchor",
								   hc_globals.maint_path[0] ?
								   hc_globals.maint_path : "-");
	/* R1: leaving maintenance always drops the place in the queue */
	hc_event_addf(ev, "HAC-Tenure-Reset", "%d", 1);

	hc_fire_event(HC_EVENT_MAINTENANCE_OFF, ev);
}

void hc_event_maintenance_reinit(void)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_MAINTENANCE_REINIT);
	const char *local = hc_globals.uuid_norm[0] ? hc_globals.uuid_norm :
		hc_globals.switchs_uuid;

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Anchor",
								   hc_globals.maint_path[0] ?
								   hc_globals.maint_path : "-");
	hc_event_addf(ev, "HAC-Reinit-Count", "%d", hc_globals.maint_reinit_count);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Prev-UUID",
								   hc_globals.maint_reinit_prev_uuid[0] ?
								   hc_globals.maint_reinit_prev_uuid : "-");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Prev-Host",
								   hc_globals.maint_reinit_prev_host[0] ?
								   hc_globals.maint_reinit_prev_host : "-");
	hc_event_add_uuid(ev, "HAC-Local-UUID", local);

	hc_fire_event(HC_EVENT_MAINTENANCE_REINIT, ev);
}

/*
 * reason: identity-mismatch | foreign-group | unreadable | not-member |
 *         no-anchor
 * action: SAFE_MODE | ignored | refused
 *
 * The anchor uuid is whatever the file on disk claims; when the file is
 * unreadable or absent there is nothing to report and "-" is used.
 */
void hc_event_maintenance_rejected(const char *reason, const char *anchor_uuid,
								   const char *action)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_MAINTENANCE_REJECTED);
	const char *local = hc_globals.uuid_norm[0] ? hc_globals.uuid_norm :
		hc_globals.switchs_uuid;

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Reason",
								   zstr(reason) ? "unknown" : reason);
	hc_event_add_uuid(ev, "HAC-Anchor-UUID",
					  anchor_uuid ? anchor_uuid :
					  hc_globals.maint_anchor_uuid);
	hc_event_add_uuid(ev, "HAC-Local-UUID", local);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "refused" : action);

	hc_fire_event(HC_EVENT_MAINTENANCE_REJECTED, ev);
}

/* ------------------------------------------------------------------------- */
/* Recovery markers                                                          */
/* ------------------------------------------------------------------------- */

void hc_event_recovery_from(const char *action, const char *from,
							uint32_t epoch, uint64_t until_ms, const char *role)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_RECOVERY_FROM);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	hc_event_add_uuid(ev, "HAC-From", from);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Mode", "single");
	hc_event_addf(ev, "HAC-Epoch", "%u", epoch);
	hc_event_addf(ev, "HAC-Until", "%llu", (unsigned long long)until_ms);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Role",
								   zstr(role) ? hc_state2str(hc_globals.state) :
								   role);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Direction",
								   "out");

	hc_fire_event(HC_EVENT_RECOVERY_FROM, ev);
}

void hc_event_recoverys_from(const char *action, const char *from, int count,
							 uint32_t epoch)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_RECOVERYS_FROM);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	hc_event_add_uuid(ev, "HAC-From", from);
	hc_event_addf(ev, "HAC-Count", "%d", count);
	hc_event_addf(ev, "HAC-Epoch", "%u", epoch);

	hc_fire_event(HC_EVENT_RECOVERYS_FROM, ev);
}

void hc_event_recovery_finish(const char *from, const char *mode,
							  uint64_t duration_ms)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_RECOVERY_FINISH);

	if (!ev) {
		return;
	}

	hc_event_add_uuid(ev, "HAC-From", from);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Mode",
								   zstr(mode) ? "single" : mode);
	hc_event_addf(ev, "HAC-Duration-Ms", "%llu",
				  (unsigned long long)duration_ms);
	/* Stage 1 declares and finishes, it does not move calls (spec 11.1) */
	hc_event_addf(ev, "HAC-Recovered", "%d", 0);

	hc_fire_event(HC_EVENT_RECOVERY_FINISH, ev);
}

void hc_event_rejoin(const char *action, const char *from)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_REJOIN);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	hc_event_add_uuid(ev, "HAC-From", from);

	hc_fire_event(HC_EVENT_REJOIN, ev);
}

/* ------------------------------------------------------------------------- */
/* Node dead / safe mode / quarantine                                        */
/* ------------------------------------------------------------------------- */

/*
	* A MASTER was declared DEAD by the failure detector. This is the FD verdict
	* only; the recovery marker (recovery_from/recoverys_from) is published by the
	* failover-consider path and reported as handoff_cluster::redistribution.
	*/
void hc_event_node_dead(const char *peer_uuid, uint32_t peer_node_id)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_NODE_DEAD);

	if (!ev) {
		return;
	}

	hc_event_add_uuid(ev, "HAC-Peer-UUID", peer_uuid);
	hc_event_addf(ev, "HAC-Peer-Node-Id", "%08x", peer_node_id);

	hc_fire_event(HC_EVENT_NODE_DEAD, ev);
}

/*
	* The engine forced SAFE_MODE (e.g. an unrecoverable identity/anchor conflict
	* or an out-of-bounds clock). The node stops participating until it is fixed.
	*/
void hc_event_safe_mode(const char *reason)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_SAFE_MODE);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Reason",
								   zstr(reason) ? "safe-mode" : reason);

	hc_fire_event(HC_EVENT_SAFE_MODE, ev);
}

/* action: on | off ; reason: operator text or "-" */
void hc_event_quarantine(const char *action, const char *reason)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_QUARANTINE);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Reason",
								   zstr(reason) ? "-" : reason);

	hc_fire_event(HC_EVENT_QUARANTINE, ev);
}

/*
	* Redistribution (spec 10/11): the formulaV2 quota this node computed for a
 * dead master's recovery. HAC-Quota is this node's share (sessions/channels);
 * HAC-Total is R (the dead node's lost sessions); HAC-Unallocated is the tail
 * the fleet could not take; HAC-Mode is single|multi.
 */
void hc_event_redistribution(const char *target, const char *mode, uint32_t quota,
							 uint32_t total, uint32_t unallocated, int candidates)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_REDISTRIBUTION);

	if (!ev) {
		return;
	}

	hc_event_add_uuid(ev, "HAC-Target-UUID", target);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Mode",
								   zstr(mode) ? "-" : mode);
	hc_event_addf(ev, "HAC-Quota", "%u", quota);
	hc_event_addf(ev, "HAC-Total", "%u", total);
	hc_event_addf(ev, "HAC-Unallocated", "%u", unallocated);
	hc_event_addf(ev, "HAC-Candidates", "%d", candidates);
	hc_event_add_uuid(ev, "HAC-Assignment", hc_globals.assignment_hash);

	hc_fire_event(HC_EVENT_REDISTRIBUTION, ev);
}

/* ------------------------------------------------------------------------- */
/* state-actions                                                             */
/* ------------------------------------------------------------------------- */

/*
	* Result of one step of a state-actions run (spec state-actions). Fired once
	* per executed step:
	*   target  - the state this transition is heading to (MASTER/SLAVE/...)
	*   action  - the operation: start|stop|restart|rescan, or pause|resume
	*   profile - the managed sofia profile, or "-" for the global core-gate
	*   result  - ok | up | down | failed | timeout | error
	*/
void hc_event_state_action(const char *target, const char *action,
						   const char *profile, const char *result)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_STATE_ACTION);

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Target-State",
								   zstr(target) ? "-" : target);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   zstr(action) ? "-" : action);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Profile",
								   zstr(profile) ? "-" : profile);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Result",
								   zstr(result) ? "-" : result);
	hc_event_addf(ev, "HAC-Timeout-Ms", "%d",
				  hc_globals.config.state_action_timeout_ms);

	hc_fire_event(HC_EVENT_STATE_ACTION, ev);
}

/* ------------------------------------------------------------------------- */
/* Clock skew                                                                */
/* ------------------------------------------------------------------------- */

/* wallclock milliseconds -> ISO 8601 with millisecond precision */
static void hc_event_iso_ms(uint64_t ms, char *out, size_t len)
{
	time_t sec = (time_t)(ms / 1000);
	struct tm tm;
	size_t used;

	if (zstr(out) || !len) {
		return;
	}

	memset(&tm, 0, sizeof(tm));
	if (!gmtime_r(&sec, &tm) ||
		strftime(out, len, "%Y-%m-%dT%H:%M:%S", &tm) <= 0) {
		switch_copy_string(out, "unknown", len);
		return;
	}

	used = strlen(out);
	switch_snprintf(out + used, len - used, ".%03dZ", (int)(ms % 1000));
}

/*
 * Fired for every pulse in a drift zone (no rate limit: the monitoring
 * consumer deduplicates and fixes the clock). The delta is signed:
 *   +  local clock is ahead of the sender (its pulse looks "in the past")
 *   -  local clock is behind the sender (its pulse looks "in the future")
 * threshold_pct: 50 = drift-start (still accepted), 100 = exceeded (dropped).
 */
void hc_event_skew(const char *peer_uuid, uint32_t peer_node_id,
				   int64_t delta_ms, uint64_t bound_ms, int threshold_pct,
				   uint64_t pulse_ts)
{
	switch_event_t *ev = hc_event_new(HC_EVENT_SKEW);
	char iso[40];

	if (!ev) {
		return;
	}

	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Action",
								   threshold_pct >= 100 ? "exceeded" :
								   "drift-start");
	hc_event_add_uuid(ev, "HAC-Peer-UUID", peer_uuid);
	hc_event_addf(ev, "HAC-Peer-Node-Id", "%08x", peer_node_id);
	if (delta_ms >= 0) {
		hc_event_addf(ev, "HAC-Skew-Ms", "+%lld", (long long)delta_ms);
	} else {
		hc_event_addf(ev, "HAC-Skew-Ms", "-%lld", (long long)(-delta_ms));
	}
	hc_event_addf(ev, "HAC-Skew-Abs-Ms", "%lld",
				  (long long)(delta_ms < 0 ? -delta_ms : delta_ms));
	hc_event_addf(ev, "HAC-Skew-Bound-Ms", "%llu",
				  (unsigned long long)bound_ms);
	hc_event_addf(ev, "HAC-Threshold-Pct", "%d", threshold_pct);
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Direction",
								   delta_ms >= 0 ? "local-ahead" :
								   "local-behind");
	/*
	 * The module compares CLOCK_REALTIME, not switch_time_now(): the clock to
	 * fix is the system one (chrony/NTP). `fsctl sync_clock` aligns the
	 * internal FreeSWITCH clock separately and does not affect this check.
	 */
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Clock", "system");
	hc_event_iso_ms(pulse_ts, iso, sizeof(iso));
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "HAC-Pulse-Ts", iso);

	hc_fire_event(HC_EVENT_SKEW, ev);
}
