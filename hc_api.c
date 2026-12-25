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
 * hc_api.c -- API commands for mod_handoff_cluster
 *
 * Commands (spec 13.3):
 *   handoff_cluster help
 *   handoff_cluster status [json]
 *   handoff_cluster debug raw|off
 *   handoff_cluster maintenance status|on [reason]|off|reinit [reason]
 *   handoff_cluster sync_clock
 *   handoff_cluster sync_clock_when_idle
 *   handoff_cluster reload
 */

#include "mod_handoff_cluster.h"
#include "hc_dhac.h"

/*
 * Module version. Kept separate from `status` so monitoring can poll it
 * cheaply and detect a mixed-version cluster during a rolling upgrade.
 */
switch_status_t hc_api_version(switch_stream_handle_t *stream)
{
	stream->write_function(stream,
		"+OK version=%s proto=v%d group=%s node_id=%08x\n",
		HC_VERSION, HC_PROTO_VER,
		hc_globals.config.group_name ? hc_globals.config.group_name : "",
		hc_globals.node_id);
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_api_help(switch_stream_handle_t *stream)
{
 stream->write_function(stream, "Usage: %s <command> [args]\n", HC_API_NAME);
 stream->write_function(stream,
 	"  help                        - this list\n");
 stream->write_function(stream,
 	"  version                     - module version (X.Y.Z), protocol and "
 	"node_id\n");
 stream->write_function(stream,
 	"  status [json]               - cluster state, peers, counters "
 	"(json for machines)\n");
 stream->write_function(stream,
 	"  debug raw|off               - dump every pulse on the wire (tx/rx)\n");
 stream->write_function(stream,
 	"  maintenance status          - anchor file, local identity, "
 	"conflicts\n");
 stream->write_function(stream,
 	"  maintenance on [reason]     - park this node: role MAINTENANCE, "
 	"anchor written\n");
 stream->write_function(stream,
 	"  maintenance off             - remove the anchor, re-enter as SLAVE "
 	"(R1)\n");
 stream->write_function(stream,
 	"  maintenance reinit [reason] - adopt the current identity into the "
 	"anchor\n"
 	"                                (stays parked; for a re-provisioned "
 	"or cloned node)\n");
 stream->write_function(stream,
 	"  quarantine status           - quarantine anchor file and reason\n");
 stream->write_function(stream,
 	"  quarantine on [reason]      - park this node: role QUARANTINE "
 	"(visible in the\n"
 	"                                map, never votes), anchor written\n");
 stream->write_function(stream,
 	"  quarantine off              - remove the anchor, re-enter the "
 	"cluster\n");
 stream->write_function(stream,
 	"  sync_clock                  - fsctl sync_clock through the pulse "
 	"(spec 12)\n");
 stream->write_function(stream,
 	"  sync_clock_when_idle        - fsctl sync_clock_when_idle through "
 	"the pulse\n");
 stream->write_function(stream,
 	"  reload                      - reload handoff_cluster.conf.xml\n");
 stream->write_function(stream,
 	"Notes:\n"
 	"  roles are computed locally from the view (self + alive peers); peers "
 	"do not\n"
 	"  assign them -- an assignment is committed only with an ACK "
 	"majority.\n"
 	"  maintenance is operator intent: it lives in the anchor file and "
 	"survives a\n"
 	"  restart; the role map itself is never persisted (it is derived from "
 	"pulses).\n"
 	"  quarantine is operator intent too (its own anchor file): the node "
 	"stays\n"
 	"  visible in the map but does not vote; QUARANTINE wins over "
 	"MAINTENANCE.\n");

 return SWITCH_STATUS_SUCCESS;
}

/*
 * debug on|off|raw
 *
 * `raw` additionally dumps every outgoing PULSE/PROXY_STATE packet as a
 * decoded field list. The dump goes through hc_pulse_decode(), i.e. the same
 * code path the receiver uses (verify-before-parse + MAC check), so the log
 * proves what a peer will actually parse, not what the sender intended.
 */
switch_status_t hc_api_debug(switch_stream_handle_t *stream, const char *arg)
{
 switch_bool_t on;
 int raw = 0;

 if (zstr(arg)) {
 	stream->write_function(stream,
 		"-USAGE: %s debug raw|off\n", HC_API_NAME);
 	return SWITCH_STATUS_FALSE;
 }

 if (!strcasecmp(arg, "raw")) {
 	on = SWITCH_TRUE;
 	raw = 1;
 } else if (!strcasecmp(arg, "off")) {
 	on = SWITCH_FALSE;
 } else {
 	stream->write_function(stream,
 		"-ERR expected 'raw' or 'off'\n");
 	return SWITCH_STATUS_FALSE;
 }

 hc_globals.debug = on;
 hc_globals.dump_pulse = raw;

 switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
 				  "HAC: debug output %s\n",
 				  raw ? "enabled (raw pulse dump)" : "disabled");
 hc_fire_event(HC_EVENT_DEBUG_CHANGED, NULL);

 stream->write_function(stream, "+OK debug %s\n", raw ? "raw" : "off");
 return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_api_status(switch_stream_handle_t *stream, int json)
{
	hc_config_t *c = &hc_globals.config;
	hc_member_t *m = NULL;
	int members = 0;
	int64_t pulse_age = -1, probe_age = -1, sess_age = -1;
	uint64_t now_ms = hc_mono_ms();
	char cfg_hash[HC_HASH_HEX_LEN];

	hc_cfg_hash_hex(cfg_hash);

	for (m = c->members; m; m = m->next) {
		members++;
	}

	/*
	 * "I answer probes but do not publish" is a distinct failure mode (it is
	 * exactly what a broken reload used to cause). Show both ages separately.
	 */
	if (hc_globals.last_pulse_ms) {
		pulse_age = (int64_t)(now_ms - hc_globals.last_pulse_ms);
	}
	/* -1 = no SESSIONS sample yet; otherwise the age of the last one */
	if (hc_globals.local_sessions_ms && hc_globals.local_sessions_ms <= now_ms) {
		sess_age = (int64_t)(now_ms - hc_globals.local_sessions_ms);
	}
	if (hc_globals.last_probe_sent_ms) {
		probe_age = (int64_t)(now_ms - hc_globals.last_probe_sent_ms);
	}

	if (json) {
		stream->write_function(stream,
			"{\"version\":\"%s\",\"group\":\"%s\",\"proto\":\"v3\","
			"\"node_id\":%u,\"cfg_hash\":\"%s\","
			"\"state\":\"%s\",\"epoch\":%u,\"tenure\":%u,"
			"\"assignment_hash\":\"%s\",\"desired_masters\":%d,\"min_slaves\":%d,"
			"\"redistribute_threshold\":%d,\"members\":%d,\"alive\":%d,"
			"\"switchs_uuid\":\"%s\",\"switchname\":\"%s\",\"hostname\":\"%s\","
			"\"runtime_uuid\":\"%s\",\"debug\":%s,"
			"\"transport\":{\"interface\":\"%s\",\"mode\":\"%s\",\"multicast\":\"%s\","
			"\"port\":%d,\"iface_ip\":\"%s\",\"iface_ip_source\":\"%s\","
			"\"started\":%s,\"deferred\":%s,"
			"\"last_pulse_age_ms\":%lld,\"last_probe_age_ms\":%lld},"
			"\"proxy\":{\"enabled\":%s,\"port\":%d,\"setid\":%d,\"sent\":%llu,"
			"\"session_interval\":%d,\"sessions\":%u,\"sessions_age_ms\":%lld},"
			"\"load\":{\"session_interval\":%d,\"cpu_idle_pct\":%d,"
			"\"sessions\":%u,\"session_limit\":%u,\"sessions_age_ms\":%lld},"
			"\"counters\":{\"packets_sent\":%llu,\"packets_recv\":%llu,"
			"\"packets_dup\":%llu,\"garbage\":%llu,\"hmac_fail\":%llu,"
			"\"short_pkt\":%llu,\"bad_magic\":%llu,\"bad_ver\":%llu,"
			"\"bad_group\":%llu,\"unknown_node\":%llu,\"stale_ts\":%llu,"
			"\"malformed_tlv\":%llu,\"critical_tlv\":%llu,"
			"\"legacy_v2\":%llu,\"ip_mismatch\":%llu},"
			"\"config\":{\"path\":\"%s\",\"mtime\":%ld},"
			"\"quorum_ok\":%s,\"dead\":%d,"
			"\"maintenance\":{\"on\":%d,\"anchor\":%d,\"conflict\":%d,"
			"\"path\":\"%s\"},",
			HC_VERSION,
			c->group_name ? c->group_name : "",
			hc_globals.node_id, cfg_hash,
			hc_state2str(hc_globals.state),
			hc_globals.epoch,
			hc_globals.tenure,
			hc_globals.assignment_hash,
			c->desired_masters, c->min_slaves, c->redistribute_threshold, members,
			hc_membership_alive_count(),
			hc_globals.switchs_uuid, hc_globals.switchname, hc_globals.hostname,
			hc_globals.runtime_uuid,
			hc_globals.debug ? "true" : "false",
			c->interface ? c->interface : "",
			c->unicast_only ? "unicast" : "multicast",
			c->multicast_address ? c->multicast_address : "",
			c->port,
			hc_globals.iface_ip,
			hc_globals.iface_ip_source[0] ? hc_globals.iface_ip_source : "-",
			hc_globals.transport_started ? "true" : "false",
			hc_globals.transport_deferred ? "true" : "false",
			(long long)pulse_age,
			(long long)probe_age,
			c->proxy.enabled ? "true" : "false",
			c->proxy.port, c->proxy.setid,
			(unsigned long long)hc_globals.proxy_sent,
			c->session_interval, (unsigned)hc_globals.local_sessions,
			(long long)sess_age,
			c->session_interval,
			hc_globals.load_idle_pct == HC_LOAD_IDLE_UNKNOWN ? -1 :
				(int)hc_globals.load_idle_pct,
			(unsigned)hc_globals.local_sessions,
			(unsigned)hc_globals.load_session_limit,
			(long long)sess_age,
			(unsigned long long)hc_globals.packets_sent,
			(unsigned long long)hc_globals.packets_recv,
			(unsigned long long)hc_globals.packets_dup,
			(unsigned long long)hc_globals.garbage_count,
			(unsigned long long)hc_globals.hmac_fail,
			(unsigned long long)hc_globals.short_pkt,
			(unsigned long long)hc_globals.bad_magic,
			(unsigned long long)hc_globals.bad_ver,
			(unsigned long long)hc_globals.bad_group,
			(unsigned long long)hc_globals.unknown_node,
			(unsigned long long)hc_globals.stale_ts,
			(unsigned long long)hc_globals.malformed_tlv,
			(unsigned long long)hc_globals.critical_tlv,
			(unsigned long long)hc_globals.legacy_v2,
			(unsigned long long)hc_globals.ip_mismatch,
			hc_globals.config_path[0] ? hc_globals.config_path : "",
			hc_globals.config_mtime,
			hc_membership_quorum_ok() ? "true" : "false",
			hc_membership_dead_count(),
			hc_globals.maint_intent, hc_globals.maint_anchor,
			hc_globals.maint_conflict, hc_globals.maint_path);
		hc_transport_dump_clocks(stream, 1);
		hc_handshake_dump(stream, 1);
		hc_state_action_dump(stream, 1);
		stream->write_function(stream, "\"peers\":[");
		hc_transport_dump_peers(stream, 1);
		stream->write_function(stream, "]}\n");
		return SWITCH_STATUS_SUCCESS;
	}

	stream->write_function(stream,
		"group=%s version=%s proto=v3 node_id=%08x cfg_hash=%s state=%s "
		"epoch=%u alive=%d/%d quorum=%s dead=%d\n",
		c->group_name ? c->group_name : "",
		HC_VERSION,
		hc_globals.node_id, cfg_hash,
		hc_state2str(hc_globals.state), hc_globals.epoch,
		hc_membership_alive_count(), members,
		hc_membership_quorum_ok() ? "ok" : "lost",
		hc_membership_dead_count());
	stream->write_function(stream,
		"assignment_hash=%s desired-masters=%d min-slaves=%d threshold=%d%%\n",
		hc_globals.assignment_hash, c->desired_masters, c->min_slaves,
		c->redistribute_threshold);
	stream->write_function(stream,
		"config: path=%s mtime=%ld size=%ld xml_synced=%s\n",
		hc_globals.config_path[0] ? hc_globals.config_path : "-",
		hc_globals.config_mtime, hc_globals.config_size,
		hc_globals.xml_synced ? "yes" : "no");
	if (hc_globals.config_error[0]) {
		stream->write_function(stream, "config_error: %s\n", hc_globals.config_error);
	}
	if (hc_globals.transport_deferred) {
		stream->write_function(stream,
			"warning: the configuration file requests a different "
			"interface/port/mode/multicast/group; unload+load the module to apply it\n");
	}
	stream->write_function(stream,
		"me: switchs_uuid=%s node=%s runtime_uuid=%s tenure=%u debug=%s "
		"iface_ip=%s source=%s\n",
		hc_globals.switchs_uuid, hc_globals.switchname,
		hc_globals.runtime_uuid, hc_globals.tenure,
		hc_globals.debug ? "on" : "off",
		hc_globals.iface_ip[0] ? hc_globals.iface_ip : "-",
		hc_globals.iface_ip_source[0] ? hc_globals.iface_ip_source : "-");
	hc_maint_dump(stream);
	hc_quarantine_dump(stream);
	hc_markers_dump(stream);
	hc_dead_master_dump(stream, json);
	hc_state_action_dump(stream, 0);

	for (m = c->members; m; m = m->next) {
		/*
		 * A member that has never sent a packet since load still counts
		 * toward the quorum denominator, so mark it here: the operator sees
		 * the stale entry on demand, without waiting for the log warning
		 * (which fires only when the cluster is complete except this one).
		 */
		stream->write_function(stream, "  member %s node_id=%08x %s %s%s\n",
							   m->switchs_uuid, m->node_id, m->node_ip,
							   m->hostname ? m->hostname : "-",
							   hc_membership_member_seen(m->switchs_uuid) ?
							   "" : " [never seen]");
	}

	stream->write_function(stream,
		"transport: iface=%s ip=%s mode=%s multicast=%s:%d mcast_rx=%s started=%s "
		"packets_sent=%llu packets_recv=%llu dup=%llu garbage=%llu hmac_fail=%llu\n",
		c->interface ? c->interface : "", hc_globals.iface_ip,
		c->unicast_only ? "unicast" : "multicast",
		c->multicast_address ? c->multicast_address : "-", c->port,
		hc_globals.mcast_rx_sock ? "up" : "off",
		hc_globals.transport_started ? "yes" : "no",
		(unsigned long long)hc_globals.packets_sent,
		(unsigned long long)hc_globals.packets_recv,
		(unsigned long long)hc_globals.packets_dup,
		(unsigned long long)hc_globals.garbage_count,
		(unsigned long long)hc_globals.hmac_fail);
	stream->write_function(stream,
		"rejects: short=%llu magic=%llu ver=%llu group=%llu unknown_node=%llu "
		"stale_ts=%llu tlv=%llu critical_tlv=%llu legacy_v2=%llu ip_mismatch=%llu\n",
		(unsigned long long)hc_globals.short_pkt,
		(unsigned long long)hc_globals.bad_magic,
		(unsigned long long)hc_globals.bad_ver,
		(unsigned long long)hc_globals.bad_group,
		(unsigned long long)hc_globals.unknown_node,
		(unsigned long long)hc_globals.stale_ts,
		(unsigned long long)hc_globals.malformed_tlv,
		(unsigned long long)hc_globals.critical_tlv,
		(unsigned long long)hc_globals.legacy_v2,
		(unsigned long long)hc_globals.ip_mismatch);
	{
		char sess_buf[96];

		if (c->session_interval < 0) {
			switch_copy_string(sess_buf, "interval=-1 (SESSIONS disabled)",
							   sizeof(sess_buf));
		} else if (hc_globals.local_sessions_ms) {
			switch_snprintf(sess_buf, sizeof(sess_buf),
							"interval=%d count=%u limit=%u age=%lldms",
							c->session_interval,
							(unsigned)hc_globals.local_sessions,
							(unsigned)hc_globals.load_session_limit,
							(long long)(sess_age >= 0 ? sess_age : 0));
		} else {
			switch_snprintf(sess_buf, sizeof(sess_buf),
							"interval=%d count=? limit=%u (no sample yet)",
							c->session_interval,
							(unsigned)hc_globals.load_session_limit);
		}
		stream->write_function(stream, "sessions: %s\n", sess_buf);
		stream->write_function(stream,
			"proxy: enabled=%s port=%d setid=%d started=%s sent=%llu\n",
			c->proxy.enabled ? "yes" : "no", c->proxy.port, c->proxy.setid,
			hc_globals.proxy_started ? "yes" : "no",
			(unsigned long long)hc_globals.proxy_sent);
	}

	{
		char pub_buf[32] = "never";
		char probe_buf[32] = "never";

		if (pulse_age >= 0) {
			switch_snprintf(pub_buf, sizeof(pub_buf), "%lldms", (long long)pulse_age);
		}
		if (probe_age >= 0) {
			switch_snprintf(probe_buf, sizeof(probe_buf), "%lldms", (long long)probe_age);
		}
		stream->write_function(stream,
			"publish: last_pulse=%s last_probe=%s (age; 'never' = nothing sent yet)\n",
			pub_buf, probe_buf);
	}

	{
		char idle_buf[40];
		char sess_buf[16];

		if (hc_globals.load_idle_pct == HC_LOAD_IDLE_UNKNOWN) {
			switch_copy_string(idle_buf, "unknown", sizeof(idle_buf));
		} else {
			/*
			 * The first number is what goes on the wire (u8, rounded); the
			 * second is the core's raw double, for comparison with `fsctl`
			 * output. They are sampled at different moments, so a small
			 * difference is normal.
			 */
			switch_snprintf(idle_buf, sizeof(idle_buf), "%u%% (core %0.2f%%)",
							(unsigned)hc_globals.load_idle_pct,
							switch_core_idle_cpu());
		}
		if (hc_globals.local_sessions_ms) {
			switch_snprintf(sess_buf, sizeof(sess_buf), "%u",
							(unsigned)hc_globals.local_sessions);
		} else {
			switch_copy_string(sess_buf, "?", sizeof(sess_buf));
		}
		stream->write_function(stream,
			"load: cpu_idle=%s sessions=%s session_limit=%u "
			"(LOAD/SESSIONS TLV: raw switch_core_idle_cpu(), "
			"switch_core_session_count() and switch_core_session_limit(0); "
			"no derived values)\n",
			idle_buf, sess_buf, (unsigned)hc_globals.load_session_limit);
	}

	hc_handshake_dump(stream, 0);

	stream->write_function(stream, "peers:\n");
	hc_transport_dump_peers(stream, 0);

	stream->write_function(stream, "membership:\n");
	hc_membership_dump(stream, 0);

	hc_transport_dump_clocks(stream, 0);

	stream->write_function(stream, "handoff: claims=n/a orphans=n/a failed=n/a\n");

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_api_sync_clock(switch_stream_handle_t *stream, switch_bool_t when_idle)
{
	const char *op = when_idle ? "fsctl sync_clock_when_idle" : "fsctl sync_clock";

	/*
	 * Stage 1 skeleton: the command must be published through the heartbeat
	 * pulse (spec 12) with cmd_id/initiator_uuid and deduplicated on the
	 * receiving side. Transport is not wired yet, so only report intent.
	 */
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: clock sync requested: %s (initiator=%s)\n",
					  op, hc_globals.switchs_uuid);

	stream->write_function(stream,
		"+OK clock sync command queued: %s (pulse transport not wired yet)\n", op);

	return SWITCH_STATUS_SUCCESS;
}

static char *hc_api_dup(const char *s)
{
	char *out;

	if (zstr(s)) {
		return NULL;
	}
	out = malloc(strlen(s) + 1);
	if (out) {
		strcpy(out, s);
	}
	return out;
}

static int hc_api_streq(const char *a, const char *b)
{
	if (zstr(a) && zstr(b)) {
		return 1;
	}
	if (zstr(a) || zstr(b)) {
		return 0;
	}
	return strcmp(a, b) == 0;
}

static switch_status_t hc_api_reload_locked(switch_stream_handle_t *stream)
{
	hc_config_t *c = &hc_globals.config;
	hc_member_t *m = NULL;
	char *old_interface, *old_multicast, *old_group;
	char *old_proxy_interface, *old_proxy_multicast, *old_proxy_key;
	int old_port = c->port, old_ttl = c->ttl, old_unicast = c->unicast_only;
	int old_proxy_port = c->proxy.port, old_proxy_ttl = c->proxy.ttl;
	int old_proxy_unicast = c->proxy.unicast_only;
	int old_session_interval = c->session_interval;
	int old_takeover_ttl = c->takeover_ttl;
	int old_proxy_enabled = c->proxy.enabled;
	int old_desired = c->desired_masters;
	int old_min_slaves = c->min_slaves;
	int old_threshold = c->redistribute_threshold;
	long old_mtime = hc_globals.config_mtime;
	long old_size = hc_globals.config_size;
	int members = 0, deferred = 0, pruned = 0, cluster_changed = 0;
	int config_changed = 0, xml_reload_ok = 0, xml_reload_skipped = 0;
	const char *xml_err = "Success";
	char engine_err[256];
	switch_status_t status;

	/*
	 * The UDP socket is bound to the interface and port taken from the
	 * previous configuration, and the interface IP is already resolved.
	 * Changing that tuple on the fly is not safe, so the live values are
	 * kept and a module reload is required instead.
	 */
	old_interface = hc_api_dup(c->interface);
	old_multicast = hc_api_dup(c->multicast_address);
	old_group = hc_api_dup(c->group_name);
	old_proxy_interface = hc_api_dup(c->proxy.interface);
	old_proxy_multicast = hc_api_dup(c->proxy.multicast_address);
	old_proxy_key = hc_api_dup(c->proxy.key);

	if (hc_config_load(SWITCH_TRUE) != SWITCH_STATUS_SUCCESS) {
		switch_safe_free(old_interface);
		switch_safe_free(old_multicast);
		switch_safe_free(old_group);
		switch_safe_free(old_proxy_interface);
		switch_safe_free(old_proxy_multicast);
		switch_safe_free(old_proxy_key);
		stream->write_function(stream,
			"-ERR configuration reload failed: %s (previous configuration kept)\n",
			hc_globals.config_error[0] ? hc_globals.config_error : "see the log");
		return SWITCH_STATUS_FALSE;
	}

	if (!hc_api_streq(c->interface, old_interface) ||
		!hc_api_streq(c->multicast_address, old_multicast) ||
		!hc_api_streq(c->group_name, old_group) ||
		c->port != old_port || c->ttl != old_ttl ||
		c->unicast_only != old_unicast) {
		deferred = 1;

		hc_config_defer_free(c->interface);
		c->interface = old_interface;
		old_interface = NULL;

		hc_config_defer_free(c->multicast_address);
		c->multicast_address = old_multicast;
		old_multicast = NULL;

		hc_config_defer_free(c->group_name);
		c->group_name = old_group;
		old_group = NULL;

		c->port = old_port;
		c->ttl = old_ttl;
		c->unicast_only = old_unicast;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: interface/port/mode/multicast/group changed in %s; "
						  "the transport keeps the live values, reload the module to apply\n",
						  HC_CONF_NAME);
	}

	switch_safe_free(old_interface);
	switch_safe_free(old_multicast);
	switch_safe_free(old_group);

	/*
	 * The proxy profile has its own socket bound to the same kind of tuple
	 * (interface/mode/address/port/key), so the same rule applies: the live
	 * socket keeps the values it was opened with and a module reload is
	 * required. Enabling the profile after load also needs a socket.
	 */
	if (c->proxy.port != old_proxy_port || c->proxy.ttl != old_proxy_ttl ||
		c->proxy.unicast_only != old_proxy_unicast ||
		!hc_api_streq(c->proxy.interface, old_proxy_interface) ||
		!hc_api_streq(c->proxy.multicast_address, old_proxy_multicast) ||
		!hc_api_streq(c->proxy.key, old_proxy_key) ||
		(c->proxy.enabled && !old_proxy_enabled)) {
		deferred = 1;

		hc_config_defer_free(c->proxy.interface);
		c->proxy.interface = old_proxy_interface;
		old_proxy_interface = NULL;

		hc_config_defer_free(c->proxy.multicast_address);
		c->proxy.multicast_address = old_proxy_multicast;
		old_proxy_multicast = NULL;

		hc_config_defer_free(c->proxy.key);
		c->proxy.key = old_proxy_key;
		old_proxy_key = NULL;

		c->proxy.port = old_proxy_port;
		c->proxy.ttl = old_proxy_ttl;
		c->proxy.unicast_only = old_proxy_unicast;
		c->proxy.enabled = old_proxy_enabled;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: proxy interface/port/mode/multicast/key changed in %s; "
						  "the proxy transport keeps the live values, reload the "
						  "module to apply\n", HC_CONF_NAME);
	}

	switch_safe_free(old_proxy_interface);
	switch_safe_free(old_proxy_multicast);
	switch_safe_free(old_proxy_key);

	/*
	 * <cluster> parameters are read live by the handshake tick, but a map is
	 * committed only with an ACK majority over the resulting assignment hash.
	 * That hash includes the master count, so a node that changed
	 * desired-masters alone proposes a different map and never reaches the
	 * majority: the value must be the same on a majority of the nodes.
	 */
	if (c->desired_masters != old_desired) {
		cluster_changed = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: desired-masters changed %d -> %d; the new map is "
						  "committed only when a majority of nodes run the same value\n",
						  old_desired, c->desired_masters);
	}

	/*
	 * The pulse socket is bound to the address of OUR <member> (spec 3.2).
	 * A reload cannot move a bound socket, so a changed own node-ip is
	 * treated exactly like a changed interface/port: keep the live address
	 * and ask for unload+load. An explicit IPv4 override in `interface` is
	 * operator intent and is not compared.
	 */
	if (strcmp(hc_globals.iface_ip_source, "override")) {
		for (m = c->members; m; m = m->next) {
			if (!zstr(hc_globals.uuid_norm) &&
				!strcmp(m->uuid_norm, hc_globals.uuid_norm)) {
				if (!zstr(m->node_ip) && !zstr(hc_globals.iface_ip) &&
					strcmp(m->node_ip, hc_globals.iface_ip)) {
					deferred = 1;
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "HAC: own node-ip changed to %s (live pulse "
									  "address is %s); the socket stays bound to "
									  "the old address -- unload+load the module\n",
									  m->node_ip, hc_globals.iface_ip);
				}
				break;
			}
		}
	}

	/*
	 * Hand the new configuration to the authoritative engine (libdhac): it
	 * rebuilds the member set, timers and keys, and the peer mirror prunes the
	 * members that were removed. A changed transport tuple (interface/port/
	 * mode/group) cannot be applied live and comes back as deferred.
	 */
	{
		dhac_err_t rrc;

		engine_err[0] = '\0';
		rrc = hc_dhac_reload(engine_err, sizeof(engine_err));
		if (rrc == DHAC_ERR_RELOAD_DEFERRED) {
			deferred = 1;
			status = SWITCH_STATUS_SUCCESS;
		} else if (rrc == DHAC_OK) {
			status = SWITCH_STATUS_SUCCESS;
		} else {
			status = SWITCH_STATUS_FALSE;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: engine reload failed: %s\n",
							  engine_err[0] ? engine_err : "see the log");
		}
	}
	pruned = 0;

	/* remember that the file asks for a transport tuple we cannot apply live */
	hc_globals.transport_deferred = deferred;

	/*
	 * The SESSIONS cadence is read live by both send threads, so no socket
	 * work is needed -- but the counter must restart: with a lowered interval
	 * the `>=` comparison would otherwise fire on the next pulse anyway, yet
	 * a raised one would delay the next sample by the old cadence.
	 */
	if (c->session_interval != old_session_interval) {
		hc_globals.session_tick = 0;
		hc_globals.session_pending = 1;
		/* the DEST cadence is derived from the same value (spec 21.5) */
		hc_globals.sub_tick = 0;
		hc_globals.sub_pending = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "HAC: session-interval %d -> %d; SESSIONS/DEST "
						  "cadence restarted\n", old_session_interval,
						  c->session_interval);
	}

	/*
	 * takeover-ttl is read live by the per-PULSE tick, so no socket work is
	 * needed -- the tracked recoveries keep their pulse_count and adopt the
	 * new fuse. Report the change for the operator.
	 */
	if (c->takeover_ttl != old_takeover_ttl) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "HAC: takeover-ttl %d -> %d ms\n",
						  old_takeover_ttl, c->takeover_ttl);
	}

	config_changed = (hc_globals.config_mtime != old_mtime ||
					  hc_globals.config_size != old_size);

	/*
	 * Refresh FreeSWITCH's global XML tree (the `reloadxml` action).
	 *
	 * This module reads its own file from disk, so it does not depend on the
	 * global tree. Other consumers DO: ESL `xml_locate`, platform scripts and
	 * modules that re-read their config on SWITCH_EVENT_RELOADXML. Without
	 * this call the file on disk and MAIN_XML_ROOT would disagree after a
	 * `handoff_cluster reload` (the tree is only rebuilt by `reloadxml`).
	 *
	 * Cost is not negligible: measured 0.5-5.5 s on the stand, because the
	 * RELOADXML event makes other modules re-read their configs (sofia
	 * profiles -> STUN lookups, ENUM, timezone). The call is therefore
	 * skipped when THIS file did not change -- the global tree is already in
	 * sync with it. The first reload of a module incarnation always syncs:
	 * the platform may have written the file after FreeSWITCH started.
	 *
	 * Called AFTER the new configuration is committed, so an event handler
	 * that inspects this module sees the applied state. A failure here does
	 * not roll back the module config (it is already live) -- it only means
	 * the global tree is stale, which is reported to the caller.
	 */
	if (hc_globals.xml_synced && !config_changed) {
		xml_reload_skipped = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
						  "HAC: configuration file unchanged (mtime %ld, size %ld); "
						  "global XML tree is already in sync, reloadxml skipped\n",
						  hc_globals.config_mtime, hc_globals.config_size);
	} else {
		uint64_t xml_start = hc_mono_ms();

		if (switch_xml_reload(&xml_err) == SWITCH_STATUS_SUCCESS) {
			xml_reload_ok = 1;
			hc_globals.xml_synced = 1;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "HAC: global XML tree reloaded after configuration apply (%llums)\n",
							  (unsigned long long)(hc_mono_ms() - xml_start));
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: global XML reload failed: %s (module configuration "
							  "is applied; FreeSWITCH's XML tree is stale)\n", xml_err);
		}
	}

	/*
	 * If the authoritative engine rejected the configuration, report it as an
	 * error (the module config was parsed, but the engine keeps its previous
	 * settings -- the two are inconsistent until the operator fixes the file).
	 */
	if (status != SWITCH_STATUS_SUCCESS) {
		stream->write_function(stream,
			"-ERR configuration reload failed: the engine rejected the "
			"configuration (%s); it keeps its previous settings\n",
			engine_err[0] ? engine_err : "see the log");
		return SWITCH_STATUS_FALSE;
	}

	for (m = c->members; m; m = m->next) {
		members++;
	}

	stream->write_function(stream,
		"+OK configuration reloaded (members=%d, hmac=%s, dropped_peers=%d)\n",
		members, hc_globals.group_key_set ? "on" : "off", pruned);

	if (cluster_changed) {
		stream->write_function(stream,
			"   desired-masters %d -> %d: apply the same value on a majority of "
			"nodes; a role change here may be delayed by anti-flapping\n",
			old_desired, c->desired_masters);
	}
	if (c->min_slaves != old_min_slaves || c->redistribute_threshold != old_threshold) {
		stream->write_function(stream,
			"   note: min-slaves/redistribute-threshold are informational in "
			"stage 1 (roles = min(desired-masters, alive)); they do not change "
			"the map\n");
	}
	if (deferred) {
		stream->write_function(stream,
			"   transport tuple unchanged: reload the module to apply "
			"interface/port/mode changes\n");
	}
	if (xml_reload_ok) {
		stream->write_function(stream, "   xml_reload: ok\n");
	} else if (xml_reload_skipped) {
		stream->write_function(stream,
			"   xml_reload: skipped (configuration file unchanged)\n");
	} else {
		stream->write_function(stream,
			"   warning: reloadxml failed (%s); module config is applied, "
			"but FreeSWITCH's global XML tree is stale\n", xml_err);
	}

	return SWITCH_STATUS_SUCCESS;
}

/*
	* Serialize reloads. Two concurrent `handoff_cluster reload` commands would
	* otherwise race on hc_globals.config (published by a non-atomic struct copy in
	* hc_config_load) and on the retired-config / deferred-free lists. The lock
	* also covers the publish inside hc_config_load().
	*/
static switch_mutex_t *hc_reload_lock;

switch_status_t hc_api_reload(switch_stream_handle_t *stream)
{
	switch_status_t rc;

	if (!hc_reload_lock) {
		switch_mutex_init(&hc_reload_lock, SWITCH_MUTEX_NESTED, hc_globals.pool);
	}
	switch_mutex_lock(hc_reload_lock);
	rc = hc_api_reload_locked(stream);
	switch_mutex_unlock(hc_reload_lock);
	return rc;
}
