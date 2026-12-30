/*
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
 * oos_util.hpp - Generic OOS (Out-of-row Overflow Storage) helper utilities
 *
 *   Small, module-agnostic helpers shared by the heap and vacuum OOS code paths.
 */

#ifndef _OOS_UTIL_HPP_
#define _OOS_UTIL_HPP_

#include "dbtype_def.h"
#include "heap_file.h"		// OOS_REF_VECTOR
#include "oos_file.hpp"		// oos_chain_ref
#include "span.hpp"
#include "storage_common.h"	// RECDES

/* Address membership: true iff head_oid is the head OOS OID of some reference in refs. Only the address is
 * compared, never the identity stamp, so a caller keeping "whatever the new image still names" keeps a
 * chain by location alone. */
extern bool oos_refs_contain_head_oid (cubbase::span<const oos_chain_ref> refs, const OID *head_oid);
extern bool oos_refs_contain_head_oid (const OOS_REF_VECTOR &refs, const OID *head_oid);

#if !defined (NDEBUG)
// DO NOT REMOVE THIS. Debug-only VOT auditor; it has no release-build caller, so
// dead-code sweeps will flag it as unused. It is intentionally retained — see the
// definition in oos_util.cpp for the rationale.
extern bool heap_recdes_compute_oos_flag_debug (const RECDES *recdes);
#endif /* !NDEBUG */

#endif /* _OOS_UTIL_HPP_ */
