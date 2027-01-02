/*
 * Copyright 2008 Search Solution Corporation
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */


/*
 * heartbeat.h -
 */

#ifndef _HEARTBEAT_H_
#define _HEARTBEAT_H_

#ident "$Id$"

#include "connection_defs.h"

/* heartbeat */
#define HB_DEFAULT_HA_PORT_ID                           (59901)
#define HB_DEFAULT_APPLY_MAX_MEM_SIZE                   (500)
#define HB_DEFAULT_APPLY_WORKER_COUNT                   (1)
#define HB_MAX_APPLY_WORKER_COUNT                       (32)	/* applylogdb sizes its per-worker arrays by this */

#define HB_DEFAULT_INIT_TIMER_IN_MSECS                  (10*1000)
#define HB_DEFAULT_HEARTBEAT_INTERVAL_IN_MSECS          (500)
#define HB_DEFAULT_CALC_SCORE_INTERVAL_IN_MSECS         (3*1000)
#define HB_DEFAULT_CHECK_VALID_PING_SERVER_INTERVAL_IN_MSECS  (1*60*60*1000)
#define HB_TEMP_CHECK_VALID_PING_SERVER_INTERVAL_IN_MSECS     (5*60*1000)
#define HB_DEFAULT_FAILOVER_WAIT_TIME_IN_MSECS          (3*1000)
#define HB_DEFAULT_START_CONFIRM_INTERVAL_IN_MSECS      (3*1000)
#define HB_DEFAULT_DEREG_CONFIRM_INTERVAL_IN_MSECS      (500)
#define HB_DEFAULT_MAX_PROCESS_START_CONFIRM            (20)
#define HB_DEFAULT_MAX_PROCESS_DEREG_CONFIRM            (120)
#define HB_DEFAULT_UNACCEPTABLE_PROC_RESTART_TIMEDIFF_IN_MSECS   (2*60*1000)
#define HB_DEFAULT_CHANGEMODE_INTERVAL_IN_MSECS		(5*1000)
#define HB_DEFAULT_MAX_HEARTBEAT_GAP                    (5)
#define HB_MIN_DIFF_CHECK_DISK_FAILURE_INTERVAL_IN_SECS (10)

#define HB_JOB_TIMER_IMMEDIATELY                        (0)
#define HB_JOB_TIMER_WAIT_A_SECOND                      (1*1000)
#define HB_JOB_TIMER_WAIT_500_MILLISECOND               (5*100)
#define HB_JOB_TIMER_WAIT_100_MILLISECOND               (1*100)
#define HB_DISK_FAILURE_CHECK_TIMER_IN_MSECS            (1*100)

#define HB_START_WAITING_TIME_IN_SECS			(10)
#define HB_STOP_WAITING_TIME_IN_SECS			(1)

/* heartbeat resource process type */
enum hb_proc_type
{
  HB_PTYPE_SERVER = 0,
  HB_PTYPE_COPYLOGDB = 1,
  HB_PTYPE_APPLYLOGDB = 2,
  HB_PTYPE_MAX
};
typedef enum hb_proc_type HB_PROC_TYPE;
#define HB_PTYPE_SERVER_STR             "HA-server"
#define HB_PTYPE_COPYLOGDB_STR          "HA-copylogdb"
#define HB_PTYPE_APPLYLOGDB_STR         "HA-applylogdb"
#define HB_PTYPE_STR_SZ                 (16)

enum HBP_CLUSTER_MESSAGE
{
  HBP_CLUSTER_HEARTBEAT = 0,
  HBP_CLUSTER_MSG_MAX
};

#define HB_MAX_GROUP_ID_LEN		(64)
#define HB_MAX_SZ_PROC_EXEC_PATH        (128)
#define HB_MAX_NUM_PROC_ARGV            (16)
#define HB_MAX_SZ_PROC_ARGV             (64)
#define HB_MAX_SZ_PROC_ARGS             (HB_MAX_NUM_PROC_ARGV*HB_MAX_SZ_PROC_ARGV)

/* heartbeat node state */
enum HB_NODE_STATE
{
  HB_NSTATE_UNKNOWN = 0,
  HB_NSTATE_SLAVE = 1,
  HB_NSTATE_TO_BE_MASTER = 2,
  HB_NSTATE_TO_BE_SLAVE = 3,
  HB_NSTATE_MASTER = 4,
  HB_NSTATE_REPLICA = 5,
  HB_NSTATE_MAX
};

#define HB_NSTATE_UNKNOWN_STR   "unknown"
#define HB_NSTATE_SLAVE_STR     "slave"
#define HB_NSTATE_TO_BE_MASTER_STR    "to-be-master"
#define HB_NSTATE_TO_BE_SLAVE_STR "to-be-slave"
#define HB_NSTATE_MASTER_STR    "master"
#define HB_NSTATE_REPLICA_STR   "replica"

#define HB_NSTATE_STR_SZ        (32)

typedef enum HB_NODE_STATE HB_NODE_STATE_TYPE;

/*
 * HA verdict: what the cub_master of a node concludes about the other nodes, for the HA processes of the node.
 * The cub_master is the only one that hears the other nodes: an applylogdb drops the log of a source it has not
 * received (cut) only when the cub_master of its node declares the source lost.
 */

/* how the last master left, as the cub_master of this node heard it */
enum HB_DEPARTURE
{
  HB_DEPARTURE_NONE = 0,	/* no old master: this node became master without losing one */
  HB_DEPARTURE_RESIGNED = 1,	/* it told it was no longer master (demote, hb stop, deact) */
  HB_DEPARTURE_SILENT = 2	/* it went silent while master */
};

/* why a promotion of this node ended */
enum HB_PROMOTION_END
{
  HB_PROMOTION_END_NONE = 0,
  HB_PROMOTION_END_DEMOTE = 1,
  HB_PROMOTION_END_FAILBACK = 2,
  HB_PROMOTION_END_DEACT = 3,
  HB_PROMOTION_END_STANDBY = 4,	/* the server reported standby */
  HB_PROMOTION_END_RESOURCE = 5,	/* the resource of this node was no longer master */
  HB_PROMOTION_END_PROMOTED_AGAIN = 6	/* this node became master again before the promotion ended */
};

/* why a node is not declared lost */
enum HB_WAIT_REASON
{
  HB_WAIT_NONE = 0,		/* it is declared lost */
  HB_WAIT_NOT_MASTER = 1,	/* this node is not master */
  HB_WAIT_NOT_ELAPSED = 2,	/* it has been heard since this node became master, or not long enough ago */
  HB_WAIT_NEVER_HEARD = 3,	/* this cub_master has never heard it: it may hold log this node does not know of */
  HB_WAIT_RESIGNED = 4,		/* it resigned as master: it may come back with the rest of its log */
  HB_WAIT_OTHER_NODE_HEARD = 5,	/* another node is heard: it may have received more of the log */
  HB_WAIT_HYSTERESIS = 6	/* no other node is heard, but not for long enough */
};

#define HB_VERDICT_VERSION                      (1)
#define HB_VERDICT_HOST_NAME_SIZE               (256)	/* on the wire */
/* the body of SERVER_HA_VERDICT: see hb_pack_ha_verdict () */
#define HB_VERDICT_FIXED_SIZE                   (3 * 8 + 3 * 4 + HB_VERDICT_HOST_NAME_SIZE + 2 * 4 \
                                                 + HB_VERDICT_MAX_ENDED * (8 + 3 * 4) + 4)
#define HB_VERDICT_NODE_SIZE                    (HB_VERDICT_HOST_NAME_SIZE + 3 * 4)
#define HB_VERDICT_MAX_BODY_SIZE                (HB_VERDICT_FIXED_SIZE + HB_VERDICT_MAX_NODES * HB_VERDICT_NODE_SIZE)
#define HB_VERDICT_MAX_NODES                    (16)
#define HB_VERDICT_MAX_ENDED                    (4)

/* flags of a verdict */
#define HB_VERDICT_VALID_PROMOTION              (0x1)	/* this node is master by the promotion of the epoch */
#define HB_VERDICT_OTHER_MASTER_HEARD           (0x2)	/* another node was heard as master after the promotion */

/* flags of a node in a verdict */
#define HB_VERDICT_NODE_GONE                    (0x1)	/* not heard for the gone time since this node became master */
#define HB_VERDICT_NODE_SOURCE_LOST             (0x2)	/* its log that was not received can be dropped */
#define HB_VERDICT_NODE_NEVER_HEARD             (0x4)
#define HB_VERDICT_NODE_IS_REPLICA              (0x8)

typedef struct hb_epoch HB_EPOCH;
struct hb_epoch
{
  INT64 start;			/* when this cub_master first promoted this node, in msecs of the wall clock */
  int seq;			/* the promotion number in the cub_master */
};

typedef struct hb_ha_verdict_ended HB_HA_VERDICT_ENDED;
struct hb_ha_verdict_ended
{
  HB_EPOCH epoch;
  int reason;			/* HB_PROMOTION_END */
  int flags;			/* HB_VERDICT_OTHER_MASTER_HEARD */
};

typedef struct hb_ha_verdict_node HB_HA_VERDICT_NODE;
struct hb_ha_verdict_node
{
  char host_name[CUB_MAXHOSTNAMELEN];
  int state;			/* HB_NODE_STATE */
  int flags;			/* HB_VERDICT_NODE_* */
  int wait_reason;		/* HB_WAIT_REASON */
};

typedef struct hb_ha_verdict HB_HA_VERDICT;
struct hb_ha_verdict
{
  INT64 computed_at;		/* when it was computed, in msecs of CLOCK_MONOTONIC */
  INT64 stale_after;		/* msecs after computed_at it is not to be used */
  HB_EPOCH epoch;		/* the promotion in progress, or zeros */
  int local_state;		/* HB_NODE_STATE of this node */
  int flags;			/* HB_VERDICT_* */
  char old_master[CUB_MAXHOSTNAMELEN];	/* the master this node took over from, or empty */
  int departure;		/* HB_DEPARTURE of old_master */
  int num_ended;
  HB_HA_VERDICT_ENDED ended[HB_VERDICT_MAX_ENDED];	/* the latest promotions that ended, the latest first */
  int num_nodes;
  HB_HA_VERDICT_NODE nodes[HB_VERDICT_MAX_NODES];	/* the other nodes */
};

/*
 * heartbeat cluster message header and body
 */

/* heartbeat net header */
typedef struct hbp_header HBP_HEADER;
struct hbp_header
{
  unsigned char type;
#if defined(HPUX) || defined(_AIX) || defined(sparc)
  char r:1;			/* is request? */
  char reserved:7;
#else
  char reserved:7;
  char r:1;			/* is request? */
#endif
  unsigned short len;
  unsigned int seq;
  char group_id[HB_MAX_GROUP_ID_LEN];
  char orig_host_name[CUB_MAXHOSTNAMELEN];
  char dest_host_name[CUB_MAXHOSTNAMELEN];
};


/*
 * heartbeat resource message body
 */

/* process register */
typedef struct hbp_proc_register HBP_PROC_REGISTER;
struct hbp_proc_register
{
  int pid;
  int type;
  char exec_path[HB_MAX_SZ_PROC_EXEC_PATH];
  char args[HB_MAX_SZ_PROC_ARGS];
};


/*
 * externs
 */
extern const char *hb_process_type_string (int ptype);
extern void hb_set_exec_path (char *exec_path);
extern void hb_set_argv (char **argv);
extern HBP_PROC_REGISTER *hb_make_set_hbp_register (int type);
extern int css_send_heartbeat_request (CSS_CONN_ENTRY * conn, int command);
extern int css_send_heartbeat_data (CSS_CONN_ENTRY * conn, const char *data, int size);
extern int css_receive_heartbeat_request (CSS_CONN_ENTRY * conn, int *command);
extern int css_receive_heartbeat_data (CSS_CONN_ENTRY * conn, char *data, int size);
extern int hb_register_to_master (CSS_CONN_ENTRY * conn, int type);
#if defined (CS_MODE)
extern int hb_deregister_from_master (void);
extern int hb_process_init (const char *server_name, const char *log_path, HB_PROC_TYPE type);
extern void hb_process_term (void);
#endif
extern const char *hb_node_state_string (HB_NODE_STATE_TYPE nstate);
extern INT64 hb_monotonic_msecs (void);
extern int hb_pack_ha_verdict (const HB_HA_VERDICT * verdict, char *buffer, int buffer_size);
extern int hb_unpack_ha_verdict (const char *buffer, int size, HB_HA_VERDICT * verdict);
#if defined (CS_MODE)
extern bool hb_get_ha_verdict (HB_HA_VERDICT * verdict);
extern const HB_HA_VERDICT_NODE *hb_find_ha_verdict_node (const HB_HA_VERDICT * verdict, const char *host_name);
#endif
extern const char *hb_wait_reason_string (int wait_reason);
extern const char *hb_departure_string (int departure);

extern bool hb_Proc_shutdown;

#endif /* _HEARTBEAT_H_ */
