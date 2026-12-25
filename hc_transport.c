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
 * hc_transport.c -- thin I/O layer for mod_handoff_cluster (migration 5b-2)
 *
 * After the cutover the cluster engine is libdhac (hc_dhac.c). This file keeps
 * only the host-side I/O:
 *   - interface/bind address resolution (from our own <member> record);
 *   - the UDP sockets (cluster + observer profile);
 *   - two threads: recv (poll + recvfrom -> dhac_engine_on_packet) and tick
 *     (50 ms: local sampling + dhac_engine_tick);
 *   - CLI helpers (peer snapshot/dump) reading the mirrored peer cache.
 *
 * Linux/POSIX implementation (poll + ioctl for the interface address).
 */

#include "mod_handoff_cluster.h"
#include "hc_dhac.h"

#include <errno.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32
#include <poll.h>
#include <unistd.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

/* ------------------------------------------------------------------------- */
/* Time helpers                                                              */
/* ------------------------------------------------------------------------- */

uint64_t hc_mono_ms(void)
{
#ifdef WIN32
	return (uint64_t)switch_micro_time_now() / 1000;
#else
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return (uint64_t)switch_micro_time_now() / 1000;
	}
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

uint64_t hc_wall_ms(void)
{
#ifdef WIN32
	return (uint64_t)switch_micro_time_now() / 1000;
#else
	struct timespec ts;
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		return (uint64_t)switch_micro_time_now() / 1000;
	}
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

/* Format an absolute wall-clock instant (ms since the epoch) as ISO-8601 UTC. */
static void hc_iso_from_ms(uint64_t ms, char *out, size_t len)
{
	time_t sec = (time_t)(ms / 1000);
	struct tm tm;
	size_t n;

	if (!out || !len) {
		return;
	}
	memset(&tm, 0, sizeof(tm));
	if (gmtime_r(&sec, &tm) &&
		(n = strftime(out, len, "%Y-%m-%dT%H:%M:%S", &tm)) > 0 &&
		n + 5 < len) {
		snprintf(out + n, len - n, ".%03uZ", (unsigned)(ms % 1000));
		return;
	}
	switch_copy_string(out, "unknown", len);
}

/* ------------------------------------------------------------------------- */
/* Interface address resolution (no root required)                           */
/* ------------------------------------------------------------------------- */

static switch_status_t hc_resolve_iface_ip(const char *iface, char *out, size_t outlen)
{
#ifndef WIN32
	struct ifreq ifr;
	int fd;
	struct in_addr addr;

	if (zstr(iface) || !out || outlen < 8) {
		return SWITCH_STATUS_FALSE;
	}
	if (inet_pton(AF_INET, iface, &addr) == 1) {
		switch_copy_string(out, iface, outlen);
		return SWITCH_STATUS_SUCCESS;
	}
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return SWITCH_STATUS_FALSE;
	}
	memset(&ifr, 0, sizeof(ifr));
	switch_copy_string(ifr.ifr_name, iface, IFNAMSIZ);
	if (ioctl(fd, SIOCGIFADDR, &ifr) != 0) {
		close(fd);
		return SWITCH_STATUS_FALSE;
	}
	close(fd);
	if (!inet_ntop(AF_INET, &((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr,
				   out, (socklen_t)outlen)) {
		return SWITCH_STATUS_FALSE;
	}
	return SWITCH_STATUS_SUCCESS;
#else
	if (zstr(iface) || !out || outlen < 8) {
		return SWITCH_STATUS_FALSE;
	}
	switch_copy_string(out, iface, outlen);
	return SWITCH_STATUS_SUCCESS;
#endif
}

static const hc_member_t *hc_self_member(void)
{
	hc_member_t *m;

	if (zstr(hc_globals.uuid_norm)) {
		return NULL;
	}
	for (m = hc_globals.config.members; m; m = m->next) {
		if (!strcmp(m->uuid_norm, hc_globals.uuid_norm)) {
			return m;
		}
	}
	return NULL;
}

static int hc_iface_has_ip(const char *iface, const char *ip)
{
#ifndef WIN32
	struct ifaddrs *ifa = NULL, *p;
	int found = 0;

	if (zstr(iface) || zstr(ip) || getifaddrs(&ifa) != 0) {
		return 0;
	}
	for (p = ifa; p; p = p->ifa_next) {
		char buf[INET_ADDRSTRLEN];

		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) {
			continue;
		}
		if (strcmp(p->ifa_name, iface)) {
			continue;
		}
		if (inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr,
					  buf, sizeof(buf)) && !strcmp(buf, ip)) {
			found = 1;
			break;
		}
	}
	freeifaddrs(ifa);
	return found;
#else
	(void)iface;
	(void)ip;
	return 1;
#endif
}

/*
 * Local pulse address: our own <member> record is the source of truth. An
 * explicit IPv4 literal in `interface` wins (override). The address must
 * really belong to `interface`, otherwise the transport does not start.
 */
static switch_status_t hc_resolve_self_ip(const char *iface, char *out, size_t outlen)
{
	struct in_addr addr;
	const hc_member_t *self;

	if (zstr(iface) || !out || outlen < 8) {
		return SWITCH_STATUS_FALSE;
	}
	if (inet_pton(AF_INET, iface, &addr) == 1) {
		switch_copy_string(out, iface, outlen);
		switch_copy_string(hc_globals.iface_ip_source, "override",
						   sizeof(hc_globals.iface_ip_source));
		return SWITCH_STATUS_SUCCESS;
	}
	self = hc_self_member();
	if (!self) {
		switch_snprintf(hc_globals.config_error, sizeof(hc_globals.config_error),
						"switchs_uuid %s is not present in <member> list; "
						"cannot determine the pulse address",
						hc_globals.switchs_uuid);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "HAC: switchs_uuid %s is not present in <member> list; "
						  "cannot determine the pulse address\n",
						  hc_globals.switchs_uuid);
		return SWITCH_STATUS_FALSE;
	}
	if (zstr(self->node_ip) || inet_pton(AF_INET, self->node_ip, &addr) != 1) {
		switch_snprintf(hc_globals.config_error, sizeof(hc_globals.config_error),
						"member %s: node-ip '%s' is not an IPv4 address",
						self->switchs_uuid, self->node_ip ? self->node_ip : "");
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "HAC: member %s: node-ip '%s' is not an IPv4 address; "
						  "the pulse address cannot be derived\n",
						  self->switchs_uuid, self->node_ip ? self->node_ip : "");
		return SWITCH_STATUS_FALSE;
	}
	if (!hc_iface_has_ip(iface, self->node_ip)) {
		switch_snprintf(hc_globals.config_error, sizeof(hc_globals.config_error),
						"member %s: node-ip %s does not belong to interface %s",
						self->switchs_uuid, self->node_ip, iface);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "HAC: member %s: node-ip %s does not belong to "
						  "interface %s; the pulse would be bound to a foreign "
						  "address\n", self->switchs_uuid, self->node_ip, iface);
		return SWITCH_STATUS_FALSE;
	}
	switch_copy_string(out, self->node_ip, outlen);
	switch_copy_string(hc_globals.iface_ip_source, "self-node-ip",
					   sizeof(hc_globals.iface_ip_source));
	return SWITCH_STATUS_SUCCESS;
}

/* Proxy profile may live on another interface than the cluster pulse. */
static char hc_proxy_iface_ip[32];

/* ------------------------------------------------------------------------- */
/* Local sampling (metrics / sessions / DEST descriptors)                    */
/* ------------------------------------------------------------------------- */

static void hc_load_refresh(void)
{
	double idle = switch_core_idle_cpu();
	uint32_t limit = switch_core_session_limit(0);

	if (idle >= 0.0 && idle <= 100.0) {
		hc_globals.load_idle_pct = (uint8_t)(idle + 0.5);
	} else {
		hc_globals.load_idle_pct = HC_LOAD_IDLE_UNKNOWN;
	}
	hc_globals.load_session_limit = limit > 65534u ? HC_LOAD_SESSIONS_SAT :
		(uint16_t)limit;
}

static int hc_sessions_tick(void)
{
	int interval = hc_globals.config.session_interval;

	if (interval <= 0) {
		return 0;
	}
	if (!hc_globals.session_pending) {
		hc_globals.session_tick++;
		if (hc_globals.session_tick < (uint32_t)interval) {
			return 0;
		}
	}
	{
		uint32_t n = switch_core_session_count();

		hc_globals.local_sessions = n > 65534u ? HC_LOAD_SESSIONS_SAT : (uint16_t)n;
		hc_globals.local_sessions_ms = hc_mono_ms();
	}
	hc_globals.session_tick = 0;
	hc_globals.session_pending = 0;
	return 1;
}

static void hc_subs_sample(void)
{
	cJSON *req = NULL;
	cJSON *rep = NULL;
	cJSON *profiles = NULL;
	hc_profile_action_t *pa;
	hc_dest_sub_t tmp[HC_DEST_MAX_SUB];
	int i, n = 0;

	/*
	 * Sample into a local buffer and publish under hc_globals.mutex only at
	 * the end: switch_json_api_execute() is synchronous and may block, so the
	 * shared cache must not be held during it.
	 */
	memset(tmp, 0, sizeof(tmp));

	if (!hc_globals.config.state_actions) {
		switch_mutex_lock(hc_globals.mutex);
		hc_globals.local_sub_count = 0;
		memset(hc_globals.local_subs, 0, sizeof(hc_globals.local_subs));
		hc_globals.local_subs_ms = hc_mono_ms();
		switch_mutex_unlock(hc_globals.mutex);
		return;
	}
	if ((req = cJSON_CreateObject())) {
		cJSON_AddStringToObject(req, "command", "sofia.status.info");
		cJSON_AddItemToObject(req, "data", cJSON_CreateObject());
		if (switch_json_api_execute(req, NULL, &rep) == SWITCH_STATUS_SUCCESS && rep) {
			profiles = cJSON_GetObjectItemCaseSensitive(rep, "profiles");
		}
	}
	for (pa = hc_globals.config.state_actions;
		 pa && profiles && n < HC_DEST_MAX_SUB; pa = pa->next) {
		cJSON *prof, *info, *item;
		hc_dest_sub_t *s;

		if (!(prof = cJSON_GetObjectItemCaseSensitive(profiles, pa->name)) ||
			!(info = cJSON_GetObjectItemCaseSensitive(prof, "info"))) {
			continue;
		}
		s = &tmp[n];
		switch_copy_string(s->profile, pa->name, sizeof(s->profile));
		if ((item = cJSON_GetObjectItemCaseSensitive(info, "url"))) {
			switch_copy_string(s->uri, switch_str_nil(item->valuestring), sizeof(s->uri));
		}
		if ((item = cJSON_GetObjectItemCaseSensitive(info, "bind-url"))) {
			switch_copy_string(s->bind_uri, switch_str_nil(item->valuestring),
							   sizeof(s->bind_uri));
		}
		if ((item = cJSON_GetObjectItemCaseSensitive(info, "ws-bind-url"))) {
			switch_copy_string(s->ws_bind_uri, switch_str_nil(item->valuestring),
							   sizeof(s->ws_bind_uri));
		}
		if ((item = cJSON_GetObjectItemCaseSensitive(info, "wss-bind-url"))) {
			switch_copy_string(s->wss_bind_uri, switch_str_nil(item->valuestring),
							   sizeof(s->wss_bind_uri));
		}
		if (zstr(s->uri)) {
			continue;
		}
		n++;
	}
	if (rep) {
		cJSON_Delete(rep);
	}
	cJSON_Delete(req);
	for (i = 0; i < n / 2; i++) {
		hc_dest_sub_t t = tmp[i];

		tmp[i] = tmp[n - 1 - i];
		tmp[n - 1 - i] = t;
	}
	switch_mutex_lock(hc_globals.mutex);
	memcpy(hc_globals.local_subs, tmp, sizeof(tmp));
	hc_globals.local_sub_count = (uint8_t)n;
	hc_globals.local_subs_ms = hc_mono_ms();
	switch_mutex_unlock(hc_globals.mutex);
}

static int hc_subs_tick(void)
{
	int interval = hc_globals.config.session_interval;

	if (!hc_globals.config.proxy.enabled) {
		return 0;
	}
	if (interval <= 0) {
		interval = HC_SUB_DEFAULT_INTERVAL;
	}
	if (!hc_globals.sub_pending) {
		hc_globals.sub_tick++;
		if (hc_globals.sub_tick < (uint32_t)interval) {
			return 0;
		}
	}
	hc_subs_sample();
	hc_globals.sub_tick = 0;
	hc_globals.sub_pending = 0;
	return 1;
}

/* ------------------------------------------------------------------------- */
/* Peer cache accessors (mirrored from libdhac)                              */
/* ------------------------------------------------------------------------- */

int hc_transport_peer_count(void)
{
	switch_hash_index_t *hi = NULL;
	int count = 0;

	if (!hc_globals.peers) {
		return 0;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	for (hi = switch_core_hash_first(hc_globals.peers); hi; hi = switch_core_hash_next(&hi)) {
		count++;
	}
	switch_mutex_unlock(hc_globals.peers_lock);
	return count;
}

int hc_transport_alive_count(void)
{
	return hc_membership_alive_count();
}

int hc_transport_prune_peers(void)
{
	/* The library owns the peer table; the module cache is refreshed every
	 * tick, so a stale entry simply stops being updated. */
	return 0;
}

switch_status_t hc_peer_snapshot(const char *uuid, hc_peer_t *out)
{
	hc_peer_t *p;

	if (zstr(uuid) || !out || !hc_globals.peers) {
		return SWITCH_STATUS_FALSE;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	p = (hc_peer_t *)switch_core_hash_find(hc_globals.peers, uuid);
	if (p) {
		*out = *p;
	}
	switch_mutex_unlock(hc_globals.peers_lock);
	return p ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}

void hc_transport_dump_peers(switch_stream_handle_t *stream, int json)
{
	switch_hash_index_t *hi = NULL;
	uint64_t now = hc_mono_ms();
	int first = 1;

	if (!hc_globals.peers) {
		return;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	for (hi = switch_core_hash_first(hc_globals.peers); hi; hi = switch_core_hash_next(&hi)) {
		void *val = NULL;
		hc_peer_t *p = NULL;

		switch_core_hash_this(hi, NULL, NULL, &val);
		p = (hc_peer_t *)val;
		if (!p) {
			continue;
		}
		if (json) {
			if (!first) {
				stream->write_function(stream, ",");
			}
			stream->write_function(stream,
				"{\"uuid\":\"%s\",\"node_id\":%u,\"ip\":\"%s\",\"hostname\":\"%s\","
				"\"role\":\"%s\",\"alive\":%s,\"dead\":%s,\"epoch\":%u,"
				"\"tenure\":%u,\"hs\":%u,\"ack\":\"%s\",\"age_ms\":%llu,"
				"\"skew_ms\":%lld,\"cpu_idle_pct\":%d,\"sessions\":%d,"
				"\"session_limit\":%u}",
				p->node_uuid, p->node_id,
				p->node_ip[0] ? p->node_ip : "",
				p->hostname[0] ? p->hostname : "",
				hc_state2str(p->role),
				p->alive ? "true" : "false", p->dead_declared ? "true" : "false",
				p->epoch, p->tenure, p->hs_state,
				zstr(p->hs_ack) ? "" : p->hs_ack,
				(unsigned long long)hc_age_ms(now, p->last_seen_ms),
				(long long)p->skew_ms,
				p->load_valid ? (int)(p->cpu_idle_x100 / 100) : -1,
				p->sessions_valid ? (int)p->sessions : -1,
				(unsigned)p->session_limit);
		} else {
			int64_t abs_skew = p->skew_ms < 0 ? -p->skew_ms : p->skew_ms;

			stream->write_function(stream,
				"  %s node_id=%08x %s %s role=%-12s epoch=%u tenure=%u hs=%u "
				"ack=%s last_seen=%llums skew=%lldms load: ",
				p->node_uuid, p->node_id,
				p->node_ip[0] ? p->node_ip : "-",
				p->hostname[0] ? p->hostname : "-",
				hc_state2str(p->role), p->epoch, p->tenure, p->hs_state,
				zstr(p->hs_ack) ? "-" : p->hs_ack,
				(unsigned long long)hc_age_ms(now, p->last_seen_ms),
				(long long)abs_skew);
			if (p->load_valid) {
				/* cpu_idle is a whole percent on the wire (LOAD TLV) */
				stream->write_function(stream, "idle=%d%%",
									   (int)(p->cpu_idle_x100 / 100));
			} else {
				stream->write_function(stream, "idle=?");
			}
			if (p->sessions_valid) {
				stream->write_function(stream, " sessions=%u",
									   (unsigned)p->sessions);
			} else {
				stream->write_function(stream, " sessions=?");
			}
			stream->write_function(stream, " limit=%u\n",
								   (unsigned)p->session_limit);
		}
		first = 0;
	}
	switch_mutex_unlock(hc_globals.peers_lock);
}

void hc_transport_dump_clocks(switch_stream_handle_t *stream, int json)
{
	hc_config_t *c = &hc_globals.config;
	int bound = c->skew_bound;
	int drift = bound / 2;
	hc_member_t *m;
	int first = 1;

	if (json) {
		stream->write_function(stream,
			"\"clocks\":{\"skew_bound_ms\":%d,\"drift_start_ms\":%d,"
			"\"exceeded_ms\":%d,\"peers\":[", bound, drift, bound);
	} else {
		stream->write_function(stream,
			"clocks: skew_bound=%dms drift-start>%dms exceeded>%dms\n",
			bound, drift, bound);
	}

	if (!hc_globals.peers) {
		if (json) {
			stream->write_function(stream, "]},");
		}
		return;
	}

	switch_mutex_lock(hc_globals.peers_lock);
	for (m = c->members; m; m = m->next) {
		hc_peer_t *p = (hc_peer_t *)switch_core_hash_find(hc_globals.peers,
														  m->switchs_uuid);
		const char *host = m->hostname ? m->hostname : "-";

		if (!p || !p->last_ts) {
			if (json) {
				if (!first) {
					stream->write_function(stream, ",");
				}
				stream->write_function(stream,
					"{\"uuid\":\"%s\",\"hostname\":\"%s\",\"seen\":false}",
					m->switchs_uuid, host);
			} else {
				stream->write_function(stream, "  %s %s [never seen]\n",
									   m->switchs_uuid, host);
			}
			first = 0;
			continue;
		}
		{
			int64_t local_ts = (int64_t)p->last_ts + p->skew_ms;
			int64_t abs_skew = p->skew_ms < 0 ? -p->skew_ms : p->skew_ms;
			const char *state = "ok";
			char pts[40], lts[40];

			if (bound > 0) {
				if (abs_skew > bound) {
					state = "exceeded";
				} else if (abs_skew * 2 > bound) {
					state = "drift";
				}
			}
			hc_iso_from_ms(p->last_ts, pts, sizeof(pts));
			hc_iso_from_ms((uint64_t)local_ts, lts, sizeof(lts));
			if (json) {
				if (!first) {
					stream->write_function(stream, ",");
				}
				stream->write_function(stream,
					"{\"uuid\":\"%s\",\"hostname\":\"%s\",\"seen\":true,"
					"\"pulse_ts\":\"%s\",\"local_ts\":\"%s\",\"skew_ms\":%lld,"
					"\"state\":\"%s\",\"stale\":0}",
					m->switchs_uuid, host, pts, lts,
					(long long)p->skew_ms, state);
			} else {
				stream->write_function(stream,
					"  %s %s pulse_ts=%s -> local_ts=%s "
					"(skew=%+lldms state=%s stale=0)\n",
					m->switchs_uuid, host, pts, lts,
					(long long)p->skew_ms, state);
			}
		}
		first = 0;
	}
	switch_mutex_unlock(hc_globals.peers_lock);

	if (json) {
		stream->write_function(stream, "]},");
	}
}

/* ------------------------------------------------------------------------- */
/* Threads                                                                   */
/* ------------------------------------------------------------------------- */

static void *SWITCH_THREAD_FUNC hc_recv_thread(switch_thread_t *thread, void *obj)
{
	char buf[HC_PULSE_MAX_LEN];
	switch_sockaddr_t *from = NULL;

	(void)thread; (void)obj;

	if (switch_sockaddr_info_get(&from, NULL, SWITCH_UNSPEC, 0, 0,
								 hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot allocate recv-from sockaddr\n");
		return NULL;
	}

	while (hc_globals.running && hc_globals.transport_started) {
		size_t len = sizeof(buf);
		char src[64];
		uint16_t src_port = 0;
		switch_socket_t *rd = NULL;

#ifndef WIN32
		/*
		 * Listen on BOTH sockets in multicast mode: `sock` (iface_ip) for
		 * unicast probes/STATE/fallback, `mcast_rx_sock` (0.0.0.0) for the
		 * group PULSEs. In unicast mode only `sock` exists.
		 */
		{
			struct pollfd pfds[2];
			switch_os_socket_t os_fd = 0;
			int nfds = 0, rc;

			if (switch_os_sock_get(&os_fd, hc_globals.sock) == SWITCH_STATUS_SUCCESS) {
				pfds[nfds].fd = os_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				nfds++;
			}
			if (hc_globals.mcast_rx_sock &&
				switch_os_sock_get(&os_fd, hc_globals.mcast_rx_sock) == SWITCH_STATUS_SUCCESS) {
				pfds[nfds].fd = os_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				nfds++;
			}
			if (nfds == 0) {
				switch_sleep(50 * 1000);
				continue;
			}
			rc = poll(pfds, (nfds_t)nfds, 500);
			if (rc <= 0) {
				continue;
			}
			/* multicast socket first, then the unicast one */
			if (nfds > 1 && (pfds[1].revents & POLLIN)) {
				rd = hc_globals.mcast_rx_sock;
			} else if (pfds[0].revents & POLLIN) {
				rd = hc_globals.sock;
			} else {
				continue;
			}
		}
#else
		{
			switch_os_socket_t os_sock = 0;
			int rc;

			if (switch_os_sock_get(&os_sock, hc_globals.sock) != SWITCH_STATUS_SUCCESS) {
				switch_sleep(50 * 1000);
				continue;
			}
			rc = switch_wait_sock(os_sock, 500, SWITCH_POLL_READ);
			if (rc <= 0) {
				continue;
			}
			rd = hc_globals.sock;
		}
#endif

		memset(buf, 0, sizeof(buf));
		if (switch_socket_recvfrom(from, rd, 0, buf, &len) != SWITCH_STATUS_SUCCESS ||
			len == 0) {
			continue;
		}

		src[0] = '\0';
		switch_get_addr(src, sizeof(src), from);
		/* real sender port (was hard-coded 0): the engine uses it for diagnostics */
		src_port = (uint16_t)switch_sockaddr_get_port(from);
		hc_dhac_live_packet(0, (uint8_t *)buf, len, zstr(src) ? NULL : src, src_port);
	}

	return NULL;
}

/*
 * Tick thread (50 ms): refresh the cheap local samples the library reads when
 * it builds a pulse, then advance the engine. The DEST/subs sample is NOT done
 * here: sofia.status.info is synchronous and could stall the tick (a stalled
 * tick is seen as SUSPECT/DEAD by peers), so it runs in hc_subs_thread.
 */
static void *SWITCH_THREAD_FUNC hc_tick_thread(switch_thread_t *thread, void *obj)
{
	(void)thread; (void)obj;

	while (hc_globals.running && hc_globals.transport_started) {
		hc_load_refresh();
		hc_sessions_tick();
		hc_dhac_live_tick();
		/* takeover-ttl safety fuse for stuck dead-master recoveries */
		hc_dead_master_tick();
		switch_sleep(50 * 1000);
	}
	return NULL;
}

/*
 * Subs thread (1 s): sample the sofia profile addresses off the engine tick.
 * One second matches the default heartbeat, so the DEST refresh cadence (in
 * session-interval units) is preserved.
 */
static void *SWITCH_THREAD_FUNC hc_subs_thread(switch_thread_t *thread, void *obj)
{
	(void)thread; (void)obj;

	while (hc_globals.running && hc_globals.transport_started) {
		hc_subs_tick();
		switch_sleep(1000 * 1000);
	}
	return NULL;
}

/* ------------------------------------------------------------------------- */
/* Sockets                                                                   */
/* ------------------------------------------------------------------------- */

static switch_status_t hc_socket_open(void)
{
	int ttl;

	if (hc_resolve_self_ip(hc_globals.config.interface, hc_globals.iface_ip,
						   sizeof(hc_globals.iface_ip)) != SWITCH_STATUS_SUCCESS) {
		hc_event_config_error("transport-address");
		return SWITCH_STATUS_FALSE;
	}

	if (switch_sockaddr_info_get(&hc_globals.bind_addr, hc_globals.iface_ip,
								 SWITCH_UNSPEC, (switch_port_t)hc_globals.config.port,
								 0, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot resolve bind address %s\n", hc_globals.iface_ip);
		return SWITCH_STATUS_FALSE;
	}

	if (!hc_globals.config.unicast_only) {
		if (switch_sockaddr_info_get(&hc_globals.mcast_addr,
									 hc_globals.config.multicast_address,
									 SWITCH_UNSPEC, (switch_port_t)hc_globals.config.port,
									 0, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: cannot resolve multicast address %s\n",
							  hc_globals.config.multicast_address);
			return SWITCH_STATUS_FALSE;
		}
#ifndef WIN32
		/*
		 * The multicast RX socket binds INADDR_ANY, not iface_ip: a socket
		 * bound to the unicast address does not receive datagrams addressed
		 * to the group (the kernel matches rcv_saddr against the group).
		 */
		if (switch_sockaddr_info_get(&hc_globals.mcast_rx_bind_addr, "0.0.0.0",
									 SWITCH_UNSPEC, (switch_port_t)hc_globals.config.port,
									 0, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: cannot resolve wildcard bind address\n");
			return SWITCH_STATUS_FALSE;
		}
#endif
	}

	if (switch_socket_create(&hc_globals.sock, AF_INET, SOCK_DGRAM, 0,
							 hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: socket create failed\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_socket_opt_set(hc_globals.sock, SWITCH_SO_REUSEADDR, 1);

	if (!hc_globals.config.unicast_only) {
#ifndef WIN32
		/* multicast egress interface; the group is joined on the RX socket */
		{
			switch_os_socket_t os_fd;
			struct in_addr mif;

			if (switch_os_sock_get(&os_fd, hc_globals.sock) == SWITCH_STATUS_SUCCESS &&
				inet_pton(AF_INET, hc_globals.iface_ip, &mif) == 1 &&
				setsockopt(os_fd, IPPROTO_IP, IP_MULTICAST_IF,
						   (const void *)&mif, sizeof(mif)) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "HAC: IP_MULTICAST_IF %s failed: %s; "
								  "multicast egress is chosen by the routing table\n",
								  hc_globals.iface_ip, strerror(errno));
			}
		}
#else
		if (switch_mcast_join(hc_globals.sock, hc_globals.mcast_addr,
							  hc_globals.bind_addr, NULL) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: multicast join failed (%s on %s); "
							  "set mode=\"unicast\" to use unicast gossip only\n",
							  hc_globals.config.multicast_address, hc_globals.iface_ip);
			switch_socket_close(hc_globals.sock);
			hc_globals.sock = NULL;
			return SWITCH_STATUS_FALSE;
		}
		ttl = hc_globals.config.ttl > 0 ? hc_globals.config.ttl : 1;
		switch_mcast_hops(hc_globals.sock, (uint8_t)ttl);
#endif
	}

	if (switch_socket_bind(hc_globals.sock, hc_globals.bind_addr) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: socket bind failed (%s:%d)\n",
						  hc_globals.iface_ip, hc_globals.config.port);
		switch_socket_close(hc_globals.sock);
		hc_globals.sock = NULL;
		return SWITCH_STATUS_FALSE;
	}

#ifndef WIN32
	/*
	 * Multicast RX socket: INADDR_ANY:port + SO_REUSEADDR + join on iface_ip.
	 * The unicast socket (bound to iface_ip) keeps probes/STATE; this one
	 * receives the group PULSEs.
	 */
	if (!hc_globals.config.unicast_only) {
		if (switch_socket_create(&hc_globals.mcast_rx_sock, AF_INET, SOCK_DGRAM, 0,
								 hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: multicast RX socket create failed\n");
			switch_socket_close(hc_globals.sock);
			hc_globals.sock = NULL;
			return SWITCH_STATUS_FALSE;
		}
		switch_socket_opt_set(hc_globals.mcast_rx_sock, SWITCH_SO_REUSEADDR, 1);
		if (switch_socket_bind(hc_globals.mcast_rx_sock,
							   hc_globals.mcast_rx_bind_addr) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: multicast RX bind failed (0.0.0.0:%d)\n",
							  hc_globals.config.port);
			switch_socket_close(hc_globals.mcast_rx_sock);
			hc_globals.mcast_rx_sock = NULL;
			switch_socket_close(hc_globals.sock);
			hc_globals.sock = NULL;
			return SWITCH_STATUS_FALSE;
		}
		if (switch_mcast_join(hc_globals.mcast_rx_sock, hc_globals.mcast_addr,
							  hc_globals.bind_addr, NULL) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: multicast join failed (%s on %s); "
							  "set mode=\"unicast\" to use unicast gossip only\n",
							  hc_globals.config.multicast_address, hc_globals.iface_ip);
			switch_socket_close(hc_globals.mcast_rx_sock);
			hc_globals.mcast_rx_sock = NULL;
			switch_socket_close(hc_globals.sock);
			hc_globals.sock = NULL;
			return SWITCH_STATUS_FALSE;
		}
		ttl = hc_globals.config.ttl > 0 ? hc_globals.config.ttl : 1;
		switch_mcast_hops(hc_globals.mcast_rx_sock, (uint8_t)ttl);
	}
#endif

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: heartbeat socket ready: iface=%s ip=%s mode=%s mcast=%s:%d ttl=%d\n",
					  hc_globals.config.interface, hc_globals.iface_ip,
					  hc_globals.config.unicast_only ? "unicast" : "multicast",
					  hc_globals.config.multicast_address ?
					  hc_globals.config.multicast_address : "-",
					  hc_globals.config.port, hc_globals.config.ttl);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t hc_proxy_socket_open(void)
{
	const char *iface;
	int ttl;

	if (!hc_globals.config.proxy.enabled) {
		return SWITCH_STATUS_SUCCESS;
	}
	iface = zstr(hc_globals.config.proxy.interface) ?
		hc_globals.config.interface : hc_globals.config.proxy.interface;

	if (hc_resolve_iface_ip(iface, hc_proxy_iface_ip,
							sizeof(hc_proxy_iface_ip)) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: proxy interface '%s' is wrong or missing; "
						  "PROXY_STATE disabled\n", iface ? iface : "-");
		return SWITCH_STATUS_FALSE;
	}

	if (switch_sockaddr_info_get(&hc_globals.proxy_bind_addr, hc_proxy_iface_ip,
								 SWITCH_UNSPEC, (switch_port_t)hc_globals.config.proxy.port,
								 0, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot resolve proxy bind address %s\n", hc_proxy_iface_ip);
		return SWITCH_STATUS_FALSE;
	}

	if (!hc_globals.config.proxy.unicast_only) {
		if (switch_sockaddr_info_get(&hc_globals.proxy_mcast_addr,
									 hc_globals.config.proxy.multicast_address,
									 SWITCH_UNSPEC, (switch_port_t)hc_globals.config.proxy.port,
									 0, hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: cannot resolve proxy multicast address %s\n",
							  hc_globals.config.proxy.multicast_address);
			return SWITCH_STATUS_FALSE;
		}
	}

	if (switch_socket_create(&hc_globals.proxy_sock, AF_INET, SOCK_DGRAM, 0,
							 hc_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: proxy socket create failed\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_socket_opt_set(hc_globals.proxy_sock, SWITCH_SO_REUSEADDR, 1);

	if (!hc_globals.config.proxy.unicast_only) {
		if (switch_mcast_join(hc_globals.proxy_sock, hc_globals.proxy_mcast_addr,
							  hc_globals.proxy_bind_addr, NULL) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "HAC: proxy multicast join failed (%s on %s); "
							  "PROXY_STATE disabled\n",
							  hc_globals.config.proxy.multicast_address, hc_proxy_iface_ip);
			switch_socket_close(hc_globals.proxy_sock);
			hc_globals.proxy_sock = NULL;
			return SWITCH_STATUS_FALSE;
		}
		ttl = hc_globals.config.proxy.ttl > 0 ? hc_globals.config.proxy.ttl : 1;
		switch_mcast_hops(hc_globals.proxy_sock, (uint8_t)ttl);
	}

	if (switch_socket_bind(hc_globals.proxy_sock,
						   hc_globals.proxy_bind_addr) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: proxy socket bind failed (%s:%d)\n",
						  hc_proxy_iface_ip, hc_globals.config.proxy.port);
		switch_socket_close(hc_globals.proxy_sock);
		hc_globals.proxy_sock = NULL;
		return SWITCH_STATUS_FALSE;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: proxy socket ready: iface=%s ip=%s mode=%s dest=%s:%d ttl=%d interval=%d setid=%d\n",
					  iface, hc_proxy_iface_ip,
					  hc_globals.config.proxy.unicast_only ? "unicast" : "multicast",
					  hc_globals.config.proxy.multicast_address ?
					  hc_globals.config.proxy.multicast_address : "-",
					  hc_globals.config.proxy.port, hc_globals.config.proxy.ttl,
					  hc_globals.config.proxy.interval, hc_globals.config.proxy.setid);
	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

switch_status_t hc_transport_resolve_members(void)
{
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_transport_apply_config(void)
{
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_transport_init(void)
{
	hc_globals.started_ms = hc_mono_ms();
	hc_globals.members_warned = 0;
	memset(hc_globals.rx, 0, sizeof(hc_globals.rx));

	hc_globals.local_sessions = 0;
	hc_globals.local_sessions_ms = 0;
	hc_globals.session_tick = 0;
	hc_globals.session_pending = 1;

	hc_globals.local_sub_count = 0;
	memset(hc_globals.local_subs, 0, sizeof(hc_globals.local_subs));
	hc_globals.local_subs_ms = 0;
	hc_globals.sub_tick = 0;
	hc_globals.sub_pending = 1;

	/* key presence is reported by `status`; derivation is done by the library */
	hc_globals.group_key_set = zstr(hc_globals.config.security_key) ? 0 : 1;
	hc_globals.proxy_key_set = (hc_globals.config.proxy.enabled &&
								!zstr(hc_globals.config.proxy.key)) ? 1 : 0;

	if (switch_core_hash_init(&hc_globals.peers) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot init peer hash\n");
		return SWITCH_STATUS_FALSE;
	}
	switch_mutex_init(&hc_globals.peers_lock, SWITCH_MUTEX_NESTED, hc_globals.pool);

	if (hc_socket_open() != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}
	if (hc_globals.config.proxy.enabled) {
		if (hc_proxy_socket_open() != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "HAC: proxy profile could not start; PROXY_STATE is "
							  "disabled (the cluster keeps running)\n");
			hc_globals.config.proxy.enabled = 0;
			hc_globals.proxy_key_set = 0;
		}
	}
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_transport_start(void)
{
	switch_threadattr_t *thd_attr = NULL;

	if (hc_globals.transport_started) {
		return SWITCH_STATUS_SUCCESS;
	}
	if (!hc_globals.sock) {
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.transport_started = 1;
	hc_dhac_live_start();

	switch_threadattr_create(&thd_attr, hc_globals.pool);
	switch_threadattr_detach_set(thd_attr, 0);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&hc_globals.recv_thread, thd_attr, hc_recv_thread, NULL,
						 hc_globals.pool);

	switch_threadattr_create(&thd_attr, hc_globals.pool);
	switch_threadattr_detach_set(thd_attr, 0);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&hc_globals.tick_thread, thd_attr, hc_tick_thread, NULL,
						 hc_globals.pool);

	switch_threadattr_create(&thd_attr, hc_globals.pool);
	switch_threadattr_detach_set(thd_attr, 0);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&hc_globals.subs_thread, thd_attr, hc_subs_thread, NULL,
						 hc_globals.pool);

	if (!hc_globals.recv_thread || !hc_globals.tick_thread || !hc_globals.subs_thread) {
		hc_globals.transport_started = 0;
		hc_dhac_live_stop();
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.proxy_started = hc_globals.config.proxy.enabled && hc_globals.proxy_sock;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "HAC: transport started (engine=libdhac, tick every 50ms, "
					  "proxy=%s)\n", hc_globals.proxy_started ? "on" : "off");

	hc_event_subsystem_group("up");
	if (hc_globals.proxy_started) {
		hc_event_subsystem_proxy("up");
	}
	return SWITCH_STATUS_SUCCESS;
}

void hc_transport_stop(void)
{
	switch_status_t st = SWITCH_STATUS_SUCCESS;
	int was_proxy;

	if (!hc_globals.transport_started) {
		return;
	}
	was_proxy = hc_globals.proxy_started;

	hc_globals.transport_started = 0;
	hc_globals.proxy_started = 0;
	hc_dhac_live_stop();

	if (hc_globals.subs_thread) {
		switch_thread_join(&st, hc_globals.subs_thread);
		hc_globals.subs_thread = NULL;
	}
	if (hc_globals.tick_thread) {
		switch_thread_join(&st, hc_globals.tick_thread);
		hc_globals.tick_thread = NULL;
	}
	if (hc_globals.recv_thread) {
		switch_thread_join(&st, hc_globals.recv_thread);
		hc_globals.recv_thread = NULL;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "HAC: transport stopped\n");

	if (was_proxy) {
		hc_event_subsystem_proxy("down");
	}
	hc_event_subsystem_group("down");
}

static void hc_peers_free(void)
{
	switch_hash_index_t *hi = NULL;

	if (!hc_globals.peers) {
		return;
	}
	switch_mutex_lock(hc_globals.peers_lock);
	for (hi = switch_core_hash_first(hc_globals.peers); hi; hi = switch_core_hash_next(&hi)) {
		void *val = NULL;
		switch_core_hash_this(hi, NULL, NULL, &val);
		if (val) {
			free(val);
		}
	}
	switch_core_hash_destroy(&hc_globals.peers);
	hc_globals.peers = NULL;
	switch_mutex_unlock(hc_globals.peers_lock);
}

void hc_transport_shutdown(void)
{
	hc_transport_stop();

	if (hc_globals.sock) {
		switch_socket_close(hc_globals.sock);
		hc_globals.sock = NULL;
	}
	if (hc_globals.mcast_rx_sock) {
		switch_socket_close(hc_globals.mcast_rx_sock);
		hc_globals.mcast_rx_sock = NULL;
	}
	if (hc_globals.proxy_sock) {
		switch_socket_close(hc_globals.proxy_sock);
		hc_globals.proxy_sock = NULL;
	}
	hc_peers_free();
}

/* Legacy no-op senders (the library owns all transmission now). */
switch_status_t hc_transport_send_pulse(void) { return SWITCH_STATUS_SUCCESS; }
switch_status_t hc_transport_send_probe(const char *node_uuid)
{
	(void)node_uuid;
	return SWITCH_STATUS_SUCCESS;
}
void hc_transport_send_state_req(void) { }
