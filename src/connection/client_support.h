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
 * client_support.h -
 */

#ifndef _CLIENT_SUPPORT_H_
#define _CLIENT_SUPPORT_H_

#ident "$Id$"

#include "connection_defs.h"
#include "connection_cl.h"

#if defined (SERVER_MODE)
#error Belongs to not server module
#endif

class client_support:public connection_cl
{
};

#if defined (SA_MODE)
extern HA_SERVER_STATE css_ha_server_state (void);
#endif /* SA_MODE */

extern CUB_THREAD_LOCAL class client_support __gv_client_support;
#define __gv_cvar (__gv_client_support)

#endif /* _CLIENT_SUPPORT_H_ */
