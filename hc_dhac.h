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
 *   - hc_dhac_shadow_start() creates the context and cross-checks CFG_HASH;
 *   - the library IS the authoritative cluster engine: the module feeds every
 *     received datagram to dhac_engine_on_packet(), ticks dhac_engine_tick()
 *     every 50 ms and emits pulses through the real send_udp callback. The name
 *     "shadow" is historical (the 5a cross-check step); the context is live.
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
 * Resolve every configured destination (members, observer/proxy recipients and
 * multicast groups) once, so the hot send path never allocates from the pool.
 * Called at engine start and after a successful reload.
 */
void hc_dhac_addrs_preseed(void);

/*
 * Signal the engine that a recovery it announced has actually COMPLETED (the
 * host's takeover finished). Removes the engine's dead-master marker and, for a
 * single recovery, arms the RECOVERY_FINISH burst. Serialized under the engine
 * lock. Safe to call for an unknown uuid.
 */
void hc_dhac_recovery_done(const char *uuid);

/*
 * Create the libdhac context from the current configuration and log the
 * CFG_HASH cross-check (module vs library). The context is created with the
 * real I/O callbacks but stays passive: it is not ticked and its send_udp is
 * suppressed until hc_dhac_live_start(). Safe to call at load.
 */
switch_status_t hc_dhac_shadow_start(void);
void hc_dhac_shadow_stop(void);

/* ------------------------------------------------------------------------- */
/* Live engine lifecycle                                                     */
/* ------------------------------------------------------------------------- */
/*
 * Bring the libdhac context online: it is ticked every 50 ms and its send_udp
 * emits the real pulses. hc_dhac_live_stop() stops ticking; the context itself
 * is destroyed by hc_dhac_shadow_stop() at unload.
 */
void hc_dhac_live_start(void);
void hc_dhac_live_stop(void);

/* Feed one received datagram to the engine context (channel 0=cluster). */
void hc_dhac_live_packet(int channel, const uint8_t *buf, size_t len,
						 const char *src_ip, uint16_t src_port);

/* Tick the engine context (called from the 50 ms tick thread). */
void hc_dhac_live_tick(void);

#endif /* _HC_DHAC_H_ */
