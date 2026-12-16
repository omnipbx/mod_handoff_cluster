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
 * hc_dhac.h -- bridge between mod_handoff_cluster and the standalone libdhac
 *
 * The cluster core (wire codec, crypto, water-filling, config, FD, roles,
 * handshake, markers, observer) now lives in libdhac (Deterministic High
 * Availability Cluster). This file maps the already-parsed hc_config_t onto a
 * dhac_config_t and drives a libdhac context from the module:
 *   - step 5a: create the context and cross-check CFG_HASH;
 *   - step 5b-1: live dual-run -- feed the same received datagrams to
 *     dhac_engine_on_packet(), tick dhac_engine_tick() every 50 ms and log a
 *     periodic divergence summary. The module's own engine stays authoritative
 *     and the library's send_udp is suppressed (observe only), so the wire is
 *     never duplicated.
 */

#ifndef _HC_DHAC_H_
#define _HC_DHAC_H_

#include "mod_handoff_cluster.h"
#include <dhac.h>

/* Build a dhac_config_t from hc_globals.config. Returns 0 on success. */
int hc_dhac_config_build(dhac_config_t *out);

/*
 * Hot-reload the engine from the current configuration (member set, timers,
 * keys). Returns DHAC_OK (0) on success, DHAC_ERR_RELOAD_DEFERRED when the new
 * configuration asks for a transport tuple that cannot be applied live, or a
 * negative dhac_err_t on failure (err_buf carries the reason).
 */
dhac_err_t hc_dhac_reload(char *err_buf, size_t err_len);

/*
 * Create the libdhac context from the current configuration and log the
 * CFG_HASH cross-check (module vs library). The context is created with the
 * real I/O callbacks but stays passive: it is not ticked and its send_udp is
 * suppressed until hc_dhac_live_start(). Safe to call at load.
 */
switch_status_t hc_dhac_shadow_start(void);
void hc_dhac_shadow_stop(void);

/* ------------------------------------------------------------------------- */
/* Migration step 5b-1: live dual-run (observe only)                         */
/* ------------------------------------------------------------------------- */
/*
 * The module's own engine stays authoritative. The libdhac context runs in
 * parallel: it consumes the same received datagrams, is ticked every 50 ms and
 * periodically logs a divergence summary (state/epoch/tenure/alive/quorum/
 * cfg_hash). Outgoing libdhac datagrams are captured and structurally
 * cross-decoded by the module codec, but not emitted (send_udp is gated).
 */
void hc_dhac_live_start(void);
void hc_dhac_live_stop(void);

/* Feed one received datagram to the observe context (channel 0=cluster). */
void hc_dhac_live_packet(int channel, const uint8_t *buf, size_t len,
						 const char *src_ip, uint16_t src_port);

/* Tick the observe context (called from the 50 ms tick thread). */
void hc_dhac_live_tick(void);

#endif /* _HC_DHAC_H_ */
