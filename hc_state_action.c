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
 * hc_state_action.c -- state-actions for mod_handoff_cluster (spec state-actions)
 *
 * Every node-state transition runs a short action program:
 *
 *   1. global core-gate (independent of the profiles)
 *        target != MASTER  -> `fsctl pause`   at the START of the run
 *        target == MASTER  -> `fsctl resume`  at the END   of the run
 *      `fsctl pause` sets SCF_NO_NEW_SESSIONS: the node stops taking new
 *      calls but lets the running ones live. It is the coarse, always-on
 *      half of the transition.
 *
 *   2. per-profile ops (only for managed profiles and only when the target
 *      is one of MASTER / SLAVE / MAINTENANCE)
 *        find <role state="<target>"> in the profile and run
 *        `sofia profile <name> <op>`  with op in start|stop|restart|rescan
 *
 * The work runs on ONE short-lived detached thread per transition. A new
 * transition SUPERSEDES the running one: it sets the cooperative stop flag,
 * wakes the waiter and starts a fresh worker. A join is impossible -- the
 * caller is the handshake thread and blocking its tick would stall the map
 * commit -- so the old worker exits on its own at the next stop check.
 *
 * Confirmation is EVENT driven: the worker subscribes to mod_sofia's
 * PUBLISH (profile up), UNPUBLISH (profile down) and FAILURE (start failed)
 * events and finishes the wait as soon as one arrives for the profile it is
 * waiting on, or when default-timeout-ms expires. There is no polling.
 *
 * Locking: sa_lock guards act_cur / act_gen / sa_active and the per-profile
 * status table. Events are ALWAYS fired with sa_lock released, because the
 * event dispatcher runs user code (an ESL handler that calls
 * `handoff_cluster status` would otherwise deadlock on sa_lock).
 */

#include "mod_handoff_cluster.h"

#include <stdlib.h>
#include <string.h>

/* Per-profile confirmation status, shown by `status` (spec 13.3.1). */
#define HC_SA_MAX_STATUS 32
typedef struct hc_sa_status_s {
	char name[64];
	char status[16];
	uint64_t ts;
} hc_sa_status_t;

/*
 * One action run. Owned by the worker thread that is running it; the only
 * cross-thread fields are the ones touched under sa_lock (stop, wait_*).
 */
typedef struct hc_action_ctx {
	int gen;                     /* generation: != act_gen -> superseded       */
	hc_state_t target;           /* state this transition heads to            */
	char target_str[24];         /* target as text, for the event             */
	volatile int stop;           /* cooperative cancel                         */
	char wait_profile[64];       /* profile the worker is waiting on          */
	int wait_done;               /* set by the event handler                  */
	char wait_result[16];        /* up | down | failed                        */
} hc_action_ctx_t;

static switch_mutex_t *sa_lock;
static switch_thread_cond_t *sa_cond;      /* worker waits, handler signals    */
static switch_thread_cond_t *sa_idle_cond; /* shutdown waits for workers       */
static hc_action_ctx_t *act_cur;           /* the running worker (or NULL)     */
static int act_gen;                        /* monotonic generation counter     */
static int sa_active;                      /* number of live workers           */
static volatile int sa_shutting_down;
static int sa_ready;

static hc_sa_status_t sa_status[HC_SA_MAX_STATUS];
static int sa_status_n;

/* ------------------------------------------------------------------------- */
/* per-profile status table (dump only)                                      */
/* ------------------------------------------------------------------------- */

static void hc_sa_status_set_locked(const char *name, const char *status)
{
	int i;

	if (zstr(name) || zstr(status)) {
		return;
	}

	for (i = 0; i < sa_status_n; i++) {
		if (!strcmp(sa_status[i].name, name)) {
			switch_copy_string(sa_status[i].status, status, sizeof(sa_status[i].status));
			sa_status[i].ts = hc_mono_ms();
			return;
		}
	}

	if (sa_status_n >= HC_SA_MAX_STATUS) {
		return;
	}
	switch_copy_string(sa_status[sa_status_n].name, name,
					   sizeof(sa_status[sa_status_n].name));
	switch_copy_string(sa_status[sa_status_n].status, status,
					   sizeof(sa_status[sa_status_n].status));
	sa_status[sa_status_n].ts = hc_mono_ms();
	sa_status_n++;
}

static const char *hc_sa_status_get_locked(const char *name)
{
	int i;

	for (i = 0; i < sa_status_n; i++) {
		if (!strcmp(sa_status[i].name, name)) {
			return sa_status[i].status;
		}
	}
	return "-";
}

/* ------------------------------------------------------------------------- */
/* profile helpers                                                           */
/* ------------------------------------------------------------------------- */

/* 1 when the profile is managed (has the full role set), 0 otherwise */
static int hc_sa_managed(const char *profile)
{
	hc_profile_action_t *pa;

	if (zstr(profile)) {
		return 0;
	}
	for (pa = hc_globals.config.state_actions; pa; pa = pa->next) {
		if (pa->role_count > 0 && !strcmp(pa->name, profile)) {
			return 1;
		}
	}
	return 0;
}

static hc_profile_role_t *hc_sa_role_for(hc_profile_action_t *pa, hc_state_t state)
{
	int i;

	for (i = 0; i < pa->role_count; i++) {
		if (pa->roles[i].state == state) {
			return &pa->roles[i];
		}
	}
	return NULL;
}

/*
 * Run one core/sofia command. Returns 1 on a clean dispatch, 0 when the API
 * failed or answered with "-ERR ...". Never fires an event (the caller does).
 */
static int hc_sa_exec(const char *api, const char *arg, const char *action)
{
	switch_stream_handle_t stream = { 0 };
	switch_status_t st;
	int ok = 1;

	SWITCH_STANDARD_STREAM(stream);
	st = switch_api_execute(api, arg, NULL, &stream);
	if (st != SWITCH_STATUS_SUCCESS) {
		ok = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-action %s: cannot execute '%s %s'\n",
						  action, api, arg);
	} else if (!zstr((char *)stream.data) && *(char *)stream.data == '-') {
		ok = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-action %s: %s %s -> %s",
						  action, api, arg, (char *)stream.data);
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
						  "HAC: state-action %s: %s %s dispatched\n",
						  action, api, arg);
	}
	switch_safe_free(stream.data);
	return ok;
}

/* ------------------------------------------------------------------------- */
/* worker                                                                    */
/* ------------------------------------------------------------------------- */

static int hc_sa_aborted(hc_action_ctx_t *ctx)
{
	int aborted;

	switch_mutex_lock(sa_lock);
	aborted = ctx->stop || ctx->gen != act_gen || sa_shutting_down;
	switch_mutex_unlock(sa_lock);
	return aborted;
}

/*
 * Wait for the mod_sofia event that confirms the profile op, bounded by
 * default-timeout-ms. Returns NULL when the run was superseded (no event is
 * fired for an aborted step), otherwise "up"/"down"/"failed"/"timeout".
 */
static const char *hc_sa_wait(hc_action_ctx_t *ctx, const char *profile)
{
	int timeout = hc_globals.config.state_action_timeout_ms;
	uint64_t deadline;
	const char *result = NULL;

	/* config already clamps, but keep the worker self-consistent */
	if (timeout < HC_STATE_ACTION_TIMEOUT_MIN_MS) {
		timeout = HC_STATE_ACTION_TIMEOUT_MIN_MS;
	} else if (timeout > HC_STATE_ACTION_TIMEOUT_MAX_MS) {
		timeout = HC_STATE_ACTION_TIMEOUT_MAX_MS;
	}
	deadline = hc_mono_ms() + (uint64_t)timeout;

	switch_mutex_lock(sa_lock);
	switch_copy_string(ctx->wait_profile, profile, sizeof(ctx->wait_profile));
	ctx->wait_done = 0;
	ctx->wait_result[0] = '\0';

	for (;;) {
		int64_t remain;

		if (ctx->wait_done || ctx->stop || ctx->gen != act_gen) {
			break;
		}
		remain = (int64_t)deadline - (int64_t)hc_mono_ms();
		if (remain <= 0) {
			break;
		}
		switch_thread_cond_timedwait(sa_cond, sa_lock,
									 (switch_interval_time_t)(remain * 1000));
	}

	if (ctx->wait_done) {
		result = ctx->wait_result[0] ? ctx->wait_result : "ok";
		hc_sa_status_set_locked(profile, result);
	} else if (ctx->stop || ctx->gen != act_gen || sa_shutting_down) {
		result = NULL;   /* superseded: stay silent */
	} else {
		result = "timeout";
		hc_sa_status_set_locked(profile, result);
	}
	switch_mutex_unlock(sa_lock);

	return result;
}

static void hc_sa_ctx_free(hc_action_ctx_t *ctx)
{
	switch_mutex_lock(sa_lock);
	if (act_cur == ctx) {
		act_cur = NULL;
	}
	if (sa_active > 0) {
		sa_active--;
	}
	if (sa_active <= 0) {
		switch_thread_cond_broadcast(sa_idle_cond);
	}
	switch_mutex_unlock(sa_lock);
	free(ctx);
}

/*
 * Apply the core-gate (`fsctl pause` / `fsctl resume`) ATOMICALLY with respect
 * to a superseding transition: the "am I still current?" test and the API call
 * run while holding sa_lock, so a newer transition cannot slip its own gate
 * between our check and our call. Without this, an old MASTER worker could
 * pass hc_sa_aborted(), a new SLAVE worker could run `fsctl pause`, and the old
 * worker would then run `fsctl resume` -- leaving a SLAVE accepting calls.
 *
 * sa_lock is SWITCH_MUTEX_NESTED and `fsctl` is a fast, non-reentrant core
 * command (it never fires sofia PUBLISH/UNPUBLISH/FAILURE), so holding the lock
 * across the call cannot deadlock. The event is fired after the lock is
 * released, as everywhere else in this file. Returns 1 if the gate was applied.
 */
static int hc_sa_gate(hc_action_ctx_t *ctx, const char *op)
{
	int applied = 0;
	int ok = 0;

	switch_mutex_lock(sa_lock);
	if (!ctx->stop && ctx->gen == act_gen && !sa_shutting_down) {
		ok = hc_sa_exec("fsctl", op, op);
		applied = 1;
	}
	switch_mutex_unlock(sa_lock);

	if (applied) {
		hc_event_state_action(ctx->target_str, op, "-", ok ? "ok" : "error");
	}
	return applied;
}

static void *SWITCH_THREAD_FUNC hc_sa_worker(switch_thread_t *thread, void *obj)
{
	hc_action_ctx_t *ctx = obj;
	hc_profile_action_t *pa;
	int resume_gate;

	(void)thread;
	resume_gate = (ctx->target == HC_STATE_MASTER);

	/*
	 * Non-MASTER targets gate the core FIRST: stop accepting new sessions
	 * before the profiles are reconfigured.
	 */
	if (!resume_gate) {
		hc_sa_gate(ctx, "pause");
	}

	/*
	 * Profile ops only for the three role states. STARTING, the two
	 * PROPOSED_* states, SAFE_MODE and QUARANTINE only get the global gate.
	 */
	if (ctx->target == HC_STATE_MASTER || ctx->target == HC_STATE_SLAVE ||
		ctx->target == HC_STATE_MAINTENANCE) {
		for (pa = hc_globals.config.state_actions; pa; pa = pa->next) {
			hc_profile_role_t *role;
			char arg[160];

			if (pa->role_count <= 0) {
				continue;   /* declared, not managed */
			}
			role = hc_sa_role_for(pa, ctx->target);
			if (!role) {
				continue;
			}
			if (hc_sa_aborted(ctx)) {
				break;
			}

			switch_mutex_lock(sa_lock);
			hc_sa_status_set_locked(pa->name, "pending");
			switch_mutex_unlock(sa_lock);

			switch_snprintf(arg, sizeof(arg), "profile %s %s", pa->name, role->op);
			if (!hc_sa_exec("sofia", arg, role->op)) {
				switch_mutex_lock(sa_lock);
				hc_sa_status_set_locked(pa->name, "error");
				switch_mutex_unlock(sa_lock);
				hc_event_state_action(ctx->target_str, role->op, pa->name, "error");
				continue;   /* dispatch failed: nothing to wait for */
			}

			{
				const char *res = hc_sa_wait(ctx, pa->name);

				if (res) {
					hc_event_state_action(ctx->target_str, role->op, pa->name, res);
				}
			}
		}
	}

	/* MASTER last: re-open the core only after the profiles are up. */
	if (resume_gate) {
		hc_sa_gate(ctx, "resume");
	}

	hc_sa_ctx_free(ctx);
	return NULL;
}

/* ------------------------------------------------------------------------- */
/* event subscription                                                        */
/* ------------------------------------------------------------------------- */

/*
 * Confirm a profile op from mod_sofia's own events:
 *   PUBLISH   -> up
 *   UNPUBLISH -> down
 *   FAILURE   -> failed
 * Only events for a MANAGED profile and only while the worker is waiting for
 * that profile are consumed; everything else is ignored.
 */
static void hc_sa_ev(switch_event_t *event)
{
	const char *mod, *prof, *result;
	hc_action_ctx_t *ctx;

	if (!event || sa_shutting_down) {
		return;
	}

	mod = switch_event_get_header(event, "module_name");
	if (zstr(mod) || strcmp(mod, "mod_sofia")) {
		return;
	}
	prof = switch_event_get_header(event, "profile_name");
	if (zstr(prof) || !hc_sa_managed(prof)) {
		return;
	}

	switch (event->event_id) {
	case SWITCH_EVENT_PUBLISH:
		result = "up";
		break;
	case SWITCH_EVENT_UNPUBLISH:
		result = "down";
		break;
	case SWITCH_EVENT_FAILURE:
		result = "failed";
		break;
	default:
		return;
	}

	switch_mutex_lock(sa_lock);
	ctx = act_cur;
	if (ctx && !strcmp(ctx->wait_profile, prof)) {
		switch_copy_string(ctx->wait_result, result, sizeof(ctx->wait_result));
		ctx->wait_done = 1;
		switch_thread_cond_signal(sa_cond);
	}
	switch_mutex_unlock(sa_lock);
}

/* ------------------------------------------------------------------------- */
/* public API                                                                */
/* ------------------------------------------------------------------------- */

switch_status_t hc_state_action_init(void)
{
	if (sa_ready) {
		return SWITCH_STATUS_SUCCESS;
	}

	act_cur = NULL;
	act_gen = 0;
	sa_active = 0;
	sa_shutting_down = 0;
	sa_status_n = 0;

	if (switch_mutex_init(&sa_lock, SWITCH_MUTEX_NESTED, hc_globals.pool) !=
		SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: state-actions: cannot create the mutex\n");
		return SWITCH_STATUS_FALSE;
	}
	if (switch_thread_cond_create(&sa_cond, hc_globals.pool) != SWITCH_STATUS_SUCCESS ||
		switch_thread_cond_create(&sa_idle_cond, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: state-actions: cannot create a condition variable\n");
		return SWITCH_STATUS_FALSE;
	}

	sa_ready = 1;

	/*
	 * Bind by subclass name: the load order of mod_sofia and this module does
	 * not matter, and the bind is harmless when mod_sofia is absent.
	 */
	if (switch_event_bind(HC_MODNAME, SWITCH_EVENT_PUBLISH, SWITCH_EVENT_SUBCLASS_ANY,
						  hc_sa_ev, NULL) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-actions: cannot bind SWITCH_EVENT_PUBLISH\n");
	}
	if (switch_event_bind(HC_MODNAME, SWITCH_EVENT_UNPUBLISH, SWITCH_EVENT_SUBCLASS_ANY,
						  hc_sa_ev, NULL) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-actions: cannot bind SWITCH_EVENT_UNPUBLISH\n");
	}
	if (switch_event_bind(HC_MODNAME, SWITCH_EVENT_FAILURE, SWITCH_EVENT_SUBCLASS_ANY,
						  hc_sa_ev, NULL) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-actions: cannot bind SWITCH_EVENT_FAILURE\n");
	}

	return SWITCH_STATUS_SUCCESS;
}

void hc_state_action_shutdown(void)
{
	int waited = 0;

	if (!sa_ready) {
		return;
	}

	/*
	 * The core-gate belongs to this module: a node we paused (any state but
	 * MASTER -- the bootstrap and every non-MASTER transition run `fsctl
	 * pause`) must not keep SCF_NO_NEW_SESSIONS after the module is gone.
	 * Without this the node silently stops accepting calls post-unload.
	 */
	if (hc_globals.state != HC_STATE_MASTER) {
		hc_sa_exec("fsctl", "resume", "resume");
	}

	sa_shutting_down = 1;

	switch_mutex_lock(sa_lock);
	if (act_cur) {
		act_cur->stop = 1;
	}
	switch_thread_cond_broadcast(sa_cond);
	/*
	 * The workers are detached, so a join is impossible: wait, bounded, until
	 * they all leave before the module pool is torn down.
	 */
	while (sa_active > 0 && waited < 5000) {
		switch_thread_cond_timedwait(sa_idle_cond, sa_lock, 200000);   /* 200 ms */
		waited += 200;
	}
	if (sa_active > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-actions: %d worker(s) still running at unload\n",
						  sa_active);
	}
	switch_mutex_unlock(sa_lock);

	switch_event_unbind_callback(hc_sa_ev);

	sa_ready = 0;
}

void hc_state_action_transition(hc_state_t old_state, hc_state_t new_state)
{
	hc_action_ctx_t *ctx, *old;
	switch_threadattr_t *thd_attr = NULL;
	switch_thread_t *th;
	switch_status_t st;

	(void)old_state;

	if (!sa_ready || sa_shutting_down) {
		return;
	}

	ctx = malloc(sizeof(*ctx));
	if (!ctx) {
		return;
	}
	memset(ctx, 0, sizeof(*ctx));
	ctx->target = new_state;
	switch_copy_string(ctx->target_str, hc_state2str(new_state), sizeof(ctx->target_str));

	switch_mutex_lock(sa_lock);
	act_gen++;
	ctx->gen = act_gen;
	old = act_cur;
	if (old) {
		old->stop = 1;   /* supersede: the previous run gives way */
	}
	act_cur = ctx;
	sa_active++;
	switch_thread_cond_broadcast(sa_cond);   /* wake the old waiter so it exits */
	switch_mutex_unlock(sa_lock);

	switch_threadattr_create(&thd_attr, hc_globals.pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	st = switch_thread_create(&th, thd_attr, hc_sa_worker, ctx, hc_globals.pool);
	if (st != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: state-actions: cannot start the worker for %s\n",
						  ctx->target_str);
		switch_mutex_lock(sa_lock);
		if (act_cur == ctx) {
			act_cur = NULL;
		}
		if (sa_active > 0) {
			sa_active--;
		}
		if (sa_active <= 0) {
			switch_thread_cond_broadcast(sa_idle_cond);
		}
		switch_mutex_unlock(sa_lock);
		free(ctx);
	}
}

/*
 * Enforce the core-gate at runtime start: unless the node is already a
 * MASTER it must not take new sessions. Runs synchronously (a quick API
 * call) from the runtime thread before the first pulse.
 */
void hc_state_action_bootstrap(void)
{
	int ok;

	if (!sa_ready) {
		return;
	}

	if (hc_globals.state == HC_STATE_MASTER) {
		return;
	}

	ok = hc_sa_exec("fsctl", "pause", "pause");
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: state-actions: bootstrap fsctl pause (state=%s) -> %s\n",
					  hc_state2str(hc_globals.state), ok ? "ok" : "error");
	hc_event_state_action(hc_state2str(hc_globals.state), "pause", "-",
						  ok ? "ok" : "error");
}

void hc_state_action_dump(switch_stream_handle_t *stream, int json)
{
	hc_profile_action_t *pa;
	int total = 0, managed = 0;

	if (!stream) {
		return;
	}

	for (pa = hc_globals.config.state_actions; pa; pa = pa->next) {
		total++;
		if (pa->role_count > 0) {
			managed++;
		}
	}

	if (json) {
		int first = 1;

		stream->write_function(stream,
			"\"state_actions\":{\"profiles\":%d,\"managed\":%d,\"timeout_ms\":%d,\"items\":[",
			total, managed, hc_globals.config.state_action_timeout_ms);

		switch_mutex_lock(sa_lock);
		for (pa = hc_globals.config.state_actions; pa; pa = pa->next) {
			int i;
			const char *status = hc_sa_status_get_locked(pa->name);

			stream->write_function(stream, "%s{\"name\":\"%s\",\"managed\":%s,\"roles\":{",
								   first ? "" : ",", pa->name,
								   pa->role_count > 0 ? "true" : "false");
			for (i = 0; i < pa->role_count; i++) {
				stream->write_function(stream, "%s\"%s\":\"%s\"",
									   i ? "," : "",
									   hc_state2str(pa->roles[i].state),
									   pa->roles[i].op);
			}
			stream->write_function(stream, "},\"status\":\"%s\"}", status);
			first = 0;
		}
		switch_mutex_unlock(sa_lock);

		stream->write_function(stream, "]},");
		return;
	}

	stream->write_function(stream, "state-actions: profiles=%d managed=%d timeout=%dms\n",
						   total, managed, hc_globals.config.state_action_timeout_ms);

	switch_mutex_lock(sa_lock);
	for (pa = hc_globals.config.state_actions; pa; pa = pa->next) {
		int i;
		const char *status = hc_sa_status_get_locked(pa->name);

		stream->write_function(stream, "  profile %s%s", pa->name,
							   pa->role_count > 0 ? "" : " (not managed)");
		if (pa->role_count > 0) {
			for (i = 0; i < pa->role_count; i++) {
				stream->write_function(stream, " %s=%s",
									   hc_state2str(pa->roles[i].state),
									   pa->roles[i].op);
			}
			stream->write_function(stream, " status=%s", status);
		}
		stream->write_function(stream, "\n");
	}
	switch_mutex_unlock(sa_lock);
}

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
