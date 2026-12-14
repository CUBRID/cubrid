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
 * cas_helper.h - the helper connections a CAS gets from its broker
 */

#ifndef	_CAS_HELPER_H_
#define	_CAS_HELPER_H_

#ident "$Id$"

extern int cas_helper_start (const char *db_name, const char *db_user, const char *db_passwd, int count);
extern void cas_helper_release (void);

#endif /* _CAS_HELPER_H_ */
