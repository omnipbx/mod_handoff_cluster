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
 * hc_pulse.h -- binary protocol v3 for mod_handoff_cluster (spec 21)
 *
 * The codec and its data types now live in libdhac (dhac_wire.h). This header
 * is kept only as a thin back-compatibility layer: the module still refers to
 * the old `HC_*`/`hc_*` names, so they are aliased onto the authoritative
 * `DHAC_*`/`dhac_*` definitions here. This guarantees the module and the
 * library can never disagree on the wire format (a divergence -- e.g. the
 * missing HC_DEST_F_FAILOVER flag -- is impossible by construction).
 *
 * New module code should use the dhac_* names directly.
 */

#ifndef _HC_PULSE_H_
#define _HC_PULSE_H_

#include <stdint.h>
#include <stddef.h>

#include <dhac.h>
#include <dhac_wire.h>

/* ---- envelope ---------------------------------------------------------- */

#define HC_PULSE_MAGIC0       DHAC_PULSE_MAGIC0
#define HC_PULSE_MAGIC1       DHAC_PULSE_MAGIC1
#define HC_PULSE_VER          DHAC_PULSE_VER
#define HC_PULSE_HDR_LEN      DHAC_PULSE_HDR_LEN
#define HC_PULSE_MAC_LEN      DHAC_PULSE_MAC_LEN
#define HC_PULSE_MIN_LEN      DHAC_PULSE_MIN_LEN
#define HC_PULSE_MAX_LEN      DHAC_PULSE_MAX_LEN
#define HC_PULSE_MAX_NODES    DHAC_PULSE_MAX_NODES

/* ---- msg_type (byte 3) ------------------------------------------------- */

#define HC_MSG_PULSE          DHAC_MSG_PULSE
#define HC_MSG_PROBE_REQ      DHAC_MSG_PROBE_REQ
#define HC_MSG_PROBE_REP      DHAC_MSG_PROBE_REP
#define HC_MSG_STATE_REQ      DHAC_MSG_STATE_REQ
#define HC_MSG_STATE_REP      DHAC_MSG_STATE_REP
#define HC_MSG_PROXY_STATE    DHAC_MSG_OBSERVER_STATE
#define HC_MSG_PROXY_ACK      DHAC_MSG_OBSERVER_ACK
#define HC_MSG_PROXY_CMD      DHAC_MSG_OBSERVER_CMD

/* ---- TLV tags ---------------------------------------------------------- */

#define HC_TLV_TENURE_VECTOR   DHAC_TLV_TENURE_VECTOR
#define HC_TLV_RECOVERY_FROM   DHAC_TLV_RECOVERY_FROM
#define HC_TLV_RECOVERYS_FROM  DHAC_TLV_RECOVERYS_FROM
#define HC_TLV_RECOVERY_FINISH DHAC_TLV_RECOVERY_FINISH
#define HC_TLV_LOAD            DHAC_TLV_LOAD
#define HC_TLV_DEST            DHAC_TLV_DEST
#define HC_TLV_CFG_HASH        DHAC_TLV_CFG_HASH
#define HC_TLV_CAPS            DHAC_TLV_CAPS
#define HC_TLV_MAP_VIEW        DHAC_TLV_MAP_VIEW
#define HC_TLV_CMD             DHAC_TLV_CMD
#define HC_TLV_CMD_ACK         DHAC_TLV_CMD_ACK
#define HC_TLV_SESSIONS        DHAC_TLV_SESSIONS
#define HC_TLV_DEST_SUB_ITEM   DHAC_TLV_DEST_SUB_ITEM

#define HC_SUB_TAG_PROFILE     DHAC_SUB_TAG_PROFILE
#define HC_SUB_TAG_URI         DHAC_SUB_TAG_URI
#define HC_SUB_TAG_BIND_URI    DHAC_SUB_TAG_BIND_URI
#define HC_SUB_TAG_WS_BIND     DHAC_SUB_TAG_WS_BIND
#define HC_SUB_TAG_WSS_BIND    DHAC_SUB_TAG_WSS_BIND

#define HC_DEST_HDR_LEN        DHAC_DEST_HDR_LEN
#define HC_DEST_MAX_SUB        DHAC_DEST_MAX_SUB
#define HC_MAX_STR_LEN         DHAC_MAX_STR_LEN

#define HC_TLV_CRITICAL        DHAC_TLV_CRITICAL
#define HC_TLV_EXPERIMENTAL    DHAC_TLV_EXPERIMENTAL

/* ---- DEST flags -------------------------------------------------------- */

#define HC_DEST_F_DRAIN        DHAC_DEST_F_DRAIN
#define HC_DEST_F_MAINTENANCE  DHAC_DEST_F_MAINTENANCE
#define HC_DEST_F_QUARANTINE   DHAC_DEST_F_QUARANTINE
#define HC_DEST_F_BACKUP       DHAC_DEST_F_BACKUP
#define HC_DEST_F_FAILOVER     DHAC_DEST_F_FAILOVER

/* ---- CAPS bits --------------------------------------------------------- */

#define HC_CAP_LOAD            DHAC_CAP_LOAD
#define HC_CAP_CFG_HASH        DHAC_CAP_CFG_HASH
#define HC_CAP_DEST            DHAC_CAP_DEST
#define HC_CAP_MAP_VIEW        DHAC_CAP_MAP_VIEW
#define HC_CAP_RECOVERY        DHAC_CAP_RECOVERY
#define HC_CAP_CMD             DHAC_CAP_CMD
#define HC_CAP_SESSIONS        DHAC_CAP_SESSIONS

/* ---- LOAD sentinels ---------------------------------------------------- */

#define HC_LOAD_IDLE_UNKNOWN   DHAC_LOAD_IDLE_UNKNOWN
#define HC_LOAD_SESSIONS_SAT   DHAC_LOAD_SESSIONS_SAT

/* ---- decoded structures ------------------------------------------------ */

typedef dhac_pulse_fields_t   hc_pulse_fields_t;
typedef dhac_tenure_pair_t    hc_tenure_pair_t;
typedef dhac_load_t           hc_load_t;
typedef dhac_dest_sub_t       hc_dest_sub_t;
typedef dhac_dest_t           hc_dest_t;
typedef dhac_map_entry_t      hc_map_entry_t;
typedef dhac_cmd_t            hc_cmd_t;
typedef dhac_cmd_ack_t        hc_cmd_ack_t;
typedef dhac_recovery_finish_t hc_recovery_finish_t;
typedef dhac_pulse_t          hc_pulse_t;
typedef dhac_pulse_err_t      hc_pulse_err_t;

/* ---- TLV builder ------------------------------------------------------- */

typedef dhac_tlv_builder_t    hc_tlv_builder_t;

/* ---- pulse error codes ------------------------------------------------- */

#define HC_PULSE_OK           DHAC_PULSE_OK
#define HC_PULSE_E_SHORT      DHAC_PULSE_E_SHORT
#define HC_PULSE_E_MAGIC      DHAC_PULSE_E_MAGIC
#define HC_PULSE_E_LEGACY     DHAC_PULSE_E_LEGACY
#define HC_PULSE_E_VER        DHAC_PULSE_E_VER
#define HC_PULSE_E_LEN        DHAC_PULSE_E_LEN
#define HC_PULSE_E_MAC        DHAC_PULSE_E_MAC
#define HC_PULSE_E_TLV        DHAC_PULSE_E_TLV
#define HC_PULSE_E_CRITICAL   DHAC_PULSE_E_CRITICAL

/* ---- helpers / codec (delegate to libdhac) ----------------------------- */

#define hc_uuid_normalize     dhac_uuid_normalize
#define hc_uuid_node_id       dhac_uuid_node_id
#define hc_crc16_ccitt        dhac_crc16_ccitt
#define hc_msg_type_known     dhac_msg_type_known
#define hc_pulse_err2str      dhac_pulse_err2str
#define hc_msg_type2str       dhac_msg_type2str

#define hc_tlv_builder_init   dhac_tlv_builder_init
#define hc_tlv_add            dhac_tlv_add
#define hc_tlv_add_u8         dhac_tlv_add_u8
#define hc_tlv_add_u16        dhac_tlv_add_u16
#define hc_tlv_add_u32        dhac_tlv_add_u32
#define hc_tlv_add_load       dhac_tlv_add_load
#define hc_tlv_add_dest       dhac_tlv_add_dest
#define hc_tlv_add_cfg_hash   dhac_tlv_add_cfg_hash
#define hc_tlv_add_caps       dhac_tlv_add_caps
#define hc_tlv_add_tenure_vector dhac_tlv_add_tenure_vector

#define hc_pulse_encode       dhac_pulse_encode
#define hc_pulse_verify       dhac_pulse_verify
#define hc_pulse_decode       dhac_pulse_decode

#endif /* _HC_PULSE_H_ */
