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
 * One envelope for every message: fixed header (F) + mandatory fields (V) +
 * optional TLV block (O) + 16-byte MAC. The message kind is selected by
 * msg_type; the payload set by TLV tags. The codec is deliberately free of
 * FreeSWITCH dependencies (only hc_crypto.h + libc) so it can be unit-tested
 * standalone and reused by the Kamailio proxy module.
 */

#ifndef _HC_PULSE_H_
#define _HC_PULSE_H_

#include <stdint.h>
#include <stddef.h>

/* ---- envelope ---------------------------------------------------------- */

#define HC_PULSE_MAGIC0 'H'
#define HC_PULSE_MAGIC1 'C'
#define HC_PULSE_VER    3

#define HC_PULSE_HDR_LEN 56                          /* F + V + ext_len     */
#define HC_PULSE_MAC_LEN 16                          /* truncated HMAC-SHA256 */
#define HC_PULSE_MIN_LEN (HC_PULSE_HDR_LEN + HC_PULSE_MAC_LEN)   /* 72 */
/*
 * 1400 keeps every datagram under the smallest common MTU-safe budget
 * (1500 - IP/UDP headers - margin). A PROXY_STATE with the full DEST (four
 * connection descriptors of five strings each) fits here (spec 21.13).
 */
#define HC_PULSE_MAX_LEN 1400

#define HC_PULSE_MAX_NODES 64

/* ---- msg_type (byte 3) ------------------------------------------------- */

#define HC_MSG_PULSE       0x01
#define HC_MSG_PROBE_REQ   0x02
#define HC_MSG_PROBE_REP   0x03
#define HC_MSG_STATE_REQ   0x04
#define HC_MSG_STATE_REP   0x05
#define HC_MSG_PROXY_STATE 0x10
#define HC_MSG_PROXY_ACK   0x11
#define HC_MSG_PROXY_CMD   0x12

/* ---- TLV tags ---------------------------------------------------------- */

#define HC_TLV_TENURE_VECTOR   0x01
#define HC_TLV_RECOVERY_FROM   0x02
#define HC_TLV_RECOVERYS_FROM  0x03
#define HC_TLV_RECOVERY_FINISH 0x04
#define HC_TLV_LOAD            0x05
#define HC_TLV_DEST            0x06
#define HC_TLV_CFG_HASH        0x07
#define HC_TLV_CAPS            0x08
#define HC_TLV_MAP_VIEW        0x09
#define HC_TLV_CMD             0x0A
#define HC_TLV_CMD_ACK         0x0B
/*
 * 0x0C SESSIONS (spec 21.8): the CURRENT channel count of the sender.
 * Present only in the pulses that carry a fresh sample (`session-interval`),
 * so absence means "no new sample", never "zero calls". Value 0xFFFF means
 * ">= 65535" (same saturation as LOAD.session_limit). Unit is CHANNELS, the
 * same as session_limit, so utilization = sessions / session_limit is valid
 * without any legs-per-call conversion.
 */
#define HC_TLV_SESSIONS        0x0C

/*
 * DEST sub-items (spec 21.5). A DEST payload carries up to HC_DEST_MAX_SUB
 * connection descriptors. Each is wrapped in a nested container
 * (HC_TLV_DEST_SUB_ITEM, u16 length) whose body is a sequence of string
 * sub-TLVs with a 1-byte length. The nested 1-byte length is safe because a
 * single string is capped at HC_MAX_STR_LEN (255); the outer container and the
 * DEST TLV itself keep the 2-byte length (spec 21.4).
 */
#define HC_TLV_DEST_SUB_ITEM 0x10

#define HC_SUB_TAG_PROFILE   0x01   /* sofia profile name (e.g. internal)    */
#define HC_SUB_TAG_URI       0x02   /* profile URL: sip:...:5060             */
#define HC_SUB_TAG_BIND_URI  0x03   /* profile BIND-URL                      */
#define HC_SUB_TAG_WS_BIND   0x04   /* profile WS-BIND-URL                   */
#define HC_SUB_TAG_WSS_BIND  0x05   /* profile WSS-BIND-URL                  */

/* DEST fixed header: ver1+flags1+prio1+weight2+maxload2+setid1+interval4+sub_count1 */
#define HC_DEST_HDR_LEN 13
#define HC_DEST_MAX_SUB 4           /* connection descriptors per DEST       */
#define HC_MAX_STR_LEN  255         /* one sub-TLV string, no NUL on the wire */

#define HC_TLV_CRITICAL     0x80   /* tag bit: unknown -> drop packet */
#define HC_TLV_EXPERIMENTAL 0x40   /* 0x40..0x7F: ignore by all       */

/* ---- DEST flags -------------------------------------------------------- */

#define HC_DEST_F_DRAIN       0x01
#define HC_DEST_F_MAINTENANCE 0x02
#define HC_DEST_F_QUARANTINE  0x04
#define HC_DEST_F_BACKUP      0x08

/* ---- CAPS bits --------------------------------------------------------- */

#define HC_CAP_LOAD        0x00000001u
#define HC_CAP_CFG_HASH    0x00000002u
#define HC_CAP_DEST        0x00000004u
#define HC_CAP_MAP_VIEW    0x00000008u
#define HC_CAP_RECOVERY    0x00000010u
#define HC_CAP_CMD         0x00000020u
#define HC_CAP_SESSIONS    0x00000040u   /* may send SESSIONS (0x0C) */

/* ---- LOAD sentinels ---------------------------------------------------- */

/*
 * LOAD carries raw core metrics (spec 21.5):
 *   cpu_idle_pct  = switch_core_idle_cpu()          (0..100, 0xFF unknown)
 *   session_limit = switch_core_session_limit(0)    (0xFFFF saturated)
 * No derived values (100-idle, /2, utilization) are put on the wire: the
 * consumer converts to its own units. A consumer that needs the busy
 * percentage computes 100 - cpu_idle_pct itself.
 */
#define HC_LOAD_IDLE_UNKNOWN  0xFF
#define HC_LOAD_SESSIONS_SAT  0xFFFF

/* ---- decoded structures ------------------------------------------------ */

typedef struct hc_pulse_fields {
	uint8_t  msg_type;
	uint8_t  hs_state;
	uint8_t  role;
	uint16_t group_id;
	uint32_t node_id;
	uint32_t boot_id;
	uint32_t epoch;
	uint32_t seq;
	uint64_t ts;
	uint32_t tenure;
	uint8_t  assignment_hash[8];
	uint8_t  ack[8];
} hc_pulse_fields_t;

typedef struct hc_tenure_pair {
	uint32_t node_id;
	uint32_t tenure;
} hc_tenure_pair_t;

typedef struct hc_load {
	uint8_t  cpu_idle_pct;      /* switch_core_idle_cpu(): 0..100, 0xFF unknown */
	uint16_t session_limit;     /* switch_core_session_limit(0), 0xFFFF sat.    */
	uint16_t calls;             /* reserved, not sent (spec 21.5)               */
	uint16_t loadavg_x100;      /* reserved, not sent (spec 21.5)               */
	int      has_calls;
	int      has_loadavg;
} hc_load_t;

/*
 * One connection descriptor of a DEST (spec 21.5): the addresses a proxy may
 * forward to. Strings are NUL-terminated in the C structure and length-prefixed
 * (no NUL) on the wire; an empty string is not written at all (prefix-read on
 * decode). Fixed size -- no heap on the hot path (the count is bounded by
 * HC_DEST_MAX_SUB).
 */
typedef struct hc_dest_sub {
	char profile[HC_MAX_STR_LEN + 1];       /* sofia profile name       */
	char uri[HC_MAX_STR_LEN + 1];           /* profile URL              */
	char bind_uri[HC_MAX_STR_LEN + 1];      /* profile BIND-URL         */
	char ws_bind_uri[HC_MAX_STR_LEN + 1];   /* profile WS-BIND-URL      */
	char wss_bind_uri[HC_MAX_STR_LEN + 1];  /* profile WSS-BIND-URL     */
} hc_dest_sub_t;

typedef struct hc_dest {
	uint8_t  ver;              /* 2 (spec 21.5)                           */
	uint8_t  flags;            /* HC_DEST_F_*                             */
	uint8_t  priority;
	uint16_t weight;           /* 0 = not set                             */
	uint16_t maxload;          /* 0 = not set                             */
	uint8_t  setid;            /* dispatcher set on the proxy (u8)        */
	uint32_t interval;         /* proxy pulse period, ms (u32)            */
	uint8_t  sub_count;        /* 0..HC_DEST_MAX_SUB                      */
	hc_dest_sub_t sub[HC_DEST_MAX_SUB];   /* fixed array, never heap  */
} hc_dest_t;

typedef struct hc_map_entry {
	uint32_t node_id;
	uint8_t  role;
} hc_map_entry_t;

typedef struct hc_cmd {
	uint32_t cmd_id;
	uint8_t  op;
	uint32_t initiator;
	uint32_t target;
	uint64_t ts;
} hc_cmd_t;

typedef struct hc_cmd_ack {
	uint32_t cmd_id;
	uint64_t ts;
} hc_cmd_ack_t;

typedef struct hc_recovery_finish {
	uint32_t recovered;
	uint32_t initiator;
	uint32_t cmd_id;
} hc_recovery_finish_t;

typedef struct hc_pulse {
	hc_pulse_fields_t f;
	uint16_t ext_len;
	uint8_t  mac[HC_PULSE_MAC_LEN];

	/* O-part, decoded */
	int has_tenure_vector;
	int tenure_count;
	hc_tenure_pair_t tenure[HC_PULSE_MAX_NODES];

	int has_load;
	hc_load_t load;

	int has_sessions;      /* SESSIONS TLV present in THIS pulse */
	uint16_t sessions;     /* switch_core_session_count(), 0xFFFF saturated */

	int has_dest;
	hc_dest_t dest;

	int has_cfg_hash;
	uint8_t cfg_hash[8];

	int has_caps;
	uint32_t caps;

	int has_map;
	int map_count;
	hc_map_entry_t map[HC_PULSE_MAX_NODES];

	int has_cmd;
	hc_cmd_t cmd;

	int has_cmd_ack;
	hc_cmd_ack_t cmd_ack;

	int has_recovery_from;
	uint32_t recovery_from;

	int has_recoverys_from;
	int recoverys_count;
	uint32_t recoverys_from[HC_PULSE_MAX_NODES];

	int has_recovery_finish;
	hc_recovery_finish_t recovery_finish;
} hc_pulse_t;

typedef enum hc_pulse_err {
	HC_PULSE_OK = 0,
	HC_PULSE_E_SHORT,     /* length outside [72, 1400]                   */
	HC_PULSE_E_MAGIC,     /* not 'HC'                                    */
	HC_PULSE_E_LEGACY,    /* textual v2 ('HAC')                          */
	HC_PULSE_E_VER,       /* ver != 3                                    */
	HC_PULSE_E_LEN,       /* total_len/ext_len inconsistent              */
	HC_PULSE_E_MAC,       /* HMAC mismatch                               */
	HC_PULSE_E_TLV,       /* malformed TLV                               */
	HC_PULSE_E_CRITICAL   /* unknown critical TLV                        */
} hc_pulse_err_t;

/* ---- helpers ----------------------------------------------------------- */

/* Normalize a UUID: strip '-', lowercase, require exactly 32 hex chars.
 * out must have room for 33 bytes. Returns 1 on success, 0 on bad input. */
int hc_uuid_normalize(const char *uuid, char out[33]);

/* node_id = first 4 bytes (big-endian) of SHA-256(normalized uuid).
 * Returns 1 on success, 0 on bad input. */
int hc_uuid_node_id(const char *uuid, uint32_t *out);

/* CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection. */
uint16_t hc_crc16_ccitt(const char *s);

int hc_msg_type_known(uint8_t msg_type);

const char *hc_pulse_err2str(hc_pulse_err_t err);
const char *hc_msg_type2str(uint8_t msg_type);

/* ---- TLV builder ------------------------------------------------------- */

typedef struct hc_tlv_builder {
	uint8_t *buf;
	size_t   cap;
	size_t   used;
	int      err;   /* set on overflow; further adds are no-ops */
} hc_tlv_builder_t;

void hc_tlv_builder_init(hc_tlv_builder_t *b, uint8_t *buf, size_t cap);
int  hc_tlv_add(hc_tlv_builder_t *b, uint8_t tag, const void *val, uint16_t len);
int  hc_tlv_add_u8(hc_tlv_builder_t *b, uint8_t tag, uint8_t v);
int  hc_tlv_add_u16(hc_tlv_builder_t *b, uint8_t tag, uint16_t v);
int  hc_tlv_add_u32(hc_tlv_builder_t *b, uint8_t tag, uint32_t v);

int hc_tlv_add_load(hc_tlv_builder_t *b, const hc_load_t *l);
int hc_tlv_add_dest(hc_tlv_builder_t *b, const hc_dest_t *d);
int hc_tlv_add_cfg_hash(hc_tlv_builder_t *b, const uint8_t hash[8]);
int hc_tlv_add_caps(hc_tlv_builder_t *b, uint32_t caps);
int hc_tlv_add_tenure_vector(hc_tlv_builder_t *b,
							 const hc_tenure_pair_t *pairs, int count);

/* ---- codec ------------------------------------------------------------- */

/*
 * Encode a packet into buf. tlv/tlv_len is the already built O-part (may be
 * NULL/0). If key is non-NULL and key_len > 0, the 16-byte MAC is appended;
 * otherwise the MAC is left zero (HMAC disabled, debug only).
 * Returns 0 on success, -1 on bad arguments or insufficient buffer.
 */
int hc_pulse_encode(uint8_t *buf, size_t cap, const hc_pulse_fields_t *f,
					const uint8_t *tlv, size_t tlv_len,
					const uint8_t *key, size_t key_len,
					size_t *out_len);

/*
 * Verify envelope and MAC before any field is parsed ("verify before parse").
 * key may be NULL/0 to skip the MAC check (HMAC disabled).
 */
hc_pulse_err_t hc_pulse_verify(const uint8_t *buf, size_t len,
							   const uint8_t *key, size_t key_len);

/*
 * Verify + decode. Does NOT check group_id or membership: the caller does
 * that against its own configuration.
 */
hc_pulse_err_t hc_pulse_decode(const uint8_t *buf, size_t len,
							   const uint8_t *key, size_t key_len,
							   hc_pulse_t *out);

#endif /* _HC_PULSE_H_ */
