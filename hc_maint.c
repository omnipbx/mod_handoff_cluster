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
 * hc_maint.c -- maintenance anchor and the `maintenance` API (spec 7.2)
 *
 * Why a file exists here at all
 * ----------------------------
 * The role map is DERIVED state: every node computes it from its own view
 * (self + alive peers + tenure + the maintenance input), so persisting it
 * would be harmful -- a restored map resurrects dead MASTERs and disagrees
 * with the fencing token. "This node is parked" is the opposite kind of fact:
 * no amount of pulses can reconstruct an operator decision, so it must be
 * stored or lost.
 *
 * Therefore the anchor holds exactly one bit of intent plus the identity that
 * wrote it, and nothing else. The map never goes to disk.
 *
 * Decision matrix at load (spec 2.2 + 7.2)
 * ---------------------------------------
 *   absent / unreadable / foreign group  -> ignore, start in service
 *   group matches, uuid differs          -> SAFE_MODE + CRIT, anchor KEPT
 *                                           (a clone must not return to
 *                                           service); `maintenance reinit`
 *                                           adopts the current identity
 *   group and uuid match                 -> MAINTENANCE
 *
 * Write order is always "file first, then the runtime flag": for `on` that is
 * write-ahead (a crash in between leaves the node parked, the safe side), for
 * `off` it prevents a stale anchor from re-parking a node after a restart.
 */

#include "mod_handoff_cluster.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#define HC_MAINT_FILE    "handoff_cluster.maintenance"
#define HC_MAINT_MAGIC   "hc-maint"
#define HC_MAINT_VERSION 1
#define HC_MAINT_MAX     1024

const char *hc_maint_path(void)
{
	return hc_globals.maint_path;
}

void hc_maint_path_init(void)
{
	const char *dir = SWITCH_GLOBAL_dirs.storage_dir;

	if (zstr(dir)) {
		dir = SWITCH_GLOBAL_dirs.run_dir;
	}
	if (zstr(dir)) {
		dir = ".";
	}

	switch_snprintf(hc_globals.maint_path, sizeof(hc_globals.maint_path),
					"%s%s%s", dir, SWITCH_PATH_SEPARATOR, HC_MAINT_FILE);
}

static const char *hc_maint_local_uuid(void)
{
	return hc_globals.uuid_norm[0] ? hc_globals.uuid_norm : hc_globals.switchs_uuid;
}

static void hc_maint_iso_now(char *out, size_t len)
{
	time_t now = time(NULL);
	struct tm tm;

	if (!out || !len) {
		return;
	}

	memset(&tm, 0, sizeof(tm));
	if (gmtime_r(&now, &tm) && strftime(out, len, "%Y-%m-%dT%H:%M:%SZ", &tm) > 0) {
		return;
	}
	switch_copy_string(out, "unknown", len);
}

/* one line per field: strip CR/LF so a reason cannot forge a key */
static void hc_maint_clean(char *dst, size_t len, const char *src)
{
	size_t i = 0;

	if (!dst || !len) {
		return;
	}
	if (zstr(src)) {
		dst[0] = '\0';
		return;
	}
	for (; src[i] && i + 1 < len; i++) {
		char c = src[i];

		dst[i] = (c == '\n' || c == '\r') ? ' ' : c;
	}
	dst[i] = '\0';
}

/*
 * 1 = anchor found and parsed, 0 = absent, -1 = present but unreadable or not
 * an anchor (unknown magic/version). A corrupt file must never park a node:
 * the intent is unreadable, so there is nothing to honour.
 */
int hc_maint_anchor_read(hc_maint_anchor_t *a)
{
	char buf[HC_MAINT_MAX];
	char *line = NULL, *save = NULL;
	FILE *fp;
	size_t n;

	if (!a) {
		return -1;
	}
	memset(a, 0, sizeof(*a));

	if (zstr(hc_globals.maint_path)) {
		return 0;
	}

	fp = fopen(hc_globals.maint_path, "r");
	if (!fp) {
		return (errno == ENOENT) ? 0 : -1;
	}
	n = fread(buf, 1, sizeof(buf) - 1, fp);
	fclose(fp);
	buf[n] = '\0';

	if (n == 0 || strncmp(buf, "magic=" HC_MAINT_MAGIC, strlen("magic=" HC_MAINT_MAGIC))) {
		return -1;
	}

	for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *eq = strchr(line, '=');
		const char *k, *v;

		if (!eq) {
			continue;
		}
		*eq = '\0';
		k = line;
		v = eq + 1;

		if (!strcmp(k, "version")) {
			a->version = atoi(v);
		} else if (!strcmp(k, "group")) {
			hc_maint_clean(a->group, sizeof(a->group), v);
		} else if (!strcmp(k, "switchs_uuid")) {
			hc_maint_clean(a->uuid, sizeof(a->uuid), v);
		} else if (!strcmp(k, "hostname")) {
			hc_maint_clean(a->host, sizeof(a->host), v);
		} else if (!strcmp(k, "since")) {
			hc_maint_clean(a->since, sizeof(a->since), v);
		} else if (!strcmp(k, "reason")) {
			hc_maint_clean(a->reason, sizeof(a->reason), v);
		} else if (!strcmp(k, "reinit_count")) {
			a->reinit_count = atoi(v);
		} else if (!strcmp(k, "reinit_last")) {
			hc_maint_clean(a->reinit_last, sizeof(a->reinit_last), v);
		} else if (!strcmp(k, "reinit_prev_uuid")) {
			hc_maint_clean(a->reinit_prev_uuid, sizeof(a->reinit_prev_uuid), v);
		} else if (!strcmp(k, "reinit_prev_hostname")) {
			hc_maint_clean(a->reinit_prev_host, sizeof(a->reinit_prev_host), v);
		}
	}

	if (a->version != HC_MAINT_VERSION || zstr(a->uuid)) {
		return -1;
	}
	return 1;
}

/*
 * Atomic write: tmp + fsync + rename, then fsync the directory. The anchor is
 * read by the next start of this process (and by a human), so a torn file is
 * not acceptable: a half-written anchor would read as "not an anchor" and
 * silently unpark the node.
 */
int hc_maint_anchor_write(const char *reason)
{
	char buf[HC_MAINT_MAX];
	char tmp[600];
	char dir[512];
	char *slash;
	const char *path = hc_globals.maint_path;
	const char *uuid = hc_maint_local_uuid();
	const char *group = hc_globals.config.group_name ? hc_globals.config.group_name : "-";
	int fd;
	int len;
	ssize_t n;

	if (zstr(path)) {
		return -1;
	}

	hc_maint_iso_now(hc_globals.maint_since, sizeof(hc_globals.maint_since));
	hc_maint_clean(hc_globals.maint_reason, sizeof(hc_globals.maint_reason),
				   zstr(reason) ? "operator request" : reason);

	len = switch_snprintf(buf, sizeof(buf),
		"magic=" HC_MAINT_MAGIC "\n"
		"version=%d\n"
		"group=%s\n"
		"switchs_uuid=%s\n"
		"hostname=%s\n"
		"since=%s\n"
		"reason=%s\n"
		"reinit_count=%d\n"
		"reinit_last=%s\n"
		"reinit_prev_uuid=%s\n"
		"reinit_prev_hostname=%s\n",
		HC_MAINT_VERSION, group, uuid, hc_globals.hostname,
		hc_globals.maint_since, hc_globals.maint_reason,
		hc_globals.maint_reinit_count,
		hc_globals.maint_reinit_last[0] ? hc_globals.maint_reinit_last : "-",
		hc_globals.maint_reinit_prev_uuid[0] ? hc_globals.maint_reinit_prev_uuid : "-",
		hc_globals.maint_reinit_prev_host[0] ? hc_globals.maint_reinit_prev_host : "-");
	if (len < 0 || (size_t)len >= sizeof(buf)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: maintenance anchor is too long, not written\n");
		return -1;
	}

	switch_snprintf(tmp, sizeof(tmp), "%s.tmp", path);

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot create maintenance anchor %s: %s\n",
						  tmp, strerror(errno));
		return -1;
	}

	n = write(fd, buf, (size_t)len);
	if (n != (ssize_t)len) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot write maintenance anchor %s: %s\n",
						  tmp, strerror(errno));
		close(fd);
		unlink(tmp);
		return -1;
	}
	if (fsync(fd) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: fsync of %s failed: %s\n", tmp, strerror(errno));
	}
	close(fd);

	if (rename(tmp, path) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot rename %s -> %s: %s\n",
						  tmp, path, strerror(errno));
		unlink(tmp);
		return -1;
	}

	/* the rename itself must reach the disk, otherwise a power loss undoes it */
	switch_copy_string(dir, path, sizeof(dir));
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		fd = open(dir, O_RDONLY);
		if (fd >= 0) {
			fsync(fd);
			close(fd);
		}
	}

	switch_copy_string(hc_globals.maint_anchor_group, group,
					   sizeof(hc_globals.maint_anchor_group));
	switch_copy_string(hc_globals.maint_anchor_uuid, uuid,
					   sizeof(hc_globals.maint_anchor_uuid));
	switch_copy_string(hc_globals.maint_anchor_host, hc_globals.hostname,
					   sizeof(hc_globals.maint_anchor_host));
	hc_globals.maint_anchor = 1;
	hc_globals.maint_ignored = 0;

	return 0;
}

int hc_maint_anchor_remove(void)
{
	if (zstr(hc_globals.maint_path)) {
		return 0;
	}

	if (unlink(hc_globals.maint_path) != 0 && errno != ENOENT) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot remove maintenance anchor %s: %s\n",
						  hc_globals.maint_path, strerror(errno));
		return -1;
	}

	hc_globals.maint_anchor = 0;
	return 0;
}

/*
 * Called at module load, after the identity is known and before the transport
 * starts: the first pulse must already carry role=MAINTENANCE, otherwise the
 * peers spend a heartbeat computing a map without the parked node.
 */
void hc_maint_load(void)
{
	hc_maint_anchor_t a;
	const char *local = hc_maint_local_uuid();
	int rc;

	hc_maint_path_init();
	rc = hc_maint_anchor_read(&a);

	if (rc == 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
						  "HAC: maintenance anchor absent (%s); node starts in service\n",
						  hc_globals.maint_path);
		return;
	}

	if (rc < 0) {
		hc_globals.maint_ignored = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: %s is unreadable or not a maintenance anchor; "
						  "ignored (the node starts in service)\n",
						  hc_globals.maint_path);
		hc_event_maintenance_rejected("unreadable", NULL, "ignored");
		return;
	}

	switch_copy_string(hc_globals.maint_anchor_group, a.group,
					   sizeof(hc_globals.maint_anchor_group));
	switch_copy_string(hc_globals.maint_anchor_uuid, a.uuid,
					   sizeof(hc_globals.maint_anchor_uuid));
	switch_copy_string(hc_globals.maint_anchor_host, a.host,
					   sizeof(hc_globals.maint_anchor_host));
	switch_copy_string(hc_globals.maint_since, a.since,
					   sizeof(hc_globals.maint_since));
	switch_copy_string(hc_globals.maint_reason, a.reason,
					   sizeof(hc_globals.maint_reason));
	hc_globals.maint_reinit_count = a.reinit_count;
	switch_copy_string(hc_globals.maint_reinit_last, a.reinit_last,
					   sizeof(hc_globals.maint_reinit_last));
	switch_copy_string(hc_globals.maint_reinit_prev_uuid, a.reinit_prev_uuid,
					   sizeof(hc_globals.maint_reinit_prev_uuid));
	switch_copy_string(hc_globals.maint_reinit_prev_host, a.reinit_prev_host,
					   sizeof(hc_globals.maint_reinit_prev_host));

	/*
	 * A foreign group is a stray file, not an identity problem: the node is
	 * correctly identified, the anchor simply belongs elsewhere.
	 */
	if (zstr(hc_globals.config.group_name) ||
		strcmp(a.group, hc_globals.config.group_name)) {
		hc_globals.maint_ignored = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: maintenance anchor %s belongs to group '%s', "
						  "this node runs '%s'; ignored\n",
						  hc_globals.maint_path, a.group,
						  zstr(hc_globals.config.group_name) ? "-" :
						  hc_globals.config.group_name);
		hc_event_maintenance_rejected("foreign-group", a.uuid, "ignored");
		return;
	}

	/*
	 * Same group, different identity: a clone or a re-image that inherited
	 * the anchor. Ignoring it would return the clone to service, so the
	 * module refuses activation instead (spec 2.2) and keeps the anchor.
	 */
	if (strcmp(a.uuid, local)) {
		hc_globals.maint_conflict = 1;
		hc_globals.maint_intent = 1;
		hc_globals.state = HC_STATE_SAFE_MODE;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "HAC: maintenance anchor identity mismatch: anchor "
						  "uuid=%s host=%s, local uuid=%s host=%s; refusing "
						  "activation (spec 2.2). Resolve with "
						  "'%s maintenance reinit' (stays parked) or fix "
						  "switchs_uuid\n",
						  a.uuid, a.host, local, hc_globals.hostname, HC_API_NAME);
		hc_event_maintenance_rejected("identity-mismatch", a.uuid, "SAFE_MODE");
		return;
	}

	hc_globals.maint_anchor = 1;
	hc_globals.maint_intent = 1;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: node parked by maintenance anchor %s "
					  "(since %s, reason \"%s\"); role=MAINTENANCE is published "
					  "from the first pulse\n",
					  hc_globals.maint_path, a.since, a.reason);
}

void hc_maint_dump(switch_stream_handle_t *stream)
{
	const char *local = hc_maint_local_uuid();

	if (!stream) {
		return;
	}

	if (hc_globals.maint_conflict) {
		stream->write_function(stream,
			"maintenance: IDENTITY MISMATCH (anchor uuid=%s host=%s, local "
			"uuid=%s host=%s) -> SAFE_MODE; use maintenance reinit\n",
			hc_globals.maint_anchor_uuid, hc_globals.maint_anchor_host,
			local, hc_globals.hostname);
	} else if (hc_globals.maint_intent) {
		stream->write_function(stream,
			"maintenance: on (anchor=%s since=%s reason=\"%s\" reinit_count=%d%s)\n",
			hc_globals.maint_path,
			hc_globals.maint_since[0] ? hc_globals.maint_since : "-",
			hc_globals.maint_reason[0] ? hc_globals.maint_reason : "-",
			hc_globals.maint_reinit_count,
			hc_globals.maint_anchor ? "" : ", runtime-only: anchor missing");
	} else if (hc_globals.maint_ignored) {
		stream->write_function(stream,
			"maintenance: ignored (anchor=%s is not for this node/group)\n",
			hc_globals.maint_path);
	} else {
		stream->write_function(stream,
			"maintenance: off (anchor absent: %s)\n", hc_globals.maint_path);
	}
}

/* ------------------------------------------------------------------------- */
/* API: maintenance status|on [reason]|off|reinit [reason]                   */
/* ------------------------------------------------------------------------- */

static switch_status_t hc_maint_on(switch_stream_handle_t *stream, const char *reason)
{
	const char *local = hc_maint_local_uuid();

	if (hc_globals.maint_conflict) {
		stream->write_function(stream,
			"-ERR identity mismatch (anchor uuid=%s host=%s, local uuid=%s "
			"host=%s); use 'maintenance reinit'\n",
			hc_globals.maint_anchor_uuid, hc_globals.maint_anchor_host,
			local, hc_globals.hostname);
		hc_event_maintenance_rejected("identity-mismatch",
									  hc_globals.maint_anchor_uuid, "refused");
		return SWITCH_STATUS_FALSE;
	}

	if (hc_globals.maint_intent && hc_globals.maint_anchor) {
		stream->write_function(stream,
			"+OK already in maintenance (anchor=%s since=%s)\n",
			hc_globals.maint_path,
			hc_globals.maint_since[0] ? hc_globals.maint_since : "-");
		return SWITCH_STATUS_SUCCESS;
	}

	/* a fresh park starts a fresh audit trail */
	hc_globals.maint_reinit_count = 0;
	hc_globals.maint_reinit_last[0] = '\0';
	hc_globals.maint_reinit_prev_uuid[0] = '\0';
	hc_globals.maint_reinit_prev_host[0] = '\0';

	if (hc_maint_anchor_write(reason) != 0) {
		stream->write_function(stream,
			"-ERR cannot write anchor %s: %s (role unchanged)\n",
			hc_globals.maint_path, strerror(errno));
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.maint_intent = 1;
	hc_globals.maint_exit_reset = 0;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: maintenance on: anchor %s written (reason \"%s\"); "
					  "role=MAINTENANCE from the next handshake tick\n",
					  hc_globals.maint_path, hc_globals.maint_reason);

	hc_event_maintenance_on();

	stream->write_function(stream, "+OK parked (anchor=%s since=%s)\n",
						   hc_globals.maint_path, hc_globals.maint_since);
	stream->write_function(stream,
		"   role=MAINTENANCE is published on the next tick (~500 ms); the "
		"MASTER slot is freed and the epoch grows only if the MASTER set "
		"changes\n");

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t hc_maint_off(switch_stream_handle_t *stream)
{
	const char *local = hc_maint_local_uuid();

	if (hc_globals.maint_conflict) {
		stream->write_function(stream,
			"-ERR identity mismatch (anchor uuid=%s, local uuid=%s); the anchor "
			"is not ours to clear -- use 'maintenance reinit' or fix "
			"switchs_uuid\n",
			hc_globals.maint_anchor_uuid, local);
		hc_event_maintenance_rejected("identity-mismatch",
									  hc_globals.maint_anchor_uuid, "refused");
		return SWITCH_STATUS_FALSE;
	}

	if (!hc_globals.maint_intent && !hc_globals.maint_anchor) {
		stream->write_function(stream,
			"-ERR not in maintenance (no anchor at %s)\n", hc_globals.maint_path);
		hc_event_maintenance_rejected("no-anchor", NULL, "refused");
		return SWITCH_STATUS_FALSE;
	}

	if (hc_globals.maint_anchor && hc_maint_anchor_remove() != 0) {
		stream->write_function(stream,
			"-ERR cannot remove anchor %s: %s (role unchanged)\n",
			hc_globals.maint_path, strerror(errno));
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.maint_intent = 0;
	hc_globals.maint_anchor = 0;
	hc_globals.maint_ignored = 0;
	/*
	 * R1: a node that left the queue re-enters at the tail. The peers still
	 * cache the old place in their view lists, so suppress their vote for one
	 * commit (hc_hs_collect_local) instead of letting it restore the old tenure.
	 * maint_exit_ms bounds that suppression: if the commit does not land, the
	 * vote is accepted again after the guard window so the node cannot spin
	 * forever (hc_hs_collect_local).
	 */
	hc_globals.maint_exit_reset = 1;
	hc_globals.maint_exit_ms = hc_mono_ms();
	hc_globals.tenure = 0;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: maintenance off: anchor removed; re-entering as SLAVE "
					  "at the tail of the queue (R1)\n");

	hc_event_maintenance_off();

	stream->write_function(stream,
		"+OK anchor removed; the node re-enters as SLAVE at the tail of the "
		"seniority queue (R1)\n");

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t hc_maint_reinit(switch_stream_handle_t *stream, const char *reason)
{
	const char *local = hc_maint_local_uuid();

	if (!hc_globals.maint_anchor && !hc_globals.maint_conflict) {
		stream->write_function(stream,
			"-ERR no anchor at %s; use 'maintenance on' to park this node\n",
			hc_globals.maint_path);
		hc_event_maintenance_rejected("no-anchor", NULL, "refused");
		return SWITCH_STATUS_FALSE;
	}

	/*
	 * reinit only legalises the identity inside an existing park decision; it
	 * must not be able to put a node into service, and it must not make a node
	 * that the cluster will never accept look healthy.
	 */
	if (!hc_member_find(hc_globals.switchs_uuid)) {
		stream->write_function(stream,
			"-ERR local switchs_uuid %s is not a member of group '%s'; add it "
			"to <members> and reload first\n",
			hc_globals.switchs_uuid,
			zstr(hc_globals.config.group_name) ? "-" : hc_globals.config.group_name);
		hc_event_maintenance_rejected("not-member",
									  hc_globals.maint_anchor_uuid, "refused");
		return SWITCH_STATUS_FALSE;
	}

	/* audit: keep the identity the anchor had before this adoption */
	switch_copy_string(hc_globals.maint_reinit_prev_uuid,
					   hc_globals.maint_anchor_uuid[0] ? hc_globals.maint_anchor_uuid : local,
					   sizeof(hc_globals.maint_reinit_prev_uuid));
	switch_copy_string(hc_globals.maint_reinit_prev_host,
					   hc_globals.maint_anchor_host[0] ? hc_globals.maint_anchor_host :
					   hc_globals.hostname,
					   sizeof(hc_globals.maint_reinit_prev_host));
	hc_globals.maint_reinit_count++;
	hc_maint_iso_now(hc_globals.maint_reinit_last,
					 sizeof(hc_globals.maint_reinit_last));

	if (hc_maint_anchor_write(reason) != 0) {
		stream->write_function(stream,
			"-ERR cannot rewrite anchor %s: %s (state unchanged)\n",
			hc_globals.maint_path, strerror(errno));
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.maint_conflict = 0;
	hc_globals.maint_ignored = 0;
	hc_globals.maint_intent = 1;
	hc_globals.maint_exit_reset = 0;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: maintenance reinit #%d: identity adopted into anchor "
					  "%s (%s/%s -> %s/%s); node stays parked\n",
					  hc_globals.maint_reinit_count, hc_globals.maint_path,
					  hc_globals.maint_reinit_prev_uuid,
					  hc_globals.maint_reinit_prev_host, local,
					  hc_globals.hostname);

	/*
	 * A SAFE_MODE start never opened the sockets. Now that the identity is
	 * legal, bring the runtime up -- still parked, so the cluster sees the
	 * node as MAINTENANCE and can be watched before `maintenance off`.
	 */
	if (hc_globals.state == HC_STATE_SAFE_MODE && hc_globals.running &&
		!hc_globals.transport_started && hc_globals.sock) {
		if (hc_transport_start() == SWITCH_STATUS_SUCCESS) {
			hc_globals.state = HC_STATE_STARTING;
			hc_membership_start();
			hc_handshake_start();
			stream->write_function(stream,
				"   transport started; the node is visible as MAINTENANCE\n");
		} else {
			stream->write_function(stream,
				"   warning: transport start failed, see the log\n");
		}
	}

	hc_event_maintenance_reinit();

	stream->write_function(stream,
		"+OK identity adopted (reinit_count=%d); the node stays in MAINTENANCE, "
		"use 'maintenance off' to return to service\n",
		hc_globals.maint_reinit_count);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_api_maintenance(switch_stream_handle_t *stream, const char *sub,
								   const char *arg)
{
	if (zstr(sub) || !strcasecmp(sub, "status")) {
		hc_maint_dump(stream);
		return SWITCH_STATUS_SUCCESS;
	}

	if (!strcasecmp(sub, "on")) {
		return hc_maint_on(stream, arg);
	}
	if (!strcasecmp(sub, "off")) {
		return hc_maint_off(stream);
	}
	if (!strcasecmp(sub, "reinit")) {
		return hc_maint_reinit(stream, arg);
	}

	stream->write_function(stream,
		"-ERR unknown maintenance command '%s' (status|on [reason]|off|reinit [reason])\n",
		sub);
	return SWITCH_STATUS_FALSE;
}
