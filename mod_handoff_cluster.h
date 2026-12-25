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
 * mod_handoff_cluster.h -- Handoff Cluster Core (Stage 1)
 *
 * See promts/HANDOFF/mod_handoff_cluster_spec.md for the full specification.
 */

#ifndef _MOD_HANDOFF_CLUSTER_H_
#define _MOD_HANDOFF_CLUSTER_H_

#include <switch.h>
#include <stdint.h>

#include "hc_pulse.h"

#define HC_MODNAME "mod_handoff_cluster"
#define HC_API_NAME "handoff_cluster"
#define HC_CONF_NAME "handoff_cluster.conf"

/*
 * Module version, reported by the 'handoff_cluster version' API command.
 * Bump on every feature release (X.Y.Z).
 */
#define HC_VERSION "1.1.0"

/*
 * Version of the heartbeat protocol carried in every packet.
 * v3: binary envelope (hc_pulse.h, spec 21); the textual v2 ("HAC...")
 * is no longer produced and is only recognised to report a mixed cluster.
 */
#define HC_PROTO_VER DHAC_PROTO_VERSION

/*
 * Limits are taken from the authoritative libdhac definitions (dhac.h, pulled
 * in via hc_pulse.h), so the module and the library can never disagree.
 * HC_PULSE_MAX_LEN already aliases DHAC_PULSE_MAX_LEN.
 */
#define HC_MAX_NODES          DHAC_MAX_NODES
#define HC_MAX_RECOVERY_FROM  DHAC_MAX_RECOVERY_FROM
#define HC_MAX_PULSE          HC_PULSE_MAX_LEN          /* 1400, spec 21.6 */
#define HC_HASH_HEX_LEN       DHAC_HASH_HEX_LEN         /* 8 bytes -> 16 hex + NUL */

/*
 * DEST sub-items cadence (spec 21.5): how many cluster PULSEs between two
 * samples of the sofia profile addresses. Used only when the SESSIONS
 * cadence (session-interval) is disabled, so the proxy still refreshes.
 */
#define HC_SUB_DEFAULT_INTERVAL 5

/* Defaults (see spec section 14) */
#define HC_DEF_DESIRED_MASTERS 6
#define HC_DEF_MIN_SLAVES 2
#define HC_DEF_REDISTRIBUTE_THRESHOLD 50
#define HC_DEF_HEARTBEAT_INTERVAL 1000
#define HC_DEF_START_ELECTION_TIMEOUT 30
#define HC_DEF_T_CONFIRM 10000
#define HC_DEF_FAILURE_THRESHOLD 3000
#define HC_DEF_PROBE_COUNT 3
#define HC_DEF_PROBE_INTERVAL 500
#define HC_DEF_T_GRACE 60000
#define HC_DEF_ANTI_FLAPPING 60000
#define HC_DEF_ANTI_FLAPPING_THRESHOLD 3
#define HC_DEF_FLAPPING_HOLD 15000
/*
 * Handshake tick: the granularity of a map commit. 500 ms = normal;
 * below 500 ms = extreme (LAN demos, sub-second failover); above 500 ms =
 * medium (WAN/jitter, lower CPU). Clamped to [50, 2000] ms so a typo cannot
 * turn the handshake thread into a busy loop or stall commits for minutes.
 */
#define HC_DEF_TICK_INTERVAL 500
#define HC_TICK_MIN_MS 50
#define HC_TICK_MAX_MS 2000
/* Short local guard against role oscillation (SLAVE->MASTER only); the
 * first commit after start (UNKNOWN -> *) and self-demote are never
 * delayed. Replaces the old 60 s global anti-flapping gate that also
 * blocked a legitimate failover promotion. */
#define HC_LOCAL_FLAP_GUARD_MS 5000
#define HC_DEF_REJOIN_COOLDOWN_WAIT 10000
#define HC_DEF_REJOIN_MASTER_COOLDOWN 300000
#define HC_DEF_REJOIN_FINISH_TIMEOUT 60000
#define HC_DEF_SELF_DRAIN_TIMEOUT 120000
#define HC_DEF_SKEW_BOUND 2000
#define HC_DEF_SKEW_SAFE_MODE 1000
#define HC_DEF_CLAIM_LEASE_TIMEOUT 30000
#define HC_DEF_CLAIM_BATCH_SIZE 10
#define HC_DEF_CLAIM_MAX_RETRIES 3

/*
 * Recovery/takeover integration (spec 10/11).
 *
 * takeover-ttl is the SAFETY FUSE for a published recovery marker, measured in
 * cluster PULSEs: when pulse_count * heartbeat-interval exceeds it the marker
 * is DROPPED (both recovery_from and recoverys_from). It only covers "started
 * but hung" / "never started" (a manual `handoff_takeover takeover` publishes
 * nothing) and MUST NOT declare a successful finish. A completed recovery is
 * signalled by the takeover_done handler, which calls
 * dhac_ctx_recovery_done() to clear the marker and arm RECOVERY_FINISH.
 * Clamped to [HC_TAKEOVER_TTL_MIN_MS, HC_TAKEOVER_TTL_MAX_MS].
 */
#define HC_DEF_TAKEOVER_TTL 1000
#define HC_TAKEOVER_TTL_MIN_MS 100
#define HC_TAKEOVER_TTL_MAX_MS 10000

/*
 * formulaV2 (spec 10.2) integer constants. Fractional constants are kept
 * x100 so the algorithm stays in integer arithmetic (no libm on the hot path).
 */
#define HC_FORMULA_CPU_ALPHA_X100      200   /* CPU_ALPHA    = 2.0            */
#define HC_FORMULA_MIN_CPU_IDLE_X100   1500  /* MIN_CPU_IDLE = 15.0 %         */
#define HC_FORMULA_MAX_SESS_RATIO_X100 95    /* MAX_SESS_RATIO = 0.95         */

/* Maximum simultaneous dead-master recoveries tracked locally */
#define HC_MAX_DEAD_MASTERS HC_MAX_NODES

/* How many PULSEs a recovery_finish burst is repeated (spec 11.1: 1-2) */
#define HC_FINISH_PULSES 3

/*
 * state-actions (spec state-actions): per-profile ops bound to a role.
 * default-timeout-ms is the per-action confirmation budget: a short-lived
 * worker thread sends the command and waits for the mod_sofia event (or the
 * timeout) before it exits. It is clamped to [100, 60000] ms so a typo cannot
 * turn the wait into a busy loop or stall a transition for minutes.
 */
#define HC_DEF_STATE_ACTION_TIMEOUT_MS 10000
#define HC_STATE_ACTION_TIMEOUT_MIN_MS 100
#define HC_STATE_ACTION_TIMEOUT_MAX_MS 60000
#define HC_STATE_ACTION_OP_LEN 16

/*
 * Node states (spec 2.3): the same values as dhac_state_t (dhac.h). The module
 * keeps its HC_STATE_* spellings, aliased onto the authoritative enum, so the
 * wire byte (dhac_state_to_byte) and the role map cannot diverge.
 */
typedef dhac_state_t hc_state_t;
#define HC_STATE_BOOT            DHAC_STATE_BOOT
#define HC_STATE_STARTING        DHAC_STATE_STARTING
#define HC_STATE_PROPOSED_MASTER DHAC_STATE_PROPOSED_MASTER
#define HC_STATE_PROPOSED_SLAVE  DHAC_STATE_PROPOSED_SLAVE
#define HC_STATE_MASTER          DHAC_STATE_MASTER
#define HC_STATE_SLAVE           DHAC_STATE_SLAVE
#define HC_STATE_MAINTENANCE     DHAC_STATE_MAINTENANCE
#define HC_STATE_SAFE_MODE       DHAC_STATE_SAFE_MODE
#define HC_STATE_DECLARED_HUNG   DHAC_STATE_DECLARED_HUNG
#define HC_STATE_QUARANTINE      DHAC_STATE_QUARANTINE
#define HC_STATE_UNKNOWN         DHAC_STATE_UNKNOWN

/* Custom event subclasses (spec 13.1) */
#define HC_EVENT_DEBUG_CHANGED  "handoff_cluster::debug_changed"
#define HC_EVENT_STATE_CHANGE   "handoff_cluster::state_change"
#define HC_EVENT_NODE_DEAD      "handoff_cluster::node_dead"
#define HC_EVENT_TAKEOVER_START "handoff_cluster::takeover_start"
#define HC_EVENT_TAKEOVER_DONE  "handoff_cluster::takeover_done"
#define HC_EVENT_TAKEOVER_FAIL  "handoff_cluster::takeover_fail"
#define HC_EVENT_SKEW           "handoff_cluster::skew"
#define HC_EVENT_GARBAGE        "handoff_cluster::garbage"
#define HC_EVENT_SAFE_MODE      "handoff_cluster::safe_mode"
#define HC_EVENT_QUARANTINE     "handoff_cluster::quarantine"

/* Stage 1 completeness: every transition an operator can observe on the
 * stand has a matching event (spec 13.1). */
#define HC_EVENT_CONFIG_ERROR         "handoff_cluster::config_error"
#define HC_EVENT_CONFIG_LOADED        "handoff_cluster::config_loaded"
#define HC_EVENT_SUBSYSTEM            "handoff_cluster::subsystem"
#define HC_EVENT_ROLE_CHANGED         "handoff_cluster::role_changed"
#define HC_EVENT_MAINTENANCE_ON       "handoff_cluster::maintenance_on"
#define HC_EVENT_MAINTENANCE_OFF      "handoff_cluster::maintenance_off"
#define HC_EVENT_MAINTENANCE_REINIT   "handoff_cluster::maintenance_reinit"
#define HC_EVENT_MAINTENANCE_REJECTED "handoff_cluster::maintenance_rejected"
#define HC_EVENT_RECOVERY_FROM        "handoff_cluster::recovery_from"
#define HC_EVENT_RECOVERYS_FROM       "handoff_cluster::recoverys_from"
#define HC_EVENT_RECOVERY_FINISH      "handoff_cluster::recovery_finish"
#define HC_EVENT_REJOIN               "handoff_cluster::rejoin"
#define HC_EVENT_REDISTRIBUTION       "handoff_cluster::redistribution"
#define HC_EVENT_STATE_ACTION         "handoff_cluster::state_action"

/*
 * Subclasses fired by mod_handoff_takeover that the cluster SUBSCRIBES to
 * (spec 11). They are owned/reserved by that module; here they are only used
 * as bind keys, so the load order of the two modules does not matter.
 */
#define HC_HT_EVENT_TAKEOVER_START "handoff_takeover::takeover_start"
#define HC_HT_EVENT_TAKEOVER_DONE  "handoff_takeover::takeover_done"

/* One cluster member as configured by the platform */
typedef struct hc_member {
	char *switchs_uuid;         /* as written in the file (may be dashed/uppercase) */
	char uuid_norm[65];         /* normalized: 32 lowercase hex, no dashes (spec 21.11);
								 * for legacy non-UUID ids: lowercased raw string */
	uint32_t node_id;           /* v3 wire identity: SHA-256(uuid_norm)[0..3] */
	char *node_ip;
	char *hostname;
	switch_sockaddr_t *addr;   /* resolved at transport init */
	struct hc_member *next;
} hc_member_t;

/* One proxy recipient (Kamailio): address only, no switchs-uuid (spec 21.8) */
typedef struct hc_proxy_member {
	char *node_ip;
	char *hostname;
	switch_sockaddr_t *addr;   /* resolved at proxy transport init */
	struct hc_proxy_member *next;
} hc_proxy_member_t;

/*
 * Second send profile: PROXY_STATE for the SIP proxy. It has its own
 * multicast group/port/key and is consumed only by the proxy -- the cluster
 * logic never reads it. Disabled unless enabled="true" and a key is present.
 */
typedef struct hc_proxy_config {
	int enabled;
	char *interface;
	char *multicast_address;
	int port;                 /* default 4097, separate from the cluster 4096 */
	int ttl;                  /* mcast-ttl: multicast TTL, not a liveness timer */
	int interval;             /* PROXY_STATE period, default 1000 ms */
	int setid;                /* dispatcher set on the proxy side, not on the wire */
	char *key;
	int unicast_only;         /* mode="unicast" or empty multicast-address */
	hc_proxy_member_t *members;
} hc_proxy_config_t;

/* Runtime view of a peer (built from received pulses) */
typedef struct hc_peer {
	char node_uuid[64];
	char hostname[128];
	char node_ip[32];
	hc_state_t role;
	uint32_t epoch;
	uint32_t boot;           /* sender's boot id: seq restarts with it */
	uint32_t last_seq;
	uint64_t last_seen_ms;   /* local monotonic, ms */
	uint64_t last_ts;        /* remote wallclock, ms */
	int64_t  skew_ms;        /* local_wall - pulse_ts at last pulse (signed) */
	/*
	 * LOAD projection from the peer's pulse (spec 21.5). Both values are raw
	 * core metrics: idle percentage and the session ceiling. There is no
	 * session count here on purpose -- the wire does not carry it.
	 */
	uint32_t cpu_idle_x100;  /* switch_core_idle_cpu()*100, valid when load_valid */
	uint32_t session_limit;  /* switch_core_session_limit(0) of the peer         */
	int      load_valid;     /* 0 = no LOAD yet, or idle was unknown (0xFF)      */
	/*
	 * SESSIONS projection (spec 21.8). The field is sampled on the wire:
	 * absence means "no new sample", not "zero calls", so the last value is
	 * kept until a newer TLV arrives. sessions_ms is the local monotonic
	 * arrival time and exists only to show the age in `status`.
	 */
	uint16_t sessions;       /* switch_core_session_count() of the peer         */
	int      sessions_valid; /* 0 = no SESSIONS TLV seen yet                    */
	uint64_t sessions_ms;    /* local monotonic when the sample arrived         */
	uint32_t node_id;       /* v3 wire identity (derived from the UUID) */
	uint32_t tenure;        /* queue seniority: epoch of admission, 0 = not admitted */
	/*
	 * Recovery markers as seen in this peer's pulse (spec 11.1). Stage 1
	 * carries declarations only: who announced that it is recovering our
	 * node, and whether it has finished.
	 */
	char mk_from[64];                                  /* recovery_from  */
	char mk_multi[HC_MAX_RECOVERY_FROM][64];           /* recoverys_from */
	int mk_multi_count;
	int mk_finish;                                     /* finish seen     */
	uint64_t mk_finish_ms;
	int mk_handled;   /* this death was already accounted for by the markers */

	char recovery_from[64];
	char recoverys_from[HC_MAX_RECOVERY_FROM][64];
	int recoverys_count;

	/* membership (FD) state */
	int alive;
	int dead_declared;
	uint64_t dead_since_ms;
	uint64_t last_probe_ms;
	int probes_left;
	int missed_pulses;		/* consecutive missed pulses (age / heartbeat) */

	/* anti-flapping state (per peer, FD level) */
	uint64_t flap_window_start_ms;	/* start of the current counting window */
	int flap_count;					/* ALIVE->SUSPECT transitions in the window */
	int flapping;					/* 1 = suppressed from view/tenure/epoch */
	uint64_t flapping_until_ms;		/* hold end (flapping-hold) */
	int flap_recovery_needed;		/* MASTER went FLAPPING -> publish recovery_from */
	/*
	 * Planned evacuation (spec 7.2 / 11.1). A peer that was a MASTER and is
	 * now parked in MAINTENANCE still holds live calls: the survivors move
	 * them exactly as for a dead MASTER. The pulse carries only the current
	 * role, so prev_role remembers the role before the last change; the
	 * transition MASTER -> MAINTENANCE arms maint_recovery_needed, a one-shot
	 * for the current parking episode, cleared when the peer leaves
	 * MAINTENANCE (a later park is a new event).
	 */
	hc_state_t prev_role;
	int maint_recovery_needed;

	/* handshake projection from the peer's pulse */
	uint32_t hs_state;
	char hs_assignment[HC_HASH_HEX_LEN];
	char hs_view[HC_HASH_HEX_LEN];
	uint32_t hs_view_count;
	char hs_view_list[HC_MAX_NODES][64];
	uint32_t hs_view_tenure[HC_MAX_NODES];
	int hs_view_len;
	uint64_t hs_view_ms;     /* freshness of the STATE_REP cache (spec 21.7) */
	uint64_t last_state_rep_ms;   /* rate limit for STATE_REQ answers */
	char hs_ack[HC_HASH_HEX_LEN];

	struct hc_peer *next;
} hc_peer_t;

/*
 * One <role state="..." op="..."/> of a managed profile (spec state-actions).
 * A profile is "managed" only when it has the full MASTER/SLAVE/MAINTENANCE
 * role set; a <profile> without <role> is declared but never acted upon.
 */
typedef struct hc_profile_role {
	hc_state_t state;
	char op[HC_STATE_ACTION_OP_LEN];   /* start|stop|restart|rescan */
} hc_profile_role_t;

typedef struct hc_profile_action {
	char name[64];
	int role_count;                    /* 0 = not managed */
	hc_profile_role_t roles[3];
	struct hc_profile_action *next;
} hc_profile_action_t;

/* Runtime configuration of the group */
typedef struct hc_config {
	char *group_name;
	char *interface;
	char *multicast_address;
	int port;
	int ttl;
	int unicast_only;   /* group mode="unicast" or empty multicast-address */

	int desired_masters;
	int min_slaves;
	int redistribute_threshold;

	int heartbeat_interval;
	int start_election_timeout;
	int t_confirm;
	int failure_threshold;
	int probe_count;
	int probe_interval;
	int t_grace;
	int anti_flapping;				/* flap counting window (ms) */
	int anti_flapping_threshold;	/* drops per window to declare FLAPPING */
	int flapping_hold;				/* how long a FLAPPING peer stays out (ms) */
	int tick_interval;				/* handshake tick (ms): <500 extreme, 500 normal, >500 medium */
	int rejoin_cooldown_wait;
	int rejoin_master_cooldown;
	int rejoin_finish_timeout;
	int self_drain_timeout;
	int takeover_ttl;   /* spec 10/11: safety fuse for a recovery marker (ms) */

	/* spec state-actions: managed profiles + confirmation budget */
	hc_profile_action_t *state_actions;
	int state_action_timeout_ms;   /* default-timeout-ms */

	/*
	 * SESSIONS cadence (spec 21.8), a group-level parameter. -1 = never
	 * sample, 5..60 = sample switch_core_session_count() every N-th cluster
	 * PULSE. It is a CADENCE, not a switch: 0 and out-of-range values
	 * degrade to -1 with a WARNING. Default 5. One sample feeds both
	 * profiles: PULSE carries it to peers, PROXY_STATE re-sends the cache.
	 */
	int session_interval;

	int skew_bound;
	int skew_safe_mode;

	char *security_key;
	/*
	 * Bind the FD tuning (anti-flapping-threshold / flapping-hold) and the
	 * handshake pacing (tick-interval) into the HMAC key derivation. With
	 * this on, a node with different values cannot even authenticate against
	 * the group: the HMAC fails instead of silently diverging the view or
	 * pacing. Off by default so a rolling update from a build without these
	 * parameters keeps working; turn it on only when every node runs the
	 * same version and the same values.
	 */
	int fd_params_in_key;
	int claim_lease_timeout;
	int claim_batch_size;
	int claim_max_retries;

	hc_member_t *members;

	hc_proxy_config_t proxy;    /* spec 21.8: optional second profile */

	/* v3: 8-byte hash of the cluster-relevant part of this configuration
	 * (group/cluster/timers/probes/time + member set). Nodes with different
	 * values are running different cluster configurations (spec 21.5). */
	uint8_t cfg_hash[8];
	int cfg_hash_set;

	/*
	 * spec 300: local TopoID FS<Region:0-F><AZ:0-F><Slot:00-3F>, carried in
	 * every codec-0x30 pulse as the TOPO TLV. Not part of cfg_hash (it is a
	 * per-node property). DHAC_TOPO_INVALID when <topo> is absent.
	 */
	dhac_topo_t topo;
	int topo_set;
	/*
	 * Node kind carried with the TopoID (dhac_topo.h). This module is a
	 * FreeSWITCH slot node, so it is always DHAC_TOPO_TYPE_SLOT; the XML
	 * type= attribute is validated against that and any other value is
	 * rejected.
	 */
	uint8_t topo_type;
} hc_config_t;

/*
 * Maintenance anchor (spec 7.2) -- the ONLY state this module persists.
 *
 * The role map is derived from pulses and is never written to disk: a stale
 * map would resurrect dead MASTERs and disagree with the fencing token. The
 * anchor holds the one fact that cannot be derived from anything -- the
 * operator's intent "this node is parked" -- plus the identity that wrote it.
 */
typedef struct hc_maint_anchor {
	int  version;
	char group[64];
	char uuid[64];        /* normalized switchs_uuid of the parked node */
	char host[128];
	char since[32];
	char reason[128];
	int  reinit_count;
	char reinit_last[32];
	char reinit_prev_uuid[64];
	char reinit_prev_host[128];
} hc_maint_anchor_t;

/*
 * Clock probe cache (spec 4.4 / 13.1).
 *
 * `peers` only exists for pulses that PASSED the skew check, so a node that
 * rejects everything as stale shows an empty peer list -- exactly the case an
 * operator needs to see. This table is filled BEFORE validation: it answers
 * "did we hear from this member at all, with what timestamp, and how far off
 * is our clock" even when every packet is dropped.
 */
typedef struct hc_rx_probe {
	char node_uuid[64];
	int  seen;              /* 0 = no packet since load                 */
	uint64_t local_ts;      /* local CLOCK_REALTIME when the packet came */
	uint64_t pulse_ts;      /* sender CLOCK_REALTIME, ms                */
	int64_t  delta_ms;      /* local_wall - pulse_ts (signed)           */
	uint32_t stale_count;   /* packets dropped as stale from this node  */
	int level;              /* 0 ok, 1 drift (>=50%), 2 exceeded (>100%)*/
} hc_rx_probe_t;

/*
 * One in-progress recovery of a dead MASTER (spec 11).
 *
 * The entry is created ONLY by the cluster's own DEAD detection -- never by
 * a takeover event, otherwise a manual `handoff_takeover takeover` would
 * publish a marker. type selects the wire tag:
 *   HC_TLV_RECOVERY_FROM  (0x02) single: one node covers the whole slot and
 *                                completes with a recovery_finish burst;
 *   HC_TLV_RECOVERYS_FROM (0x03) multi:  several nodes split the load and
 *                                simply withdraw when done.
 * The entry is removed on takeover_done (matched by uuid) or when the safety
 * fuse (takeover-ttl) expires.
 */
typedef struct hc_dead_master {
	char uuid[64];          /* switchs_uuid of the dead master (normalized)     */
	uint32_t node_id;       /* v3 wire id of the dead master (RECOVERY_FROM tag) */
	uint8_t type;           /* HC_TLV_RECOVERY_FROM / HC_TLV_RECOVERYS_FROM     */
	int started;            /* takeover_start seen                              */
	uint32_t pulse_count;   /* PULSEs since creation (fuse: * heartbeat)        */
	int finish_left;        /* type 0x02: recovery_finish pulses still to send  */
	uint32_t quota;         /* sessions passed to takeover (formulaV2)          */
	uint64_t created_ms;    /* local monotonic, diagnostics                     */
} hc_dead_master_t;

/* Global module state */
typedef struct hc_globals {
	switch_memory_pool_t *pool;
	switch_mutex_t *mutex;

	/* identity */
	char switchs_uuid[64];
	char uuid_norm[65];      /* normalized switchs_uuid (spec 21.11) */
	uint32_t node_id;        /* SHA-256(uuid_norm)[0..3], the v3 wire id */
	char switchname[128];
	char hostname[256];
	char runtime_uuid[SWITCH_UUID_FORMATTED_LENGTH + 1];

	/* state */
	volatile int running;
	volatile int debug;
	volatile int dump_pulse;  /* debug raw: decode+log every outgoing pulse */
	hc_state_t state;
	uint32_t epoch;
	uint32_t tenure;        /* own place in the seniority queue, 0 = not admitted */
	char assignment_hash[65];

	/*
	 * Maintenance (spec 7.2). maint_intent is the map INPUT: it makes this
	 * node HC_STATE_MAINTENANCE in every node's map and frees its Master slot.
	 * maint_conflict means the anchor belongs to another identity (clone or
	 * re-image): the module refuses activation and stays in SAFE_MODE until
	 * the operator resolves it with `maintenance reinit`.
	 */
	int maint_intent;
	int maint_anchor;        /* anchor present and consistent with us */
	int maint_conflict;      /* identity mismatch -> SAFE_MODE          */
	int maint_ignored;       /* anchor present but not ours (group/fmt) */
	int maint_exit_reset;    /* left maintenance: re-enter at the tail  */
	uint64_t maint_exit_ms;  /* when maint_exit_reset was armed (timeout guard) */
	int maint_reinit_count;
	char maint_path[512];
	char maint_since[32];
	char maint_reason[128];
	char maint_anchor_group[64];
	char maint_anchor_uuid[64];
	char maint_anchor_host[128];
	char maint_reinit_last[32];
	char maint_reinit_prev_uuid[64];
	char maint_reinit_prev_host[128];

	/*
	 * Quarantine (spec QUARANTINE). A quarantined node stays VISIBLE in the
	 * map (uuid:QUARANTINE:0;) but NEVER votes -- libdhac excludes it from the
	 * handshake acks. The intent lives in its own anchor file, independent of
	 * maintenance; when both are set, QUARANTINE wins.
	 */
	int quarantine_intent;
	int quarantine_anchor;    /* anchor present and consistent with us */
	char quarantine_path[512];
	char quarantine_since[32];
	char quarantine_reason[128];

	/*
	 * Recovery markers / rejoin gate (spec 11). Stage 1 has no session
	 * transfer (that is Stage 3), so a declaration is published and finished
	 * within a short window; what matters here is the WAIT logic of a node
	 * that sees its own uuid in somebody else's declaration.
	 */
	struct {
		int state;                /* hc_rejoin_state_t                     */
		uint64_t state_ms;
		/*
		 * The published markers live in hc_dead_master[] (spec 11); mk only
		 * keeps the WAIT side and the recovery_finish burst counter.
		 */
		int finish_left;          /* recovery_finish pulses still to send  */
		char wait_single[64];     /* the node recovering us (single case)  */
		char wait_multi[HC_MAX_NODES][64];
		int wait_multi_count;
		uint64_t absent_ms;       /* since when our uuid is not declared   */
		uint64_t wait_started_ms;
	} mk;

	/*
		* In-progress dead-master recoveries (spec 11). Written by the handshake
		* thread (add), the takeover event handler (start/done) and the send
		* thread (per-PULSE tick); guarded by dead_lock, never by peers_lock.
		*/
	hc_dead_master_t dead_masters[HC_MAX_DEAD_MASTERS];
	int dead_master_count;
	switch_mutex_t *dead_lock;
	int shutting_down;      /* set at unload; the event handler checks it first */

	/* configuration */
	hc_config_t config;

	/* transport */
	switch_socket_t *sock;
	switch_sockaddr_t *mcast_addr;
	switch_sockaddr_t *bind_addr;
	/*
	 * Multicast RX socket (multicast mode only): bound to 0.0.0.0:port and
	 * joined to the group via iface_ip. A socket bound to the unicast
	 * iface_ip does NOT receive group datagrams on Linux, so multicast
	 * PULSE is read from here while `sock` keeps unicast (probes/STATE) and
	 * all transmission (spec: bind = probe source; IP_MULTICAST_IF = egress).
	 */
	switch_socket_t *mcast_rx_sock;
	switch_sockaddr_t *mcast_rx_bind_addr;
	char iface_ip[32];
	/*
	 * Where iface_ip came from (spec 3.2): "self-node-ip" when it was taken
	 * from our own <member> record, "override" when `interface` was a
	 * literal IPv4. Shown by `status` so an operator can tell why a node
	 * publishes from this particular address.
	 */
	char iface_ip_source[16];
	switch_thread_t *send_thread;
	switch_thread_t *recv_thread;
	volatile int transport_started;
	/* libdhac observe tick (step 5b-1): 50 ms, parallel to the module engine */
	switch_thread_t *tick_thread;
	/*
	 * DEST/subs sampler runs in its own low-priority thread (1 s): the
	 * sofia.status.info call it makes is synchronous and must never block the
	 * 50 ms engine tick (a stalled tick looks like SUSPECT/DEAD to peers).
	 */
	switch_thread_t *subs_thread;
	switch_thread_t *membership_thread;
	volatile int membership_started;

	/* handshake state (spec 6) */
	struct {
		uint32_t state;              /* 0 none, 1 join, 2 proposal, 3 result */
		char assignment_hash[HC_HASH_HEX_LEN];
		char view_hash[HC_HASH_HEX_LEN];
		uint32_t view_count;
		char view[HC_MAX_NODES][64];
		uint32_t view_tenure[HC_MAX_NODES];
		int view_len;
		char ack_hash[HC_HASH_HEX_LEN];
		char committed_hash[HC_HASH_HEX_LEN];
		/*
		 * Hash of the MASTER set of the last committed map. The fencing token
		 * grows only when this changes: a SLAVE joining/leaving must not mint
		 * a new epoch (spec 21.14).
		 */
		char committed_masters[HC_HASH_HEX_LEN];
		uint32_t committed_view_count;   /* size of the last committed view */
		hc_state_t committed_role;   /* role of the last committed map */
		uint64_t last_commit_ms;
		uint64_t last_tick_ms;
	} hs;
	switch_thread_t *handshake_thread;
	volatile int handshake_started;
	uint32_t hb_seq;
	uint32_t boot_id;        /* unique per module load; guards the replay window */
	uint32_t nonce_counter;
	uint64_t last_pulse_ms;        /* last successful pulse publication */
	uint64_t last_probe_sent_ms;   /* last unicast probe sent */
	uint64_t last_state_req_ms;    /* last STATE_REQ broadcast (tenure == 0) */
	uint8_t group_key[32];
	int group_key_set;
	uint8_t proxy_key[32];    /* SHA256(proxy.key | group | "proxy") */
	int proxy_key_set;

	/* peers */
	switch_hash_t *peers;
	switch_mutex_t *peers_lock;

	/* transport identity (spec 21.2) */
	uint16_t group_id;       /* crc16_ccitt(group_name), pre-filter only */
	int group_id_set;

	/* local load sample (spec 21.5 LOAD TLV), raw core metrics only */
	uint8_t load_idle_pct;        /* switch_core_idle_cpu(): 0..100, 0xFF unknown */
	uint16_t load_session_limit;  /* switch_core_session_limit(0), 0xFFFF sat.    */

	/*
	 * Diagnostics: a member listed in the configuration that never sent a
	 * single packet since load is invisible in `alive=N/M` (only the
	 * denominator grows) and silently raises the quorum threshold. Warn once
	 * per entry instead of staying quiet.
	 */
	uint64_t started_ms;         /* monotonic at transport init             */
	uint64_t members_warned;     /* bitmask over config members (HC_MAX_NODES) */

	/* counters / diagnostics */
	uint64_t garbage_count;
	uint64_t packets_sent;
	uint64_t packets_recv;
	uint64_t packets_dup;
	uint64_t hmac_fail;
	uint64_t short_pkt;
	uint64_t bad_magic;
	uint64_t bad_ver;
	uint64_t bad_group;
	uint64_t unknown_node;
	uint64_t stale_ts;
	uint64_t malformed_tlv;
	uint64_t critical_tlv;
	uint64_t legacy_v2;
	uint64_t ip_mismatch;

	/* ESL events (spec 13.1): monotonic counter, so a consumer can tell two
	 * identical transitions apart (e.g. settle -> active -> settle). */
	uint32_t event_seq;

	/*
	 * Clock probes, indexed by member. Written by the recv thread, read by
	 * `status` under peers_lock; the table is never trusted for liveness.
	 */
	hc_rx_probe_t rx[HC_MAX_NODES];

	/* proxy profile (spec 21.8): separate socket/thread */
	switch_socket_t *proxy_sock;
	switch_sockaddr_t *proxy_mcast_addr;
	switch_sockaddr_t *proxy_bind_addr;
	switch_thread_t *proxy_thread;
	volatile int proxy_started;
	uint64_t last_proxy_ms;
	uint64_t proxy_sent;
	uint64_t proxy_recv;

	/*
	 * SESSIONS sampling (spec 21.8): one shared sample, two consumers.
	 * hc_sessions_tick() is driven by the cluster PULSE (the only profile
	 * that always runs); PROXY_STATE re-sends the cached value every time.
	 * local_sessions is a 16-bit word read by the proxy thread without a
	 * lock -- the race is benign and the value is diagnostic only.
	 */
	volatile uint16_t local_sessions;  /* last sampled switch_core_session_count */
	uint64_t local_sessions_ms;        /* local monotonic when sampled          */
	uint32_t session_tick;             /* PULSEs since the last sample          */
	int session_pending;               /* force a sample on the next PULSE      */

	/*
	 * DEST connection descriptors (spec 21.5). Sampled from mod_sofia
	 * (`sofia.status.info`) on a cadence and cached; the proxy profile
	 * re-sends the cache every pulse. The proxy thread reads the cache
	 * without a lock -- the race is benign and the values are diagnostic.
	 */
	hc_dest_sub_t local_subs[HC_DEST_MAX_SUB];
	uint8_t  local_sub_count;          /* 0..HC_DEST_MAX_SUB                    */
	uint64_t local_subs_ms;            /* local monotonic when sampled          */
	uint32_t sub_tick;                 /* PULSEs since the last sample          */
	int      sub_pending;              /* force a sample on the next PULSE      */

	/* configuration source (the file actually read from disk) */
	char config_path[512];
	char config_error[256];   /* reason of the last load/reload failure */
	long config_mtime;
	long config_size;
	int xml_synced;           /* global MAIN_XML_ROOT matches the file */
	int transport_deferred;   /* file asks for another transport tuple: unload+load needed */
} hc_globals_t;

extern hc_globals_t hc_globals;

/* hc_config.c */
switch_status_t hc_config_load(switch_bool_t reload);
void hc_config_cleanup(void);
const char *hc_state2str(hc_state_t state);
hc_state_t hc_state_from_str(const char *s);
uint8_t hc_state_to_byte(hc_state_t state);
hc_state_t hc_state_from_byte(uint8_t b);
hc_member_t *hc_member_find(const char *uuid);
hc_member_t *hc_member_find_node_id(uint32_t node_id);
void hc_cfg_hash_hex(char out[HC_HASH_HEX_LEN]);

/* hc_events.c */
switch_status_t hc_fire_event(const char *subclass, switch_event_t *event);
switch_status_t hc_events_reserve_subclasses(void);
void hc_events_free_subclasses(void);

/* Common envelope: HAC-Node-UUID/Node-Name/Group/State/Node-Id/Epoch/
 * Tenure/Seq/Ts is added by the helpers below (hc_fire_event(NULL) does it
 * for the legacy call sites). Callers update hc_globals BEFORE firing. */
void hc_event_state(hc_state_t old_state, hc_state_t new_state,
					const char *assignment);
void hc_event_role(hc_state_t role, uint32_t epoch, const char *assignment,
				   int acks, int majority);
void hc_event_config_error(const char *reason);
void hc_event_config_loaded(int members);
void hc_event_subsystem_group(const char *action);
void hc_event_subsystem_proxy(const char *action);
void hc_event_maintenance_on(void);
void hc_event_maintenance_off(void);
void hc_event_maintenance_reinit(void);
void hc_event_maintenance_rejected(const char *reason, const char *anchor_uuid,
								   const char *action);
void hc_event_recovery_from(const char *action, const char *from,
							uint32_t epoch, uint64_t until_ms,
							const char *role);
void hc_event_recoverys_from(const char *action, const char *from, int count,
							 uint32_t epoch);
void hc_event_recovery_finish(const char *from, const char *mode,
							  uint64_t duration_ms);
void hc_event_rejoin(const char *action, const char *from);
void hc_event_node_dead(const char *peer_uuid, uint32_t peer_node_id);
void hc_event_safe_mode(const char *reason);
void hc_event_quarantine(const char *action, const char *reason);

/*
 * Clock skew. Fired for EVERY pulse in a drift zone (no rate limit -- the
 * monitoring consumer deduplicates), with a signed delta:
 *   delta > 0 -> local clock is AHEAD of the sender
 *   delta < 0 -> local clock is BEHIND the sender
 * threshold_pct is 50 (drift-start) or 100 (exceeded, packet will be dropped).
 */
void hc_event_skew(const char *peer_uuid, uint32_t peer_node_id,
				   int64_t delta_ms, uint64_t bound_ms, int threshold_pct,
				   uint64_t pulse_ts);

/* hc_transport.c */
uint64_t hc_mono_ms(void);
uint64_t hc_wall_ms(void);

/*
 * Age of a timestamp, safe against a concurrent update: `seen` is written
 * under peers_lock while the reader may have sampled `now` just before, so
 * `seen` can be a few ms in the FUTURE relative to `now`. A plain unsigned
 * subtraction then wraps to ~2^64 (observed as "no pulse for
 * 18446744073709551615ms" in the FD log). A never-seen peer (seen == 0)
 * yields 0. Inline so the FD/takeover/handshake paths all share one guard.
 */
static inline uint64_t hc_age_ms(uint64_t now, uint64_t seen)
{
	return (seen && seen <= now) ? (now - seen) : 0;
}
switch_status_t hc_transport_init(void);
switch_status_t hc_transport_start(void);
void hc_transport_stop(void);
void hc_transport_shutdown(void);
switch_status_t hc_transport_resolve_members(void);
switch_status_t hc_transport_apply_config(void);
int hc_transport_prune_peers(void);
switch_status_t hc_transport_send_pulse(void);
switch_status_t hc_transport_send_probe(const char *node_uuid);
void hc_transport_send_state_req(void);
int hc_transport_alive_count(void);
int hc_transport_peer_count(void);
switch_status_t hc_peer_snapshot(const char *uuid, hc_peer_t *out);
void hc_transport_dump_peers(switch_stream_handle_t *stream, int json);
/* Clock probe table: every configured member, including [never seen]. */
void hc_transport_dump_clocks(switch_stream_handle_t *stream, int json);

/* hc_handshake.c */
switch_status_t hc_handshake_start(void);
void hc_handshake_stop(void);
void hc_handshake_dump(switch_stream_handle_t *stream, int json);

/* hc_membership.c */
switch_status_t hc_membership_start(void);
void hc_membership_stop(void);
int hc_membership_alive_count(void);   /* includes self */
int hc_membership_dead_count(void);
int hc_membership_quorum_ok(void);
/* Has this configured member ever been seen since load? (self counts as seen) */
int hc_membership_member_seen(const char *uuid);
void hc_membership_dump(switch_stream_handle_t *stream, int json);

/* API commands (hc_api.c) */
switch_status_t hc_api_help(switch_stream_handle_t *stream);
switch_status_t hc_api_version(switch_stream_handle_t *stream);
switch_status_t hc_api_debug(switch_stream_handle_t *stream, const char *arg);
switch_status_t hc_api_status(switch_stream_handle_t *stream, int json);
switch_status_t hc_api_sync_clock(switch_stream_handle_t *stream, switch_bool_t when_idle);
switch_status_t hc_api_reload(switch_stream_handle_t *stream);

/* hc_maint.c (spec 7.2) */
const char *hc_maint_path(void);
void hc_maint_path_init(void);
/* 1 = anchor found, 0 = absent, -1 = unreadable/not an anchor */
int  hc_maint_anchor_read(hc_maint_anchor_t *a);
int  hc_maint_anchor_write(const char *reason);
int  hc_maint_anchor_remove(void);
void hc_maint_load(void);           /* at module load, after the identity */
void hc_maint_dump(switch_stream_handle_t *stream);
switch_status_t hc_api_maintenance(switch_stream_handle_t *stream,
								   const char *sub, const char *arg);

/* hc_quarantine.c */
void hc_quarantine_load(void);      /* at module load, after the identity */
void hc_quarantine_dump(switch_stream_handle_t *stream);
switch_status_t hc_api_quarantine(switch_stream_handle_t *stream,
								  const char *sub, const char *arg);

/* hc_markers.c (spec 11): recovery markers + rejoin gate */
typedef enum {
	HC_RJ_NONE = 0,      /* nothing declared about us                  */
	HC_RJ_WAIT_SINGLE,   /* someone published recovery_from = us       */
	HC_RJ_WAIT_MULTI,    /* our uuid is in peers' recoverys_from       */
	HC_RJ_SETTLE,        /* declarations resolved, cooldown running    */
	HC_RJ_ACTIVE         /* rejoin finished, normal SLAVE              */
} hc_rejoin_state_t;

/*
 * Deterministic role assignment (former hc_roles.h). Kept in the module
 * header so hc_takeover / hc_markers can take the map by pointer without
 * depending on the (now removed) role engine; the map is produced by libdhac
 * and mirrored into hc_globals.
 */
typedef struct hc_assignment {
	int count;
	char uuid[HC_MAX_NODES][64];
	hc_state_t role[HC_MAX_NODES];
	uint32_t tenure[HC_MAX_NODES];
	char hash[HC_HASH_HEX_LEN];
} hc_assignment_t;

void hc_markers_add_tlvs(hc_tlv_builder_t *b);
void hc_markers_tick(const struct hc_assignment *a);
void hc_markers_dump(switch_stream_handle_t *stream);
const char *hc_markers_state_str(int state);

/* hc_takeover.c (spec 10/11): dead-master table, async launch.
 * formulaV2 itself now lives in libdhac; the quota arrives via
 * on_failover_consider. */
typedef struct hc_redist_result {
	uint32_t quota_self;   /* allocations[self], sessions (channels)         */
	uint32_t total;        /* R: lost sessions of the dead master            */
	uint32_t unallocated;  /* tail the fleet cannot take (>= quota unmet)    */
	int candidates;        /* nodes (incl. self) that passed the filter      */
	int single;            /* 1 = whole slot to one node, no water-filling   */
	char single_uuid[64];  /* the node that takes the whole slot when single */
} hc_redist_result_t;

void hc_takeover_launch(const char *dead_uuid, uint8_t type, uint32_t quota);
switch_status_t hc_takeover_bind(void);
void hc_takeover_unbind(void);
int  hc_dead_master_add(const char *uuid, uint32_t node_id, uint8_t type, uint32_t quota);
void hc_dead_master_remove(const char *uuid);
void hc_dead_master_dump(switch_stream_handle_t *stream, int json);
/*
 * Safety fuse (takeover-ttl): drop tracked recoveries older than takeover-ttl.
 * Called from the 50 ms tick thread; covers "never started" and "started but
 * hung", so a stuck entry can never block a later death of the same node.
 */
void hc_dead_master_tick(void);
/*
 * Defer freeing a string dropped from the live configuration on reload: the
 * transport threads read hc_globals.config without a lock and may still hold
 * the pointer, so it is kept until unload (freed by hc_config_cleanup()).
 */
void hc_config_defer_free(char *p);
void hc_event_redistribution(const char *target, const char *mode, uint32_t quota,
							 uint32_t total, uint32_t unallocated, int candidates);

/* hc_state_action.c (spec state-actions): profile/core actions on state change */
switch_status_t hc_state_action_init(void);
void hc_state_action_shutdown(void);
void hc_state_action_transition(hc_state_t old_state, hc_state_t new_state);
void hc_state_action_bootstrap(void);   /* enforce pause at runtime start */
void hc_state_action_dump(switch_stream_handle_t *stream, int json);
void hc_event_state_action(const char *target, const char *action,
						   const char *profile, const char *result);

#endif /* _MOD_HANDOFF_CLUSTER_H_ */
