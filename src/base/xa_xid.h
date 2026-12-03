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
 * xa_xid.h - the transaction branch identifier (XID) of the X/Open XA specification
 *
 * The CAS (src/broker/xa.h) receives an XID from an XA client and stores it as the global transaction information of
 * the branch it prepares; the server reads it back (log_2pc.c). Both include this header, so the two agree on the
 * layout. cubrid-cci declares the same layout in cci_xa.h for its clients.
 */

#ifndef _XA_XID_H_
#define _XA_XID_H_

/*
 * Transaction branch identification: XID and NULLXID:
 */
#define XIDDATASIZE    128	/* size in bytes */
#define MAXGTRIDSIZE	64	/* maximum size in bytes of gtrid */
#define MAXBQUALSIZE	64	/* maximum size in bytes of bqual */
typedef struct xid_t XID;
struct xid_t
{
  long formatID;		/* format identifier */
  long gtrid_length;		/* value not to exceed 64 */
  long bqual_length;		/* value not to exceed 64 */
  char data[XIDDATASIZE];
};
/*
 * A value of -1 in formatID means that the XID is null.
 */

#endif /* _XA_XID_H_ */
