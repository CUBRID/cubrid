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
 * cm_execute_sa.h -
 */

#ifndef _CM_EXECUTE_SA_H_
#define _CM_EXECUTE_SA_H_

#ident "$Id$"

#define EMS_SA_CLASS_INFO       1
#define EMS_SA_DBMT_USER_LOGIN  2

#if defined(WINDOWS)
#define NULL_DEVICE "NUL:"
#else
#define NULL_DEVICE "/dev/null"
#endif

typedef enum
{
  STDERR_REDIRECT_SUCCESS,
  STDERR_REDIRECT_FAILURE
} STDERR_REDIRECT_RESULT;

#endif /* _CM_EXECUTE_SA_H_ */
