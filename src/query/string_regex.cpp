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

//
// string_regex - definitions and functions related to regular expression
//

#include "string_regex.hpp"

#include "error_manager.h"
#include "memory_alloc.h"
#include "language_support.h"
#include "string_opfunc.h"
#include "system_parameter.h"
#include "locale_helper.hpp"

#include <algorithm>
#include <string>
#include "memory_segment.h"
#include "memory_private_allocator.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubregex
{
  //////////////////////////////////////////////////////////////////////////
  // global functions
  //////////////////////////////////////////////////////////////////////////
  compiled_regex::~compiled_regex ()
  {
    if (compiled)
      {
	switch (type)
	  {
	  case engine_type::LIB_CPPSTD:
	    if (compiled->std_obj)
	      {
		shmem_delete (SHMEM_ID_XCACHE_META, compiled->std_obj);
	      }
	    break;
	  case engine_type::LIB_RE2:
	    if (compiled->re2_obj)
	      {
		shmem_delete (SHMEM_ID_XCACHE_META, compiled->re2_obj);
	      }
	    break;
	  default:
	    assert (false);
	  }
	shmem_delete (SHMEM_ID_XCACHE_META, compiled);
	compiled = {nullptr};
      }
  }

  const char *engine_name[] =
  {
    "cppstd",
    "re2"
  };

  const char *get_engine_name (const engine_type &type)
  {
    return engine_name[type];
  }

  //////////////////////////////////////////////////////////////////////////
  // regexp interface API
  //////////////////////////////////////////////////////////////////////////

  static bool
  regex_convert_utf8_to_string (cubregex_string &out_string, const cubregex_string &utf8_string,
				const INTL_CODESET codeset)
  {
    if (utf8_string.empty ())
      {
	out_string.clear ();
	return true;
      }
    if (codeset == INTL_CODESET_UTF8)
      {
	out_string.assign (utf8_string);
	return true;
      }
    cubregex_string to_str (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    to_str.resize (utf8_string.size ());
    char *to_str_ptr = (char *) to_str.data ();
    int conv_status = 0;
    int conv_size = 0;
    switch (codeset)
      {
      case INTL_CODESET_ISO88591:
	conv_status = intl_utf8_to_iso88591 ((const unsigned char *) utf8_string.data (), utf8_string.size (),
					     (unsigned char **) &to_str_ptr, &conv_size);
	break;
      case INTL_CODESET_KSC5601_EUC:
	conv_status = intl_utf8_to_euckr ((const unsigned char *) utf8_string.data (), utf8_string.size (),
					  (unsigned char **) &to_str_ptr, &conv_size);
	break;
      case INTL_CODESET_RAW_BYTES:
	to_str.assign (utf8_string.data (), utf8_string.size ());
	conv_size = (int) to_str.size ();
	break;
      default:
	conv_status = 1;
	assert (false);
	break;
      }
    if (conv_status != 0)
      {
	return false;
      }
    to_str.resize (conv_size);
    out_string.assign (std::move (to_str));
    return true;
  }

  static bool
  regex_convert_string_to_utf8 (cubregex_string &utf8_string, const cubregex_string &input_string,
				const INTL_CODESET codeset)
  {
    if (input_string.empty ())
      {
	utf8_string.clear ();
	return true;
      }
    if (codeset == INTL_CODESET_UTF8)
      {
	utf8_string.assign (input_string);
	return true;
      }
    cubregex_string utf8_converted (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    utf8_converted.resize (input_string.size () * INTL_CODESET_MULT (INTL_CODESET_UTF8));
    char *utf8_str_ptr = (char *) utf8_converted.data ();
    int conv_status = 0;
    int conv_size = 0;
    switch (codeset)
      {
      case INTL_CODESET_ISO88591:
	conv_status = intl_fast_iso88591_to_utf8 ((const unsigned char *) input_string.data (), input_string.size (),
		      (unsigned char **) &utf8_str_ptr, &conv_size);
	break;
      case INTL_CODESET_KSC5601_EUC:
	conv_status = intl_euckr_to_utf8 ((const unsigned char *) input_string.data (), input_string.size (),
					  (unsigned char **) &utf8_str_ptr, &conv_size);
	break;
      case INTL_CODESET_RAW_BYTES:
	intl_binary_to_utf8 ((const unsigned char *) input_string.data (), input_string.size (),
			     (unsigned char **) &utf8_str_ptr, &conv_size);
	break;
      default:
	conv_status = 1;
	assert (false);
	break;
      }
    if (conv_status != 0)
      {
	return false;
      }
    utf8_converted.resize (conv_size);
    utf8_string.assign (std::move (utf8_converted));
    return true;
  }

  int compile_regex_internal (REFPTR (compiled_regex, cr), const cubregex_string &pattern_string, const engine_type type,
			      const opt_flag_type opt_flag, const LANG_COLLATION *collation);
  bool should_compile_skip (REFPTR (compiled_regex, cr), const cubregex_string &pattern, const engine_type type,
			    const opt_flag_type opt_flag,
			    const INTL_CODESET codeset);
  opt_flag_type parse_match_type (const cubregex_string &match_type);

  int
  compile (REFPTR (compiled_regex, cr), const cubregex_string &pattern_string, const cubregex_string &opt_str,
	   const LANG_COLLATION *collation)
  {
    assert (collation);

    opt_flag_type opt_flag = parse_match_type (opt_str);
    if (opt_flag & opt_flag::OPT_ERROR)
      {
	return ER_QPROC_INVALID_PARAMETER;
      }

    engine_type type = static_cast<engine_type> (prm_get_integer_value (PRM_ID_REGEXP_ENGINE));

    cubregex_string utf8_pattern (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_pattern, pattern_string, collation->codeset) == false)
      {
	return ER_QSTR_BAD_SRC_CODESET;
      }

    if (should_compile_skip (cr, utf8_pattern, type, opt_flag, collation->codeset) == true)
      {
	return NO_ERROR;
      }

    int error_code = compile_regex_internal (cr, utf8_pattern, type, opt_flag, collation);
    return error_code;
  }

  int
  search (int &result, const compiled_regex &reg, const cubregex_string &src)
  {
    cubregex_string utf8_src (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_src, src, reg.codeset) == false)
      {
	result = V_FALSE;
	return ER_QSTR_BAD_SRC_CODESET;
      }

    cubmem::library_new_scope scope;
    switch (reg.type)
      {
      case engine_type::LIB_CPPSTD:
	return std_search (result, reg, utf8_src);
	break;
      case engine_type::LIB_RE2:
	return re2_search (result, reg, utf8_src);
	break;
      default:
	assert (false);
      }
    return ER_FAILED;
  }

  int
  count (int &result, const compiled_regex &reg, const cubregex_string &src, const int position)
  {
    cubregex_string utf8_src (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_src, src, reg.codeset) == false)
      {
	result = 0;
	return ER_QSTR_BAD_SRC_CODESET;
      }

    cubmem::library_new_scope scope;
    switch (reg.type)
      {
      case engine_type::LIB_CPPSTD:
	return std_count (result, reg, utf8_src, position);
	break;
      case engine_type::LIB_RE2:
	return re2_count (result, reg, utf8_src, position);
	break;
      default:
	assert (false);
      }
    return ER_FAILED;
  }

  int
  instr (int &result, const compiled_regex &reg, const cubregex_string &src, const int position, const int occurrence,
	 const int return_opt)
  {
    result = 0;
    cubregex_string utf8_src (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_src, src, reg.codeset) == false)
      {
	return ER_QSTR_BAD_SRC_CODESET;
      }

    cubmem::library_new_scope scope;
    switch (reg.type)
      {
      case engine_type::LIB_CPPSTD:
	return std_instr (result, reg, utf8_src, position, occurrence, return_opt);
	break;
      case engine_type::LIB_RE2:
	return re2_instr (result, reg, utf8_src, position, occurrence, return_opt);
	break;
      default:
	assert (false);
      }

    return ER_FAILED;
  }

  int replace (cubregex_string &result, const compiled_regex &reg, const cubregex_string &src,
	       const cubregex_string &repl,
	       const int position, const int occurrence)
  {
    cubregex_string utf8_src (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_src, src, reg.codeset) == false)
      {
	result.assign (src);
	return ER_QSTR_BAD_SRC_CODESET;
      }

    cubregex_string utf8_repl (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_repl, repl, reg.codeset) == false)
      {
	result.assign (src);
	return ER_QSTR_BAD_SRC_CODESET;
      }

    int error = NO_ERROR;
    cubregex_string utf8_result (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    cubmem::library_new_scope scope;
    switch (reg.type)
      {
      case engine_type::LIB_CPPSTD:
	error = std_replace (utf8_result, reg, utf8_src, utf8_repl, position, occurrence);
	break;
      case engine_type::LIB_RE2:
	error = re2_replace (utf8_result, reg, utf8_src, utf8_repl, position, occurrence);
	break;
      default:
	assert (false);
	error = ER_FAILED;
      }

    if (regex_convert_utf8_to_string (result, utf8_result, reg.codeset) == false)
      {
	result.assign (src);
	return ER_QSTR_BAD_SRC_CODESET;
      }

    return error;
  }

  int substr (cubregex_string &result, bool &is_matched, const compiled_regex &reg, const cubregex_string &src,
	      const int position, const int occurrence)
  {
    cubregex_string utf8_src (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    if (regex_convert_string_to_utf8 (utf8_src, src, reg.codeset) == false)
      {
	return ER_QSTR_BAD_SRC_CODESET;
      }

    int error = NO_ERROR;
    cubregex_string utf8_result (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    cubmem::library_new_scope scope;
    switch (reg.type)
      {
      case engine_type::LIB_CPPSTD:
	error = std_substr (utf8_result, is_matched, reg, utf8_src, position, occurrence);
	break;
      case engine_type::LIB_RE2:
	error = re2_substr (utf8_result, is_matched, reg, utf8_src, position, occurrence);
	break;
      default:
	assert (false);
	error = ER_FAILED;
      }

    if (regex_convert_utf8_to_string (result, utf8_result, reg.codeset) == false)
      {
	return ER_QSTR_BAD_SRC_CODESET;
      }

    return error;
  }

  int
  compile_regex_internal (REFPTR (compiled_regex, cr),  const cubregex_string &pattern_string, const engine_type type,
			  const opt_flag_type opt_flag,
			  const LANG_COLLATION *collation)
  {
    int error = NO_ERROR;

    // delete previous compiled object
    if (cr)
      {
	shmem_delete (SHMEM_ID_XCACHE_META, cr);
	cr = NULL;
      }

    compiled_regex *new_cr = NULL;
#if defined (SERVER_MODE)
    new_cr = cubmem::alloc_new<compiled_regex> (shmem_get_heap_id_unlimited (SHMEM_ID_XCACHE_META));
    if (new_cr == NULL)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (compiled_regex));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
    new_cr->type = type;
    new_cr->compiled = cubmem::alloc_new<compiled_regex_object> (shmem_get_heap_id_unlimited (SHMEM_ID_XCACHE_META));
    if (new_cr->compiled != NULL)
      {
	*new_cr->compiled = compiled_regex_object { nullptr };
      }
    if (new_cr->compiled == NULL)
      {
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_XCACHE_META), new_cr);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (compiled_regex_object));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
#else
    new_cr = new compiled_regex ();
    new_cr->type = type;
    new_cr->compiled = new compiled_regex_object { nullptr };
#endif
    cubmem::library_new_scope scope;
    try
      {
	new_cr->pattern.assign (pattern_string.data (), pattern_string.size ());
	new_cr->flags = opt_flag;
	new_cr->codeset = collation->codeset;

	switch (new_cr->type)
	  {
	  case engine_type::LIB_CPPSTD:
	    error = std_compile (new_cr, collation);
	    break;
	  case engine_type::LIB_RE2:
	    error = re2_compile (new_cr);
	    break;
	  default:
	    assert (false);
	    error = ER_FAILED;
	    break;
	  }
      }
    catch (const std::bad_alloc &)
      {
#if defined (SERVER_MODE)
	shmem_delete (SHMEM_ID_XCACHE_META, new_cr);
#else
	delete new_cr;
#endif
	throw;
      }

    if (error != NO_ERROR)
      {
#if defined (SERVER_MODE)
	shmem_delete (SHMEM_ID_XCACHE_META, new_cr);
#else
	delete new_cr;
#endif
	return error;
      }

    cr = new_cr;
    return error;
  }

  bool
  should_compile_skip (REFPTR (compiled_regex, cr), const cubregex_string &pattern, const engine_type type,
		       const opt_flag_type opt_flag,
		       const INTL_CODESET codeset)
  {
    if (cr == nullptr
	|| cr->type != type
	|| cr->flags != opt_flag
	|| cr->pattern.size() != pattern.size()
	|| cr->pattern.compare (pattern) != 0
	|| cr->codeset != codeset)
      {
	return false;
      }
    else
      {
	return true;
      }
  }

  opt_flag_type parse_match_type (const cubregex_string &opt_str)
  {
    opt_flag_type opt_flag = opt_flag::OPT_ICASE;
    auto mt_iter = opt_str.begin ();
    while ((mt_iter != opt_str.end ()))
      {
	char opt = *mt_iter;
	switch (opt)
	  {
	  case 'c':
	    opt_flag &= ~opt_flag::OPT_ICASE;
	    break;
	  case 'i':
	    opt_flag |= opt_flag::OPT_ICASE;
	    break;
	  default:
	    opt_flag |= opt_flag::OPT_ERROR;
	    break;
	  }
	++mt_iter;
      }
    return opt_flag;
  }
}
