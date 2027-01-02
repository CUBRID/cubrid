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
 * cas_xa.c -
 */

#ident "$Id$"

#include "cas_common.h"
#include "cas.h"
#include "cas_net_buf.h"
#include "cas_network.h"
#include "cas_log.h"
#include "cas_function.h"
#include "cas_execute.h"
#include "cas_db_inc.h"
#include "xa.h"

#if !defined(WINDOWS)
#include <poll.h>
#endif

#define CAS_SUPPORT_XA
#define MAX_GTRIDS	100	/* first guess of the number of prepared transactions */

#ifdef CAS_SUPPORT_XA
static int net_arg_get_xid (XID * xid, char *buf);
static void net_buf_cp_xid (T_NET_BUF * net_buf, XID * xid);
static int compare_xid (XID * xid1, XID * xid2);
static int get_prepared_gtrids (int **gtrids);
static bool is_not_xa_branch (int err_code);
static bool is_client_gone (SOCKET sock_fd);
#endif /* CAS_SUPPORT_XA */

static bool xa_prepare_flag = false;

FN_RETURN
fn_xa_prepare (SOCKET sock_fd, int argc, void **argv, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
#ifdef CAS_SUPPORT_XA
  XID xid;
  int err_code, gtrid;

  if ((argc < 1) || (net_arg_get_xid (&xid, (char *) argv[0]) < 0))
    {
      ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  gtrid = db_2pc_start_transaction ();
  if (gtrid < 0)
    {
      ERROR_INFO_SET (gtrid, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  err_code = db_set_global_transaction_info (gtrid, (void *) &xid, sizeof (XID));
  if (err_code < 0)
    {
      ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  err_code = db_2pc_prepare_transaction ();
  if (err_code < 0)
    {
      ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  if (is_client_gone (sock_fd))
    {
      /* The client gave up waiting for the answer and closed the connection, so it never hears that the branch is
       * prepared: its coordinator takes the branch as not prepared, and aborts it. That abort may have come already
       * and found no prepared branch. Roll the branch back here, or it stays prepared with nobody to decide it. */
      cas_log_write (0, true, "xa_prepare: the client closed the connection, the branch is rolled back");
      (void) ux_end_tran (CCI_TRAN_ROLLBACK, true, true);
      ERROR_INFO_SET (CAS_ER_COMMUNICATION, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_CLOSE_CONN;
    }

  set_xa_prepare_flag ();

  net_buf_cp_int (net_buf, 0, NULL);

  cas_log_write (0, true, "xa_prepare");
#else /* CAS_SUPPORT_XA */
  ERROR_INFO_SET (CAS_ER_NOT_IMPLEMENTED, CAS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);
#endif /* CAS_SUPPORT_XA */
  return FN_KEEP_CONN;
}

FN_RETURN
fn_xa_recover (SOCKET sock_fd, int argc, void **argv, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
#ifdef CAS_SUPPORT_XA
  int count, num_xids;
  int *gtrids = NULL;
  int i, err_code;
  XID *xids;

  count = get_prepared_gtrids (&gtrids);
  if (count < 0)
    {
      ERROR_INFO_SET (count, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  /* the reply starts with the number of XIDs, so look them all up first: a branch that is not an XA branch is left
   * out of the count */
  xids = (XID *) malloc (sizeof (XID) * (count > 0 ? count : 1));
  if (xids == NULL)
    {
      free (gtrids);
      ERROR_INFO_SET (ER_OUT_OF_VIRTUAL_MEMORY, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  for (i = 0, num_xids = 0; i < count; i++)
    {
      err_code = db_get_global_transaction_info (gtrids[i], (void *) &xids[num_xids], sizeof (XID));
      if (is_not_xa_branch (err_code))
	{
	  continue;
	}
      if (err_code < 0)
	{
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  free (xids);
	  free (gtrids);
	  return FN_KEEP_CONN;
	}
      num_xids++;
    }
  free (gtrids);

  net_buf_cp_int (net_buf, num_xids, NULL);
  for (i = 0; i < num_xids; i++)
    {
      net_buf_cp_xid (net_buf, &xids[i]);
    }
  free (xids);

  cas_log_write (0, true, "xa_recover");
#else /* CAS_SUPPORT_XA */
  ERROR_INFO_SET (CAS_ER_NOT_IMPLEMENTED, CAS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);
#endif /* CAS_SUPPORT_XA */
  return FN_KEEP_CONN;
}

FN_RETURN
fn_xa_end_tran (SOCKET sock_fd, int argc, void **argv, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
#ifdef CAS_SUPPORT_XA
  int tran_type;
  XID xid, tmp_xid;
  int *gtrids = NULL;
  int i, err_code, gtrid, count;

  if ((argc < 2) || (net_arg_get_xid (&xid, (char *) argv[0]) < 0))
    {
      ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }
  net_arg_get_char (tran_type, argv[1]);
  if (tran_type != CCI_TRAN_COMMIT && tran_type != CCI_TRAN_ROLLBACK)
    {
      ERROR_INFO_SET (CAS_ER_TRAN_TYPE, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  /* look among all the prepared transactions: a decision for one left out would be lost silently, and the DBLink
   * coordinator would drop it as delivered */
  count = get_prepared_gtrids (&gtrids);
  if (count < 0)
    {
      ERROR_INFO_SET (count, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }

  for (gtrid = -1, i = 0; i < count; i++)
    {
      err_code = db_get_global_transaction_info (gtrids[i], (void *) &tmp_xid, sizeof (XID));
      if (is_not_xa_branch (err_code))
	{
	  /* not an XA branch, or ended after the list was taken: the others are still looked at, and if it had the
	   * XID, it is checked below as a branch past its decision */
	  continue;
	}
      if (err_code < 0)
	{
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  free (gtrids);
	  return FN_KEEP_CONN;
	}
      if (compare_xid (&xid, &tmp_xid) == 0)
	{
	  gtrid = gtrids[i];
	  break;
	}
    }
  free (gtrids);

  if (gtrid >= 0)
    {
#if 0
      ux_end_tran (CCI_TRAN_ROLLBACK);
#endif

      err_code = db_2pc_attach_transaction (gtrid);
      if (err_code == ER_LOG_2PC_UNKNOWN_GTID)
	{
	  /* ended after the list was taken, by cubrid killtran for one: it is checked below as a branch past its
	   * decision, or the coordinator would take the error as delivered and skip the check */
	  gtrid = -1;
	}
      else if (err_code < 0)
	{
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return FN_KEEP_CONN;
	}
      else
	{
	  err_code = ux_end_tran (tran_type, true, true);
	  /* the connection is closed below either way; do not let its cleanup roll back a branch the failed request
	   * may have left prepared */
	  set_xa_prepare_flag ();
	  if (err_code < 0)
	    {
	      /* e.g. the server refused the commit and rolled the branch back: the coordinator must hear it, not
	       * believe the branch committed (ux_end_tran () has set the error info) */
	      NET_BUF_ERR_SET (net_buf);
	      cas_log_write (0, true, "xa_end_tran %d error:%d", tran_type, err_code);
	      return FN_CLOSE_CONN;
	    }
	}
    }

  if (gtrid < 0)
    {
      /* No prepared branch has the XID: the branch is past its decision, and the decision counts as delivered.
       * Unless the branch has not ended yet, as when the coordinator gave up waiting for the answer to this decision
       * and sends it again while the branch still commits: then it is refused, and the coordinator sends it again
       * later. Or unless the DBA ended the branch the other way with cubrid killtran: then it is refused, and the
       * coordinator keeps it until the DBA reconciles the data and forgets one of the two. */
      err_code = db_2pc_check_heuristic_decision ((void *) &xid, sizeof (XID), tran_type == CCI_TRAN_COMMIT);
      if (err_code < 0)
	{
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return FN_KEEP_CONN;
	}
    }

  net_buf_cp_int (net_buf, 0, NULL);
  cas_log_write (0, true, "xa_end_tran %d", tran_type);
#else /* CAS_SUPPORT_XA */
  ERROR_INFO_SET (CAS_ER_NOT_IMPLEMENTED, CAS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);
#endif /* CAS_SUPPORT_XA */
  return FN_CLOSE_CONN;
}

#ifdef CAS_SUPPORT_XA
static int
net_arg_get_xid (XID * xid, char *buf)
{
  int data_size;
  int i, id[3];

  memset (xid, 0, sizeof (XID));

  memcpy (&data_size, buf, 4);
  data_size = ntohl (data_size);
  buf += 4;

  for (i = 0; i < 3; i++)
    {
      if (data_size < 4)
	{
	  return -1;
	}

      memcpy (&id[i], buf, 4);
      id[i] = ntohl (id[i]);
      buf += 4;
      data_size -= 4;
    }

  if (id[1] <= 0 || id[2] <= 0)
    {
      return -1;
    }

  size_t gtrid_len = (size_t) id[1];
  size_t bqual_len = (size_t) id[2];

  if (gtrid_len > sizeof (xid->data) || bqual_len > sizeof (xid->data) - gtrid_len)
    {
      return -1;
    }

  size_t xid_len = gtrid_len + bqual_len;

  if (data_size < 0 || (size_t) data_size != xid_len)
    {
      return -1;
    }

  xid->formatID = id[0];
  xid->gtrid_length = id[1];
  xid->bqual_length = id[2];
  memcpy (xid->data, buf, xid_len);

  return 0;
}

static void
net_buf_cp_xid (T_NET_BUF * net_buf, XID * xid)
{
  net_buf_cp_int (net_buf, 12 + xid->gtrid_length + xid->bqual_length, NULL);
  net_buf_cp_int (net_buf, xid->formatID, NULL);
  net_buf_cp_int (net_buf, xid->gtrid_length, NULL);
  net_buf_cp_int (net_buf, xid->bqual_length, NULL);
  net_buf_cp_str (net_buf, xid->data, xid->gtrid_length + xid->bqual_length);
}

static int
compare_xid (XID * xid1, XID * xid2)
{
  if (xid1->formatID != xid2->formatID)
    return -1;
  if (xid1->gtrid_length != xid2->gtrid_length)
    return -1;
  if (xid1->bqual_length != xid2->bqual_length)
    return -1;
  return (memcmp (xid1->data, xid2->data, xid1->gtrid_length + xid1->bqual_length));
}

/*
 * get_prepared_gtrids - The global transaction ids of all the prepared transactions of the server
 *
 * return: their number, or an error code
 *
 *   gtrids(out): the ids, in an array the caller frees; NULL on an error
 *
 * Note: db_2pc_prepared_transactions () returns as many as the array holds. The array grows until they fit, since
 *     max_prepared_transactions can keep more than MAX_GTRIDS of them, and an id left out is a branch whose decision
 *     fn_xa_end_tran () would not find.
 */
static int
get_prepared_gtrids (int **gtrids)
{
  int size = MAX_GTRIDS;
  int count;
  int *array = NULL;
  int *grown;

  for (;;)
    {
      grown = (int *) realloc (array, sizeof (int) * size);
      if (grown == NULL)
	{
	  free (array);
	  *gtrids = NULL;
	  /* the callers report it as a DBMS error, as they do the errors of db_2pc_prepared_transactions () */
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      array = grown;

      count = db_2pc_prepared_transactions (array, size);
      if (count < size)
	{
	  break;
	}
      size *= 2;
    }

  if (count < 0)
    {
      free (array);
      array = NULL;
    }
  *gtrids = array;
  return count;
}

/*
 * is_not_xa_branch () - is a prepared transaction that db_get_global_transaction_info () failed for one that an XA
 *			 request must skip ?
 *
 *   return: true to skip it
 *   err_code(in): what db_get_global_transaction_info () returned
 *
 * Note: A transaction prepared without an XID, such as PREPARE TO COMMIT in csql, has no global transaction
 *	 information: no XA coordinator can know or decide it, and it must not fail the requests for the XA branches
 *	 next to it. Neither may one that ended between get_prepared_gtrids () and the lookup.
 */
static bool
is_not_xa_branch (int err_code)
{
  if (err_code == ER_LOG_CANNOT_GET_GTRINFO || err_code == ER_LOG_2PC_UNKNOWN_GTID)
    {
      er_clear ();
      return true;
    }
  return false;
}

/*
 * is_client_gone () - has the client closed the connection ?
 *
 *   return: true if it has
 *   sock_fd(in): the connection of the client
 *
 * Note: Nothing is read. Unread data does not mean the client is there: a client over SSL sends close_notify before it
 *       closes the connection, so the close comes after data. POLLRDHUP tells the close (FIN) behind such data.
 */
static bool
is_client_gone (SOCKET sock_fd)
{
#if defined(WINDOWS)
  return false;
#else /* WINDOWS */
  struct pollfd po;

  if (IS_INVALID_SOCKET (sock_fd))
    {
      return false;
    }

  po.fd = sock_fd;
  po.events = POLLRDHUP;
  po.revents = 0;

  return poll (&po, 1, 0) > 0 && (po.revents & (POLLRDHUP | POLLHUP | POLLERR)) != 0;
#endif /* WINDOWS */
}
#endif /* CAS_SUPPORT_XA */

bool
is_xa_prepared (void)
{
  return xa_prepare_flag;
}

void
set_xa_prepare_flag (void)
{
  xa_prepare_flag = true;
}

void
unset_xa_prepare_flag (void)
{
  xa_prepare_flag = false;
}
