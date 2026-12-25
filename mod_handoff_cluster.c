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
 * mod_handoff_cluster.c -- Handoff Cluster Core (Stage 1)
 *
 * Clustering core for FreeSWITCH HA groups (RAID-6 model):
 *   - membership / quorum / deterministic role assignment (desired-masters,
 *     min-slaves, redistribute-threshold)
 *   - dual-phase majority handshake with PROPOSED_MASTER / PROPOSED_SLAVE
 *   - liveness detection: multicast pulse + application-level unicast probe
 *   - fencing epoch, recovery markers (recovery_from / recoverys_from)
 *   - handoff_claims (quota + per-row claim) for mod_handoff_takeover
 *   - clock hygiene (fsctl sync_clock / sync_clock_when_idle via pulse)
 *
 * Stage 1 scope: see promts/HANDOFF/mod_handoff_cluster_spec.md
 * Build artifacts go to /home/error/tmp, sources stay in the tree.
 */

#include "mod_handoff_cluster.h"
#include "hc_dhac.h"

SWITCH_MODULE_LOAD_FUNCTION(mod_handoff_cluster_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_handoff_cluster_shutdown);
SWITCH_MODULE_RUNTIME_FUNCTION(mod_handoff_cluster_runtime);

SWITCH_MODULE_DEFINITION(mod_handoff_cluster,
						 mod_handoff_cluster_load,
						 mod_handoff_cluster_shutdown,
						 mod_handoff_cluster_runtime);

hc_globals_t hc_globals;

/* ------------------------------------------------------------------------- */
/* Identity helpers                                                          */
/* ------------------------------------------------------------------------- */

static const char *hc_get_var(const char *name)
{
	/*
	 * switch_core_get_variable() returns a BORROWED pointer into the core var
	 * store -- no allocation. switch_core_get_variable_dup() strdup()s and the
	 * result was never freed (the caller copies it into hc_globals), leaking
	 * one buffer per load/reload.
	 */
	return switch_core_get_variable(name);
}

/*
 * Load node identity.
 * Priority: core variable (switch.conf.xml <settings> -> vars store),
 * fallback: parse switch.conf.xml directly.
 */
static switch_status_t hc_identity_load(void)
{
	const char *uuid = NULL;
	const char *name = NULL;
	switch_xml_t cfg = NULL, xml = NULL, settings = NULL, param = NULL;

	uuid = hc_get_var("switchs_uuid");
	if (zstr(uuid)) {
		if ((xml = switch_xml_open_cfg("switch.conf", &cfg, NULL))) {
			if ((settings = switch_xml_child(cfg, "settings"))) {
				for (param = switch_xml_child(settings, "param"); param; param = param->next) {
					const char *var = switch_xml_attr_soft(param, "name");
					const char *val = switch_xml_attr_soft(param, "value");
					if (!strcmp(var, "switchs_uuid") && !zstr(val)) {
						uuid = val;
					} else if (!strcmp(var, "switchname") && !zstr(val)) {
						name = val;
					}
				}
			}
			switch_xml_free(xml);
		}
	}

	if (zstr(uuid)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "HAC: switchs_uuid is not set (switch.conf.xml / platform)\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_copy_string(hc_globals.switchs_uuid, uuid, sizeof(hc_globals.switchs_uuid));
	switch_copy_string(hc_globals.switchname, zstr(name) ? "freeswitch" : name,
					   sizeof(hc_globals.switchname));
	gethostname(hc_globals.hostname, sizeof(hc_globals.hostname));

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: node identity: switchs_uuid=%s switchname=%s hostname=%s\n",
					  hc_globals.switchs_uuid, hc_globals.switchname, hc_globals.hostname);

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

/*
 * Extract the free-form reason that follows a two-token command
 * ("maintenance on <reason>", "quarantine on <reason>"). switch_separate_string
 * splits on single spaces and would truncate a multi-word reason at the second
 * token, so take everything after the sub-command verbatim.
 */
static const char *hc_reason_from_cmd(const char *cmd)
{
	const char *p = cmd;
	int tok = 0;

	if (zstr(cmd)) {
		return NULL;
	}
	while (*p) {
		while (*p == ' ') {
			p++;
		}
		if (!*p) {
			break;
		}
		tok++;
		while (*p && *p != ' ') {
			p++;
		}
		if (tok == 2) {
			while (*p == ' ') {
				p++;
			}
			return *p ? p : NULL;
		}
	}
	return NULL;
}

SWITCH_STANDARD_API(hc_api_function)
{
	char *mycmd = NULL;
	char *argv[4] = { 0 };
	int argc = 0;

	if (zstr(cmd)) {
		return hc_api_help(stream);
	}

	if ((mycmd = strdup(cmd))) {
		argc = switch_separate_string(mycmd, ' ', argv, (sizeof(argv) / sizeof(argv[0])));
	}

	if (argc < 1 || zstr(argv[0])) {
		stream->write_function(stream, "-USAGE: %s <command> [args]\n", HC_API_NAME);
		goto done;
	}

	if (!strcasecmp(argv[0], "help")) {
		hc_api_help(stream);
	} else if (!strcasecmp(argv[0], "version")) {
		hc_api_version(stream);
	} else if (!strcasecmp(argv[0], "debug")) {
		hc_api_debug(stream, argc > 1 ? argv[1] : NULL);
	} else if (!strcasecmp(argv[0], "status")) {
		hc_api_status(stream, argc > 1 && !strcasecmp(argv[1], "json"));
	} else if (!strcasecmp(argv[0], "maintenance")) {
		hc_api_maintenance(stream, argc > 1 ? argv[1] : NULL,
						   hc_reason_from_cmd(cmd));
	} else if (!strcasecmp(argv[0], "quarantine")) {
		hc_api_quarantine(stream, argc > 1 ? argv[1] : NULL,
						  hc_reason_from_cmd(cmd));
	} else if (!strcasecmp(argv[0], "sync_clock")) {
		hc_api_sync_clock(stream, SWITCH_FALSE);
	} else if (!strcasecmp(argv[0], "sync_clock_when_idle")) {
		hc_api_sync_clock(stream, SWITCH_TRUE);
	} else if (!strcasecmp(argv[0], "reload")) {
		hc_api_reload(stream);
	} else {
		stream->write_function(stream, "-ERR unknown command '%s'\n", argv[0]);
	}

done:
	switch_safe_free(mycmd);
	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* Module lifecycle                                                          */
/* ------------------------------------------------------------------------- */

SWITCH_MODULE_LOAD_FUNCTION(mod_handoff_cluster_load)
{
	switch_api_interface_t *api_interface;

	memset(&hc_globals, 0, sizeof(hc_globals));
	hc_globals.pool = pool;
	hc_globals.state = HC_STATE_BOOT;
	hc_globals.running = 0;
	hc_globals.debug = 0;

	switch_mutex_init(&hc_globals.mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&hc_globals.dead_lock, SWITCH_MUTEX_NESTED, pool);

	switch_copy_string(hc_globals.runtime_uuid, switch_core_get_uuid(),
					   sizeof(hc_globals.runtime_uuid));

	if (hc_identity_load() != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_TERM;
	}

	/*
	 * Reserve the event subclasses BEFORE the configuration is read: a failed
	 * first load must be observable as handoff_cluster::config_error, and an
	 * ESL consumer may subscribe from the moment the module appears.
	 */
	if (hc_events_reserve_subclasses() != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_TERM;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "HAC: loading configuration...\n");
	if (hc_config_load(SWITCH_FALSE) != SWITCH_STATUS_SUCCESS) {
		hc_events_free_subclasses();
		return SWITCH_STATUS_TERM;
	}

	/*
	 * Create the libdhac engine from the parsed configuration and cross-check
	 * CFG_HASH (the historical "shadow" step 5a). The context is created here
	 * but only brought online -- ticked and emitting pulses -- by
	 * hc_transport_start() -> hc_dhac_live_start().
	 */
	hc_dhac_shadow_start();

	/*
	 * Maintenance anchor (spec 7.2): read after the identity is known and
	 * before the transport starts, so the very first pulse already carries
	 * role=MAINTENANCE. An identity mismatch parks the module in SAFE_MODE
	 * and the runtime skips the transport start below.
	 */
	hc_maint_load();
	/*
	 * Quarantine anchor (spec QUARANTINE): its own file, read after the
	 * identity. When set, the node is VISIBLE in the map but does not vote;
	 * QUARANTINE takes precedence over MAINTENANCE.
	 */
	hc_quarantine_load();

	/*
	 * Subscribe to mod_handoff_takeover's start/done events (spec 11). Bind
	 * is by subclass name, so it works no matter which module loaded first
	 * and regardless of whether takeover is loaded at all.
	 */
	hc_takeover_bind();

	/*
	 * state-actions (spec state-actions): bind mod_sofia PUBLISH/UNPUBLISH/
	 * FAILURE and prepare the worker mutex/cond. Harmless when mod_sofia is
	 * not loaded -- the binds simply never fire.
	 */
	hc_state_action_init();

	/* Transport (sockets, peer table, group key). A bad interface/multicast
	 * address is reported as ERROR (spec A8) but does not unload the module:
	 * the runtime stays alive in SAFE_MODE so that status/reload work. */
	if (hc_transport_init() != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: transport init failed; runtime will enter SAFE_MODE\n");
		hc_globals.state = HC_STATE_SAFE_MODE;
	}

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	SWITCH_ADD_API(api_interface, HC_API_NAME, "Handoff Cluster Core API", hc_api_function,
				   "help | version | status [json] | debug raw|off | "
				   "maintenance status|on [reason]|off|reinit [reason] | "
				   "quarantine status|on [reason]|off | "
				   "sync_clock | sync_clock_when_idle | reload");

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: %s loaded (group=%s, desired-masters=%d, min-slaves=%d)\n",
					  HC_MODNAME, hc_globals.config.group_name,
					  hc_globals.config.desired_masters, hc_globals.config.min_slaves);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_RUNTIME_FUNCTION(mod_handoff_cluster_runtime)
{
	hc_globals.running = 1;

	if (hc_globals.state != HC_STATE_SAFE_MODE && hc_globals.sock) {
		if (hc_transport_start() == SWITCH_STATUS_SUCCESS) {
			hc_globals.state = HC_STATE_STARTING;
			if (hc_membership_start() != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "HAC: membership start failed\n");
			}
			if (hc_handshake_start() != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "HAC: handshake start failed\n");
			}
		} else {
			hc_globals.state = HC_STATE_SAFE_MODE;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: transport start failed; entering SAFE_MODE\n");
		}
	} else if (hc_globals.state != HC_STATE_SAFE_MODE) {
		hc_globals.state = HC_STATE_SAFE_MODE;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: runtime started (state=%s)\n", hc_state2str(hc_globals.state));

	/*
	 * Core-gate bootstrap (spec state-actions): unless the node is already a
	 * MASTER it must not take new sessions until the first role commit
	 * decides. The profiles are NOT touched here -- only the core gate.
	 */
	hc_state_action_bootstrap();

	/*
	 * Stage 1: transport threads are running (hc_transport.c). The membership
	 * (FD/probes) and handshake/roles layers will be plugged in here next.
	 */
	while (hc_globals.running) {
		switch_yield(1000000); /* 1s */
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "HAC: runtime stopped\n");

	return SWITCH_STATUS_TERM;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_handoff_cluster_shutdown)
{
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "HAC: unloading...\n");

	hc_globals.running = 0;

	hc_state_action_shutdown();
	hc_takeover_unbind();

	hc_handshake_stop();
	hc_membership_stop();
	hc_transport_shutdown();

	hc_events_free_subclasses();

	hc_dhac_shadow_stop();
	hc_config_cleanup();

	return SWITCH_STATUS_SUCCESS;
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
