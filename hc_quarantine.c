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
 * hc_quarantine.c -- quarantine anchor and the `quarantine` API (spec QUARANTINE)
 *
 * A quarantined node stays VISIBLE in the cluster map (it is part of the view
 * with role QUARANTINE and tenure 0, so it occupies no MASTER slot) but it does
 * NOT vote: libdhac excludes it from the handshake acks (hs_count_acks). The
 * intent is an operator decision that cannot be derived from pulses, so -- like
 * maintenance -- it is persisted in its own anchor file, independent of the
 * maintenance anchor. When BOTH are set, QUARANTINE wins (the node is excluded
 * from the calculations entirely until it is released).
 *
 * Write order is always "file first, then the runtime flag" (write-ahead on
 * `on`, so a crash in between leaves the node quarantined -- the safe side).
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

#define HC_QUAR_FILE    "handoff_cluster.quarantine"
#define HC_QUAR_MAGIC   "hc-quar"
#define HC_QUAR_VERSION 1
#define HC_QUAR_MAX     512

static const char *hc_quar_local_uuid(void)
{
	return hc_globals.uuid_norm[0] ? hc_globals.uuid_norm : hc_globals.switchs_uuid;
}

static void hc_quar_path_init(void)
{
	const char *dir = SWITCH_GLOBAL_dirs.storage_dir;

	if (zstr(dir)) {
		dir = SWITCH_GLOBAL_dirs.run_dir;
	}
	if (zstr(dir)) {
		dir = ".";
	}
	switch_snprintf(hc_globals.quarantine_path, sizeof(hc_globals.quarantine_path),
					"%s%s%s", dir, SWITCH_PATH_SEPARATOR, HC_QUAR_FILE);
}

static void hc_quar_iso_now(char *out, size_t len)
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
static void hc_quar_clean(char *dst, size_t len, const char *src)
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
 * 1 = anchor present and parsed (group/uuid returned), 0 = absent, -1 = present
 * but unreadable / not an anchor. A corrupt file must never quarantine a node.
 */
static int hc_quar_anchor_read(char *group, size_t glen, char *uuid, size_t ulen,
							   char *reason, size_t rlen, char *since, size_t slen)
{
	char buf[HC_QUAR_MAX];
	FILE *f;
	int have_magic = 0, version = -1;
	char line[256];

	if (group && glen) group[0] = '\0';
	if (uuid && ulen) uuid[0] = '\0';
	if (reason && rlen) reason[0] = '\0';
	if (since && slen) since[0] = '\0';

	f = fopen(hc_globals.quarantine_path, "r");
	if (!f) {
		return 0;
	}
	(void)buf;
	while (fgets(line, sizeof(line), f)) {
		char *eq = strchr(line, '=');
		char *nl;
		char *k, *v;

		if (!eq) {
			continue;
		}
		*eq = '\0';
		k = line;
		v = eq + 1;
		if ((nl = strpbrk(v, "\r\n")) != NULL) {
			*nl = '\0';
		}
		if (!strcmp(k, "magic")) {
			have_magic = !strcmp(v, HC_QUAR_MAGIC);
		} else if (!strcmp(k, "version")) {
			version = atoi(v);
		} else if (!strcmp(k, "group")) {
			if (group) hc_quar_clean(group, glen, v);
		} else if (!strcmp(k, "switchs_uuid")) {
			if (uuid) hc_quar_clean(uuid, ulen, v);
		} else if (!strcmp(k, "since")) {
			if (since) hc_quar_clean(since, slen, v);
		} else if (!strcmp(k, "reason")) {
			if (reason) hc_quar_clean(reason, rlen, v);
		}
	}
	fclose(f);

	if (!have_magic || version != HC_QUAR_VERSION) {
		return -1;
	}
	return 1;
}

static int hc_quar_anchor_write(const char *reason)
{
	char tmp[600];
	char body[HC_QUAR_MAX];
	int fd, n, rc = -1;
	const char *path = hc_globals.quarantine_path;
	const char *uuid = hc_quar_local_uuid();
	const char *group = hc_globals.config.group_name ? hc_globals.config.group_name : "-";

	hc_quar_iso_now(hc_globals.quarantine_since, sizeof(hc_globals.quarantine_since));
	hc_quar_clean(hc_globals.quarantine_reason, sizeof(hc_globals.quarantine_reason),
				  zstr(reason) ? "operator request" : reason);

	n = snprintf(body, sizeof(body),
				 "magic=%s\nversion=%d\ngroup=%s\nswitchs_uuid=%s\nhostname=%s\n"
				 "since=%s\nreason=%s\n",
				 HC_QUAR_MAGIC, HC_QUAR_VERSION, group, uuid, hc_globals.hostname,
				 hc_globals.quarantine_since, hc_globals.quarantine_reason);
	if (n < 0 || n >= (int)sizeof(body)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: quarantine anchor is too long, not written\n");
		return -1;
	}

	switch_snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot create quarantine anchor %s: %s\n",
						  tmp, strerror(errno));
		return -1;
	}
	if (write(fd, body, (size_t)n) != n) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot write quarantine anchor %s: %s\n",
						  tmp, strerror(errno));
		close(fd);
		unlink(tmp);
		return -1;
	}
	fsync(fd);
	close(fd);
	if (rename(tmp, path) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot rename quarantine anchor %s: %s\n",
						  path, strerror(errno));
		unlink(tmp);
		return -1;
	}
	rc = 0;
	return rc;
}

static int hc_quar_anchor_remove(void)
{
	if (unlink(hc_globals.quarantine_path) != 0 && errno != ENOENT) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "HAC: cannot remove quarantine anchor %s: %s\n",
						  hc_globals.quarantine_path, strerror(errno));
		return -1;
	}
	return 0;
}

void hc_quarantine_load(void)
{
	char group[64], uuid[64], reason[128], since[32];
	const char *local = hc_quar_local_uuid();
	int rc;

	hc_quar_path_init();
	rc = hc_quar_anchor_read(group, sizeof(group), uuid, sizeof(uuid),
							 reason, sizeof(reason), since, sizeof(since));

	if (rc == 0) {
		hc_globals.quarantine_intent = 0;
		hc_globals.quarantine_anchor = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
						  "HAC: quarantine anchor absent (%s); node starts in service\n",
						  hc_globals.quarantine_path);
		return;
	}
	if (rc < 0) {
		hc_globals.quarantine_intent = 0;
		hc_globals.quarantine_anchor = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: %s is unreadable or not a quarantine anchor; "
						  "ignored (the node starts in service)\n",
						  hc_globals.quarantine_path);
		return;
	}

	/* group check: a foreign anchor is ignored */
	if (!zstr(group) && strcmp(group, "-") &&
		hc_globals.config.group_name &&
		strcmp(group, hc_globals.config.group_name)) {
		hc_globals.quarantine_intent = 0;
		hc_globals.quarantine_anchor = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: quarantine anchor %s belongs to group '%s', "
						  "this node runs '%s'; ignored\n",
						  hc_globals.quarantine_path, group,
						  hc_globals.config.group_name);
		return;
	}

	/* identity check: an anchor of another node is ignored */
	if (!zstr(uuid) && strcmp(uuid, local)) {
		hc_globals.quarantine_intent = 0;
		hc_globals.quarantine_anchor = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "HAC: quarantine anchor %s belongs to uuid=%s, local "
						  "uuid=%s; ignored\n",
						  hc_globals.quarantine_path, uuid, local);
		return;
	}

	hc_globals.quarantine_intent = 1;
	hc_globals.quarantine_anchor = 1;
	hc_quar_clean(hc_globals.quarantine_reason, sizeof(hc_globals.quarantine_reason), reason);
	hc_quar_clean(hc_globals.quarantine_since, sizeof(hc_globals.quarantine_since), since);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: node quarantined by anchor %s (since %s, reason \"%s\"); "
					  "role=QUARANTINE is published from the first pulse, no vote\n",
					  hc_globals.quarantine_path, hc_globals.quarantine_since,
					  hc_globals.quarantine_reason);
}

void hc_quarantine_dump(switch_stream_handle_t *stream)
{
	if (hc_globals.quarantine_intent && hc_globals.quarantine_anchor) {
		stream->write_function(stream,
			"quarantine: on (anchor=%s since=%s reason=\"%s\")\n",
			hc_globals.quarantine_path,
			hc_globals.quarantine_since[0] ? hc_globals.quarantine_since : "-",
			hc_globals.quarantine_reason[0] ? hc_globals.quarantine_reason : "-");
	} else {
		stream->write_function(stream,
			"quarantine: off (anchor absent: %s)\n",
			hc_globals.quarantine_path[0] ? hc_globals.quarantine_path : "-");
	}
}

/* ------------------------------------------------------------------------- */
/* API: quarantine status|on [reason]|off                                    */
/* ------------------------------------------------------------------------- */

static switch_status_t hc_quarantine_on(switch_stream_handle_t *stream, const char *reason)
{
	if (hc_globals.quarantine_intent && hc_globals.quarantine_anchor) {
		stream->write_function(stream,
			"+OK already quarantined (anchor=%s since=%s)\n",
			hc_globals.quarantine_path,
			hc_globals.quarantine_since[0] ? hc_globals.quarantine_since : "-");
		return SWITCH_STATUS_SUCCESS;
	}

	if (hc_quar_anchor_write(reason) != 0) {
		stream->write_function(stream,
			"-ERR cannot write quarantine anchor %s\n", hc_globals.quarantine_path);
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.quarantine_intent = 1;
	hc_globals.quarantine_anchor = 1;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: quarantine on: anchor %s written (reason \"%s\"); "
					  "role=QUARANTINE from the next handshake tick, node does not vote\n",
					  hc_globals.quarantine_path, hc_globals.quarantine_reason);

	stream->write_function(stream,
		"+OK quarantine on (anchor=%s since=%s)\n",
		hc_globals.quarantine_path,
		hc_globals.quarantine_since[0] ? hc_globals.quarantine_since : "-");
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t hc_quarantine_off(switch_stream_handle_t *stream)
{
	if (!hc_globals.quarantine_intent && !hc_globals.quarantine_anchor) {
		stream->write_function(stream,
			"-ERR not quarantined (no anchor at %s)\n", hc_globals.quarantine_path);
		return SWITCH_STATUS_FALSE;
	}

	if (hc_globals.quarantine_anchor && hc_quar_anchor_remove() != 0) {
		stream->write_function(stream,
			"-ERR cannot remove quarantine anchor %s\n", hc_globals.quarantine_path);
		return SWITCH_STATUS_FALSE;
	}

	hc_globals.quarantine_intent = 0;
	hc_globals.quarantine_anchor = 0;
	hc_globals.quarantine_since[0] = '\0';
	hc_globals.quarantine_reason[0] = '\0';

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "HAC: quarantine off: anchor removed; node re-enters the "
					  "cluster at the tail of the queue\n");

	stream->write_function(stream, "+OK quarantine off\n");
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t hc_api_quarantine(switch_stream_handle_t *stream, const char *sub,
								  const char *arg)
{
	if (zstr(sub) || !strcasecmp(sub, "status")) {
		hc_quarantine_dump(stream);
		return SWITCH_STATUS_SUCCESS;
	}
	if (!strcasecmp(sub, "on")) {
		return hc_quarantine_on(stream, arg);
	}
	if (!strcasecmp(sub, "off")) {
		return hc_quarantine_off(stream);
	}

	stream->write_function(stream,
		"-ERR unknown quarantine command '%s' (status|on [reason]|off)\n", sub);
	return SWITCH_STATUS_FALSE;
}
