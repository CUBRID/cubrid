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
 * client_support.cpp - the client side of a connection
 */

#ident "$Id$"

#include "config.h"

#include "client_support.h"
#if defined (SA_MODE)
#include "network_interface_cl.h"
#endif /* SA_MODE */

#if defined (SERVER_MODE)
#error Belongs to not server module
#endif /* !defined (SERVER_MODE) */

CUB_THREAD_LOCAL class client_support __gv_client_support;

#if defined (SA_MODE)
/*
 * css_ha_server_state - return the current HA server state
 *   return: one of HA_SERVER_STATE
 */
HA_SERVER_STATE
css_ha_server_state (void)
{
  return boot_change_ha_mode (HA_SERVER_STATE_NA, false, 0);
}
#endif /* SA_MODE */
