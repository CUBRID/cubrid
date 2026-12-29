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
 * cas_protocol.h -
 *
 * CAUTION!
 *
 * In case of common,  
 * cci repository source (src/cci/broker_cas_protocol.h) must be updated,
 * becuase CCI source and Engine source have been separated.
 */

#ifndef _CAS_PROTOCOL_H_
#define _CAS_PROTOCOL_H_

#ifdef __cplusplus
extern "C"
{
#endif

#ident "$Id$"

#define SRV_CON_CLIENT_INFO_SIZE	10
#define SRV_CON_CLIENT_MAGIC_LEN	5
#define SRV_CON_CLIENT_MAGIC_STR	"CUBRK"
#define SRV_CON_CLIENT_MAGIC_STR_SSL    "CUBRS"
#define SRV_CON_MSG_IDX_CLIENT_TYPE	5

#define IS_SSL_CLIENT(driver_info) \
        (strncmp (driver_info, SRV_CON_CLIENT_MAGIC_STR_SSL, SRV_CON_CLIENT_MAGIC_LEN) == 0)

/* 8th and 9th-byte (index 7 and 8) are reserved for backward compatibility.
 * 8.4.0 patch 1 or earlier versions hold minor and patch version on them.
 */
#define SRV_CON_MSG_IDX_PROTO_VERSION   6
#define SRV_CON_MSG_IDX_FUNCTION_FLAG   7
#define SRV_CON_MSG_IDX_RESERVED2       8
/* interactive thin csql asks the server to flag a password-promptable ER_AU_REJECT_LOGIN */
#define CSQL_CONNECT_PROMPT_PASSWORD    1
/* a thin command tool that ran as DBA without a password asks the server to take its OS user for the login */
#define UTIL_CONNECT_TRUST_OS_USER      2
/* the url of the thin csql's connection; an empty driver version and the name of its host stand behind it */
#define CSQL_CONNECT_URL                "thin_csql"
/* the url of a thin command tool's connection is this prefix and the utility's name */
#define UTIL_CONNECT_URL_PREFIX         "thin_util:"
#define CDC_CONNECT_URL_PREFIX          "cdc:"	/* the session of the CDC API (CAS_CSQL_SUB_CDC) */
/* For backward compatibility */
#define SRV_CON_MSG_IDX_MAJOR_VER	(SRV_CON_MSG_IDX_PROTO_VERSION)
#define SRV_CON_MSG_IDX_MINOR_VER	(SRV_CON_MSG_IDX_FUNCTION_FLAG)
#define SRV_CON_MSG_IDX_PATCH_VER	(SRV_CON_MSG_IDX_RESERVED2)

#define SRV_CON_DBNAME_SIZE		32
#define SRV_CON_DBUSER_SIZE		32
#define SRV_CON_DBPASSWD_SIZE		32
#define SRV_CON_URL_SIZE                512
#define SRV_CON_DBSESS_ID_SIZE		20
#define SRV_CON_VER_STR_MAX_SIZE        20

#define SRV_CON_DB_INFO_SIZE \
        (SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE + \
         SRV_CON_URL_SIZE + SRV_CON_DBSESS_ID_SIZE)
#define SRV_CON_DB_INFO_SIZE_PRIOR_8_4_0 \
        (SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE + \
         SRV_CON_URL_SIZE)
#define SRV_CON_DB_INFO_SIZE_PRIOR_8_2_0 \
        (SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE)

  typedef enum
  {
    CAS_CLIENT_TYPE_MIN = 0,
    CAS_CLIENT_NONE = 0,
    CAS_CLIENT_CCI = 1,
    CAS_CLIENT_ODBC = 2,
    CAS_CLIENT_JDBC = 3,
    CAS_CLIENT_PHP = 4,
    CAS_CLIENT_OLEDB = 5,
    CAS_CLIENT_SERVER_SIDE_JDBC = 6,
    CAS_CLIENT_GATEWAY = 7,
    CAS_CLIENT_TYPE_MAX = 7
  } CAS_CLIENT_TYPE;

  typedef enum
  {
    CAS_INFO_STATUS_INACTIVE = 0,
    CAS_INFO_STATUS_ACTIVE = 1
  } CAS_INFO_STATUS_TYPE;

  typedef enum
  {
    CAS_INFO_STATUS = 0,
    CAS_INFO_RESERVED_1 = 1,
    CAS_INFO_RESERVED_2 = 2,
    CAS_INFO_ADDITIONAL_FLAG = 3
  } CAS_INFO_TYPE;

  typedef enum
  {
    CAS_CHANGE_MODE_UNKNOWN = 0,
    CAS_CHANGE_MODE_AUTO = 1,
    CAS_CHANGE_MODE_KEEP = 2,
    CAS_CHANGE_MODE_DEFAULT = CAS_CHANGE_MODE_AUTO
  } CAS_CHANGE_MODE;

  typedef int T_BROKER_VERSION;



#define CAS_INFO_FLAG_MASK_AUTOCOMMIT		0x01
#define CAS_INFO_FLAG_MASK_FORCE_OUT_TRAN       0x02
#define CAS_INFO_FLAG_MASK_NEW_SESSION_ID       0x04
/* A stream session is open on this connection, so the statement that opened it
 * is not finished and its auto-commit is owed to END. A driver that commits
 * from its own side reads this and holds that commit back; the CAS pays it.
 *
 * Only a PROTOCOL_V13 client may read it: an earlier server leaves every bit
 * above the three older masks at 1. */
#define CAS_INFO_FLAG_MASK_STREAM_OPEN          0x08
/* Bits no server sets yet, 0 in every reply, so a bit a later release defines reads 0 from this one. */
#define CAS_INFO_FLAG_MASK_RESERVED             0xF0

/* The flags byte of the stream requests and replies, required on INIT, READ_OPEN and READ: only it carries the
 * auto-commit mode the driver keeps on its own side. A bit not listed for a request is refused with CAS_ER_ARGS. */
#define CAS_STREAM_FLAG_FINAL			0x01	/* INIT, SEND_DATA: end the stream with this chunk */
#define CAS_STREAM_FLAG_RELEASE_AT_EOF		0x01	/* READ_OPEN, READ: release the handle at eof */
#define CAS_STREAM_FLAG_AUTO_COMMIT		0x02	/* INIT, READ_OPEN, READ: the connection runs in auto-commit */
#define CAS_STREAM_FLAG_EOF			0x01	/* READ_OPEN, READ reply */
#define CAS_STREAM_FLAG_RELEASED		0x02	/* READ_OPEN, READ reply: the handle is gone */

/* tokens one UPLOAD_RELEASE or UPLOAD_HOLD may carry; a driver releases more in several requests */
#define CAS_STREAM_UPLOAD_RELEASE_MAX		1024

#define CAS_INFO_SIZE			(4)
#define CAS_INFO_RESERVED_DEFAULT	(-1)
/* The flags byte every reply starts from: the three older masks at 1, as every earlier server left them, the rest 0 */
#define CAS_INFO_ADDITIONAL_FLAG_DEFAULT \
  ((char) (CAS_INFO_RESERVED_DEFAULT & ~(CAS_INFO_FLAG_MASK_STREAM_OPEN | CAS_INFO_FLAG_MASK_RESERVED)))

#define MAX_HA_DBINFO_LENGTH    (SRV_CON_DBNAME_SIZE + MAX_CONN_INFO_LENGTH)

#define MSG_HEADER_INFO_SIZE        CAS_INFO_SIZE
#define MSG_HEADER_MSG_SIZE         ((int) sizeof(int))
#define MSG_HEADER_SIZE             (MSG_HEADER_INFO_SIZE +  MSG_HEADER_MSG_SIZE)

#define BROKER_INFO_SIZE			8
#define BROKER_RENEWED_ERROR_CODE		0x80
#define BROKER_SUPPORT_HOLDABLE_RESULT          0x40
/* Do not remove or rename BROKER_RECONNECT_WHEN_SERVER_DOWN */
#define BROKER_RECONNECT_WHEN_SERVER_DOWN       0x20
/* Client announces that a SESSION_ID_SIZE-byte session id is appended after the standard
 * 10-byte query-cancel header (QC/X1 only), so the broker can
 * verify the cancel request against the CAS-issued session id in addition to source IP/port.
 * For "X1" this bit is carried in the function-flag byte (cas_req_header[3]); for "QC" it is
 * carried in the first reserved byte (cas_req_header[8]).
 * NOTE: cci repository's mirrored copy (src/cci/broker_cas_protocol.h) must define the same
 * bit once the CCI driver adds support for sending the session id.
 * NOTE: this bit is set by the sender of the cancel request itself, i.e. on the unauthenticated,
 * out-of-band connection being cancelled, not on the session being targeted; a forged cancel
 * request can simply omit it. It only controls wire framing (whether the extra 4 bytes are read).
 * Whether the session id is actually REQUIRED is decided separately in broker.c from the target
 * session's own PROTOCOL_V13-or-later clt_version, which was recorded from that session's real,
 * authenticated connect handshake and so cannot be forged by an unrelated cancel request. */
#define BROKER_SUPPORT_SESSION_CANCEL           0x10
/* An SSL driver that names its database before TLS sets this bit in its connect header's function flags.  A broker
 * that routes SSL connections by database answers the header with SRV_CON_SSL_DBNAME_REQUEST and reads
 * SRV_CON_DBNAME_SIZE cleartext bytes, the name; one that does not ignores the bit and acks with 0, and the driver
 * starts TLS at once. */
#define BROKER_SSL_DBNAME_BEFORE_TLS            0x08
/* Replies to such a header where the ack is read: neither a port (at most 65535) nor an error (negative) */
#define SRV_CON_SSL_DBNAME_REQUEST              0x10000
/* after the name: a connect reply carrying an error follows in cleartext, as a cleartext driver gets it */
#define SRV_CON_SSL_ERROR_FOLLOWS               0x10001

/* For backward compatibility */
#define BROKER_INFO_MAJOR_VERSION               (BROKER_INFO_PROTO_VERSION)
#define BROKER_INFO_MINOR_VERSION               (BROKER_INFO_FUNCTION_FLAG)
#define BROKER_INFO_PATCH_VERSION               (BROKER_INFO_SYSTEM_PARAM)
#define BROKER_INFO_RESERVED                    (BROKER_INFO_RESERVED3)

#define CAS_PID_SIZE                            4
#define SESSION_ID_SIZE                         4
#define DRIVER_SESSION_SIZE			SRV_CON_DBSESS_ID_SIZE
#define CAS_CONNECTION_REPLY_SIZE_PRIOR_PROTOCOL_V3               (CAS_PID_SIZE + BROKER_INFO_SIZE + SESSION_ID_SIZE)
#define CAS_CONNECTION_REPLY_SIZE_V3               (CAS_PID_SIZE + BROKER_INFO_SIZE + DRIVER_SESSION_SIZE)
#define CAS_CONNECTION_REPLY_SIZE_V4               (CAS_PID_SIZE + CAS_PID_SIZE + BROKER_INFO_SIZE + DRIVER_SESSION_SIZE)
#define CAS_CONNECTION_REPLY_SIZE               CAS_CONNECTION_REPLY_SIZE_V4

#define CAS_KEEP_CONNECTION_ON                  1

#define CAS_GET_QUERY_INFO_PLAN			1

/* CAS_FC_CSQL_REQUEST sub-commands (arg0) */
#define CAS_CSQL_SUB_EXECUTE                    1
#define CAS_CSQL_SUB_SESSION_CMD                2
#define CAS_CSQL_SUB_TRAN                       3	/* silent commit/abort: exit paths print nothing */
#define CAS_CSQL_SUB_INIT_PARAMETERS            4	/* first request only: client compiler configuration */
#define CAS_CSQL_SUB_USER_NAME                  5	/* session user for the \u prompt */
#define CAS_CSQL_SUB_DB_CODESET                 6	/* database codeset for the multibyte prompt check */
#define CAS_CSQL_SUB_UTILITY                    7	/* a thin command tool's request: name, 8 ints, 3 strings */
#define CAS_CSQL_UTILITY_INT_ARGS               8
#define CAS_CSQL_UTILITY_STR_ARGS               3
/* The log receiver of an HA peer (client type LOG_COPIER) asks for log pages: one argument, its first page request
 * (CAS_CSQL_LOGWR_REQUEST_SIZE bytes: the first page id as 8 bytes, the mode, the receiver's last error). The
 * session's socket then carries the exchange itself: the server sends { GET_NEXT_LOG_PAGES, size } and the pages or
 * { END_CALLBACK, error }, the receiver answers every batch of pages with its next page request. The connection
 * ends with the exchange. */
#define CAS_CSQL_SUB_LOGWR                      8
#define CAS_CSQL_LOGWR_REQUEST_SIZE             16
/* A request of the CDC API (cubrid_log_*, libcubridcdc) on its own session (client type DEFAULT, url prefix
 * CDC_CONNECT_URL_PREFIX): the operation, then its request as the API packs it (object_representation). The reply's
 * one CAS_CSQL_CHUNK_CDC chunk is the server's packed answer. A session that no longer owns the server's CDC session
 * gets no reply: it ends, and its client reads a lost connection. */
#define CAS_CSQL_SUB_CDC                        9
#define CAS_CSQL_CDC_START_SESSION              1
#define CAS_CSQL_CDC_FIND_LSA                   2
#define CAS_CSQL_CDC_GET_LOGINFO_METADATA       3
#define CAS_CSQL_CDC_GET_LOGINFO                4
#define CAS_CSQL_CDC_END_SESSION                5
/* CAS_FC_CSQL_REQUEST reply chunk tags: ordered stdout/stderr interleaving */
#define CAS_CSQL_CHUNK_END                      0
#define CAS_CSQL_CHUNK_OUT                      1
#define CAS_CSQL_CHUNK_ERR                      2
#define CAS_CSQL_CHUNK_LOG                      3	/* packed error record, not console text */
#define CAS_CSQL_CHUNK_STDOUT                   4	/* client stdout, independent of -o */
#define CAS_CSQL_CHUNK_USER                     5	/* session user name for the \u prompt */
#define CAS_CSQL_CHUNK_CODESET                  6	/* database INTL_CODESET in decimal */
#define CAS_CSQL_CHUNK_MORE                     7	/* ends a partial reply: another frame follows */
#define CAS_CSQL_CHUNK_FLUSH                    8	/* empty: client flushes its stdout here */
#define CAS_CSQL_CHUNK_UTIL_LOG                 9	/* a thin command tool's utility log text */
/* The server asks the thin command tool in the middle of a request: 4 ints (the kind, a
 * FILEIO_REMOTE_PROMPT_TYPE or CAS_CSQL_PROMPT_KEY, the range's low and high, the value that asks again) and 3
 * terminated strings (the prompt, the prompt after a wrong answer, the second prompt). The frame ends there
 * (CAS_CSQL_CHUNK_MORE) and the tool sends one frame back: a status int, then the answer. */
#define CAS_CSQL_CHUNK_PROMPT                   10
#define CAS_CSQL_PROMPT_KEY                     (-1)	/* one key, read without waiting for the line's end */
#define CAS_CSQL_PROMPT_ANSWER_MAX              2048
/* A file operation of a loaddb or unloaddb whose session came through cub_master: the files are its tool's
 * host's, so the tool does the operation and answers as it answers a prompt (a status int: the result or a negative
 * errno; then the data). The chunk: the operation, a handle, two arguments, an offset of 8 bytes, then a path or
 * the bytes to write. Only the tool's own command line names the files it works on. */
#define CAS_CSQL_CHUNK_FILE                     11
#define CAS_CSQL_FILE_OPEN                      1	/* a CAS_CSQL_FILE_O_* set, a mode; answers a handle, the size */
#define CAS_CSQL_FILE_READ                      2	/* a handle, a length, the offset */
#define CAS_CSQL_FILE_WRITE                     3	/* a handle, 1 to write at the offset; else at the end */
#define CAS_CSQL_FILE_CLOSE                     4
#define CAS_CSQL_FILE_REMOVE                    5
#define CAS_CSQL_FILE_ACCESS                    6	/* the mode of access (), or CAS_CSQL_FILE_A_REGULAR */
#define CAS_CSQL_FILE_CREATE_CHECK              7	/* create the name and remove it: unloaddb's hash file */
/* Ends the last reply of a request whose connection the server gave up (its tool did not answer a file operation
 * in time, or its transaction was killed): the session is closed after this frame. The tool shows what the frame
 * carries and ends as a client that lost its server. Empty. */
#define CAS_CSQL_CHUNK_LOST                     12
#define CAS_CSQL_CHUNK_CDC                      13	/* the packed answer of a CAS_CSQL_SUB_CDC request */
#define CAS_CSQL_FILE_A_REGULAR                 0x100	/* is it a regular file */
#define CAS_CSQL_FILE_O_WRITE                   1
#define CAS_CSQL_FILE_O_READ                    2
#define CAS_CSQL_FILE_O_APPEND                  4	/* else a file opened for writing is truncated */
#define CAS_CSQL_FILE_HEAD_SIZE                 24
#define CAS_CSQL_FILE_IO_MAX                    (1024 * 1024)

/* CAS_FC_CSQL_REQUEST request flag bits (thin csql <-> server) */
#define CAS_CSQL_FLAG_AUTO_COMMIT        0x00000001
#define CAS_CSQL_FLAG_CONTINUE_ON_ERROR  0x00000002
#define CAS_CSQL_FLAG_PLAIN_OUTPUT       0x00000004
#define CAS_CSQL_FLAG_SKIP_COLUMN_NAMES  0x00000008
#define CAS_CSQL_FLAG_LINE_OUTPUT        0x00000010
#define CAS_CSQL_FLAG_QUERY_OUTPUT       0x00000020
#define CAS_CSQL_FLAG_LOADDB_OUTPUT      0x00000040
#define CAS_CSQL_FLAG_ECHO               0x00000080
#define CAS_CSQL_FLAG_TIME_ON            0x00000100
#define CAS_CSQL_FLAG_QUERY_TRACE        0x00000200
#define CAS_CSQL_FLAG_SYSADM             0x00000400
#define CAS_CSQL_FLAG_WRITE_ON_STANDBY   0x00000800
#define CAS_CSQL_FLAG_MIDXKEY_PRINT      0x00001000
#define CAS_CSQL_FLAG_PL_SERVER_OUTPUT   0x00002000
#define CAS_CSQL_FLAG_TRIGGER_ACTION     0x00004000
#define CAS_CSQL_FLAG_SINGLE_LINE        0x00008000
#define CAS_CSQL_FLAG_READ_ONLY          0x00010000
#define CAS_CSQL_FLAG_INTERACTIVE        0x00020000

#define CAS_STATEMENT_POOLING_OFF		0
#define CAS_STATEMENT_POOLING_ON		1

#define CCI_PCONNECT_OFF                        0
#define CCI_PCONNECT_ON                         1

/* BITMASK for System Parameter */
#define MASK_ORACLE_COMPAT_NUMBER_BEHAVIOR      0x01	// oracle_compat_number_behavior

#define CAS_REQ_HEADER_JDBC	"JDBC"
#define CAS_REQ_HEADER_ODBC	"ODBC"
#define CAS_REQ_HEADER_PHP	"PHP"
#define CAS_REQ_HEADER_OLEDB	"OLEDB"
#define CAS_REQ_HEADER_CCI	"CCI"

#define SHARD_ID_INVALID 		(-1)
#define SHARD_ID_UNSUPPORTED	(-2)

/* db_name used by client's broker health checker */
#define HEALTH_CHECK_DUMMY_DB "___health_check_dummy_db___"

  enum t_cas_func_code
  {
    CAS_FC_END_TRAN = 1,
    CAS_FC_PREPARE = 2,
    CAS_FC_EXECUTE = 3,
    CAS_FC_GET_DB_PARAMETER = 4,
    CAS_FC_SET_DB_PARAMETER = 5,
    CAS_FC_CLOSE_REQ_HANDLE = 6,
    CAS_FC_CURSOR = 7,
    CAS_FC_FETCH = 8,
    CAS_FC_SCHEMA_INFO = 9,
    CAS_FC_OID_GET = 10,
    CAS_FC_OID_PUT = 11,
    CAS_FC_DEPRECATED1 = 12,
    CAS_FC_DEPRECATED2 = 13,
    CAS_FC_DEPRECATED3 = 14,
    CAS_FC_GET_DB_VERSION = 15,
    CAS_FC_GET_CLASS_NUM_OBJS = 16,
    CAS_FC_OID_CMD = 17,
    CAS_FC_COLLECTION = 18,
    CAS_FC_NEXT_RESULT = 19,
    CAS_FC_EXECUTE_BATCH = 20,
    CAS_FC_EXECUTE_ARRAY = 21,
    CAS_FC_CURSOR_UPDATE = 22,
    CAS_FC_GET_ATTR_TYPE_STR = 23,
    CAS_FC_GET_QUERY_INFO = 24,
    CAS_FC_DEPRECATED4 = 25,
    CAS_FC_SAVEPOINT = 26,
    CAS_FC_PARAMETER_INFO = 27,
    CAS_FC_XA_PREPARE = 28,
    CAS_FC_XA_RECOVER = 29,
    CAS_FC_XA_END_TRAN = 30,
    CAS_FC_CON_CLOSE = 31,
    CAS_FC_CHECK_CAS = 32,
    CAS_FC_MAKE_OUT_RS = 33,
    CAS_FC_GET_GENERATED_KEYS = 34,
    CAS_FC_LOBFILE_NEW = 35,
    CAS_FC_LOBFILE_WRITE = 36,
    CAS_FC_LOBFILE_READ = 37,
    CAS_FC_END_SESSION = 38,
    CAS_FC_GET_ROW_COUNT = 39,
    CAS_FC_GET_LAST_INSERT_ID = 40,
    CAS_FC_PREPARE_AND_EXECUTE = 41,
    CAS_FC_CURSOR_CLOSE = 42,
    CAS_FC_GET_SHARD_INFO = 43,
    CAS_FC_CAS_CHANGE_MODE = 44,
    /* PROTOCOL_V13 names the whole family, 45-53; a driver checks it once before sending any of them */
    CAS_FC_STREAM_SEND_DATA = 45,
    CAS_FC_STREAM_END = 46,
    /* Open and give up. INIT is for a consumer whose client half is the driver
     * itself; a stream opened by a statement needs none. ABORT also ends a
     * statement-opened stream when its source fails on the client, a failure the
     * server cannot see; the CAS pays the deferred auto-commit as a rollback. */
    CAS_FC_STREAM_INIT = 47,
    CAS_FC_STREAM_ABORT = 48,
    /* Server->client: a download is a handle the client reads until eof and then releases. A commit ends it, but an
     * auto-commit that only closes something (a fetch's end, GET_DB_VERSION) waits for the last release. */
    CAS_FC_STREAM_READ_OPEN = 49,
    CAS_FC_STREAM_READ = 50,
    CAS_FC_STREAM_RELEASE = 51,
    /* Drop uploads the driver discarded before an execute bound them; one an open statement binds stays. */
    CAS_FC_STREAM_UPLOAD_RELEASE = 52,
    /* The statement handle holds these uploads before it executes, so closing another statement keeps them. */
    CAS_FC_STREAM_UPLOAD_HOLD = 53,
    /* The content of small LOB values named by their locators, with no stream.  Not one of the family above: a driver
     * reads with STREAM_READ_OPEN from a server that answers CAS_ER_NOT_IMPLEMENTED. */
    CAS_FC_INTERNAL_LOB_READ = 54,
    CAS_FC_CSQL_REQUEST = 55,	/* thin csql: server-rendered text execute/session-command */

    /* Whenever you want to introduce a new function code, you must add a corresponding function entry to
     * server_fn_table of both CUBRID and (MySQL, Oracle). */
    CAS_FC_MAX,

    /* A code from CAS_FC_MAX below this one is answered with CAS_ER_NOT_IMPLEMENTED, and the connection stays, so a
     * driver may try a code a later release adds. One at or above it closes the connection, as a corrupt request does. */
    CAS_FC_PROBE_MAX = 64,

    /* function code list of protocol version V2 - 9.0.0.xxxx */
    CAS_FC_CURSOR_CLOSE_FOR_PROTO_V2 = 41,
    CAS_FC_PREPARE_AND_EXECUTE_FOR_PROTO_V2 = 42
  };
  typedef enum t_cas_func_code T_CAS_FUNC_CODE;

/* Leading byte of every BLOB/CLOB column sent to a PROTOCOL_V13 driver.  It says whether the payload is a
 * reference to stored content (read with CAS_FC_STREAM_READ_*) or the content itself; the column type alone
 * cannot distinguish them, because a scalar function result (CHAR_TO_CLOB('x')) is a LOB value with no storage
 * behind it. */
#define INTERNAL_LOB_WIRE_INLINE ((char) 0)
#define INTERNAL_LOB_WIRE_REF    ((char) 1)

  enum t_cas_protocol
  {
    PROTOCOL_V0 = 0,		/* old protocol */
    PROTOCOL_V1 = 1,		/* query_timeout and query_cancel */
    PROTOCOL_V2 = 2,		/* send columns meta-data with the result for executing */
    PROTOCOL_V3 = 3,		/* session information extend with server session key */
    PROTOCOL_V4 = 4,		/* send as_index to driver */
    PROTOCOL_V5 = 5,		/* shard feature, fetch end flag */
    PROTOCOL_V6 = 6,		/* cci/cas4m support unsigned integer type */
    PROTOCOL_V7 = 7,		/* timezone types, to pin xasl entry for retry */
    PROTOCOL_V8 = 8,		/* JSON type */
    PROTOCOL_V9 = 9,		/* cas health check: get function status */
    PROTOCOL_V10 = 10,		/* Secure Broker/CAS using SSL */
    PROTOCOL_V11 = 11,		/* make out resultset */
    PROTOCOL_V12 = 12,		/* Remove trailing zeros from double and float types */
    PROTOCOL_V13 = 13,		/* CAS-issued session id required (not just optionally checked) for
				 * QC/X1 query cancel; byte-stream transport (CAS_FC_STREAM_*, 45-53) and a
				 * BLOB/CLOB column led by INTERNAL_LOB_WIRE_REF / _INLINE;
				 * schema info: attribute IS_INVISIBLE, EXT_DOMAIN, CODESET columns;
				 * CURSOR_CLOSE accepts multiple srv_h_id values. */
    CURRENT_PROTOCOL = PROTOCOL_V13
  };
  typedef enum t_cas_protocol T_CAS_PROTOCOL;

/* A driver below PROTOCOL_V13 cannot read this server's BLOB/CLOB columns, so its connection is refused with
 * CAS_ER_VERSION and this message (DBMS_ERROR_INDICATOR, so an old driver shows it). %s: the driver's version. */
#define CAS_OLD_DRIVER_ERR_MSG_FMT \
  "The driver (%s) is too old for this server. Use a driver that supports PROTOCOL_V13 or later."

  enum t_broker_info_pos
  {
    BROKER_INFO_DBMS_TYPE = 0,
    BROKER_INFO_KEEP_CONNECTION,
    BROKER_INFO_STATEMENT_POOLING,
    BROKER_INFO_CCI_PCONNECT,
    BROKER_INFO_PROTO_VERSION,
    BROKER_INFO_FUNCTION_FLAG,
    BROKER_INFO_SYSTEM_PARAM,
    BROKER_INFO_RESERVED3
  };
  typedef enum t_broker_info_pos T_BROKER_INFO_POS;

  enum t_driver_info_pos
  {
    DRIVER_INFO_MAGIC1 = 0,
    DRIVER_INFO_MAGIC2,
    DRIVER_INFO_MAGIC3,
    DRIVER_INFO_MAGIC4,
    DRIVER_INFO_MAGIC5,
    DRIVER_INFO_CLIENT_TYPE,
    DRIVER_INFO_PROTOCOL_VERSION,
    DRIVER_INFO_FUNCTION_FLAG,
    DRIVER_INFO_RESERVED,
  };
  typedef enum t_driver_info_pos T_DRIVER_INFO_POS;

  enum t_dbms_type
  {
    CAS_DBMS_NONE = 0,
    CAS_DBMS_CUBRID = 1,
    CAS_DBMS_MYSQL = 2,
    CAS_DBMS_ORACLE = 3,
    CAS_PROXY_DBMS_CUBRID = 4,
    CAS_PROXY_DBMS_MYSQL = 5,
    CAS_PROXY_DBMS_ORACLE = 6,
    CAS_CGW_DBMS_ORACLE = 7,
    CAS_CGW_DBMS_MYSQL = 8,
    CAS_CGW_DBMS_MARIADB = 9
  };
  typedef enum t_dbms_type T_DBMS_TYPE;
#define IS_CONNECTED_TO_PROXY(type) \
	((type) == CAS_PROXY_DBMS_CUBRID \
	|| (type) == CAS_PROXY_DBMS_MYSQL \
	|| (type) == CAS_PROXY_DBMS_ORACLE)

#define IS_VALID_CAS_FC(fc) \
	(fc >= CAS_FC_END_TRAN && fc < CAS_FC_MAX)

/* Current protocol version */
#define CAS_PROTOCOL_VERSION    ((unsigned char)(CURRENT_PROTOCOL))

/* Indicates version variable holds CAS protocol version. */
#define CAS_PROTO_INDICATOR     (0x40)

/* Make a version to be used in CAS. */
#define CAS_PROTO_MAKE_VER(VER)         \
        ((T_BROKER_VERSION) (CAS_PROTO_INDICATOR << 24 | (VER)))
#define CAS_PROTO_CURRENT_VER           \
        ((T_BROKER_VERSION) CAS_PROTO_MAKE_VER(CURRENT_PROTOCOL))

#define DOES_CLIENT_MATCH_THE_PROTOCOL(CLIENT, MATCH) ((CLIENT) == CAS_PROTO_MAKE_VER((MATCH)))
#define DOES_CLIENT_UNDERSTAND_THE_PROTOCOL(CLIENT, REQUIRE) ((CLIENT) >= CAS_PROTO_MAKE_VER((REQUIRE)))

/* Pack/unpack CAS protocol version to/from network. */
#define CAS_PROTO_VER_MASK      (0x3F)
#define CAS_PROTO_PACK_NET_VER(VER)         \
        (char)((char)CAS_PROTO_INDICATOR | (char)(VER))
#define CAS_PROTO_UNPACK_NET_VER(VER)       \
        (CAS_PROTO_MAKE_VER(CAS_PROTO_VER_MASK & (char)(VER)))
#define CAS_PROTO_PACK_CURRENT_NET_VER      \
        CAS_PROTO_PACK_NET_VER(CURRENT_PROTOCOL)

#define CAS_CONV_ERROR_TO_OLD(V) (V + 9000)
#define CAS_CONV_ERROR_TO_NEW(V) (V - 9000)

#define CAS_MAKE_VER(MAJOR, MINOR, PATCH)       \
	((T_BROKER_VERSION) (((MAJOR) << 16) | ((MINOR) << 8) | (PATCH)))

#define CAS_MAKE_PROTO_VER(DRIVER_INFO) \
    (((DRIVER_INFO)[SRV_CON_MSG_IDX_PROTO_VERSION]) & CAS_PROTO_INDICATOR) ? \
        CAS_PROTO_UNPACK_NET_VER ((DRIVER_INFO)[SRV_CON_MSG_IDX_PROTO_VERSION]) : \
        CAS_MAKE_VER ((DRIVER_INFO)[SRV_CON_MSG_IDX_MAJOR_VER], \
                      (DRIVER_INFO)[SRV_CON_MSG_IDX_MINOR_VER], \
                      (DRIVER_INFO)[SRV_CON_MSG_IDX_PATCH_VER])

#define CAS_TYPE_FIRST_BYTE_PROTOCOL_MASK 0x80

/* For backward compatibility */
#define CAS_VER_TO_MAJOR(VER)    ((int) (((VER) >> 16) & 0xFF))
#define CAS_VER_TO_MINOR(VER)    ((int) (((VER) >> 8) & 0xFF))
#define CAS_VER_TO_PATCH(VER)    ((int) ((VER) & 0xFF))
#define CAS_PROTO_TO_VER_STR(MSG_P, VER)			\
	do {							\
            switch (VER)					\
              {							\
            case PROTOCOL_V1:					\
                *((char **) (MSG_P)) = (char *) "8.4.1";	\
                break;						\
            case PROTOCOL_V2:					\
                *((char **) (MSG_P)) = (char *) "9.0.0";	\
                break;						\
            case PROTOCOL_V3:					\
                *((char **) (MSG_P)) = (char *) "8.4.3";	\
                break;						\
            case PROTOCOL_V4:					\
                *((char **) (MSG_P)) = (char *) "9.1.0";	\
                break;						\
            default:						\
                *((char **) (MSG_P)) = (char *) "";		\
                break;						\
              }							\
              } while (0)

  extern const char *cas_bi_get_broker_info (void);
  extern char cas_bi_get_dbms_type (void);
  extern void cas_bi_set_dbms_type (const char dbms_type);
  extern void cas_bi_set_keep_connection (const char keep_connection);
  extern char cas_bi_get_keep_connection (void);
  extern void cas_bi_set_statement_pooling (const char statement_pooling);
  extern char cas_bi_get_statement_pooling (void);
  extern void cas_bi_set_cci_pconnect (const char cci_pconnect);
  extern char cas_bi_get_cci_pconnect (void);
  extern void cas_bi_set_oracle_compat_number_behavior (char oracle_compat_number_behavior);
  extern void cas_bi_set_protocol_version (const char protocol_version);
  extern char cas_bi_get_protocol_version (void);
  extern void cas_bi_set_renewed_error_code (const bool renewed_error_code);
  extern bool cas_bi_get_renewed_error_code (void);
  extern bool cas_di_understand_renewed_error_code (const char *driver_info);
  extern void cas_bi_make_broker_info (char *broker_info, char dbms_type, char statement_pooling, char cci_pconnect,
				       char oracle_compat_number_behavior);
#ifdef __cplusplus
}
#endif

 /*
  * CAUTION!
  *
  * In case of common,  
  * cci repository source (src/cci/broker_cas_protocol.h) must be updated,
  * becuase CCI source and Engine source have been separated.
  */

#endif				/* _CAS_PROTOCOL_H_ */
