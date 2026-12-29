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
 * object_primitive.h: Definitions related to primitive types.
 *
 *    Basic operations with primitive types supported by database - numerics, strings, time, sets, json, so on
 *
 *    It includes compare functions for various representations (db_value, in-memory, disk data and index) and
 *    conversions between db_value and other representations.
 */

#ifndef _OBJECT_PRIMITIVE_H_
#define _OBJECT_PRIMITIVE_H_

#ident "$Id$"

#include "dbtype_def.h"
#include "numeric_opfunc.h"
#include "object_domain.h"
#include "db_multi_threads_connections.h"
#include "porting_inline.hpp"

#include <cassert>
#include <cstdio>
#include <vector>
#if defined (SERVER_MODE) && !defined (NDEBUG)
#include "resource_origin.hpp"
#endif

// forward definitions
class string_buffer;
struct tp_domain;
struct or_buf;

/*
 * PR_TYPE
 *    This structure defines the information and operations available
 *    for primitive types.
 */
// *INDENT-OFF*
typedef struct pr_type
{
  public:
    typedef void (*initmem_function_type) (void *memptr, struct tp_domain * domain);
    typedef void (*initval_function_type) (DB_VALUE * value, int precision, int scale);
    typedef int (*setmem_function_type) (void *memptr, struct tp_domain * domain, DB_VALUE * value);
    typedef int (*getmem_function_type) (void *memptr, struct tp_domain * domain, DB_VALUE * value, bool copy);
    typedef int (*setval_function_type) (DB_VALUE * dest, const DB_VALUE * src, bool copy);
    typedef int (*data_lengthmem_function_type) (void *memptr, struct tp_domain * domain, int disk);
    typedef int (*data_lengthval_function_type) (DB_VALUE * value, int disk);
    typedef void (*data_writemem_function_type) (struct or_buf * buf, void *memptr, struct tp_domain * domain);
    typedef void (*data_readmem_function_type) (struct or_buf * buf, void *memptr, struct tp_domain * domain, int size);
    typedef int (*data_writeval_function_type) (struct or_buf * buf, DB_VALUE * value);
    typedef int (*data_readval_function_type) (struct or_buf * buf, DB_VALUE * value, struct tp_domain * domain,
                                               int size, bool copy, char *copy_buf, int copy_buf_len);
    typedef int (*index_lengthmem_function_type) (void *memptr, struct tp_domain * domain);
    typedef int (*index_lengthval_function_type) (DB_VALUE * value);
    typedef int (*index_writeval_function_type) (struct or_buf * buf, DB_VALUE * value);
    typedef int (*index_readval_function_type) (struct or_buf * buf, DB_VALUE * value, struct tp_domain * domain,
                                                int size, bool copy, char *copy_buf, int copy_buf_len);
    typedef DB_VALUE_COMPARE_RESULT (*index_cmpdisk_function_type) (void *memptr1, void *memptr2,
                                                                    struct tp_domain * domain, int do_coercion,
                                                                    int total_order, int *start_colp);
    typedef void (*freemem_function_type) (void *memptr);
    typedef DB_VALUE_COMPARE_RESULT (*data_cmpdisk_function_type) (void *memptr1, void *memptr2, tp_domain * domain,
                                                                   int do_coercion, int total_order, int *start_colp);
    typedef DB_VALUE_COMPARE_RESULT (*cmpval_function_type) (DB_VALUE * value, DB_VALUE * value2, int do_coercion,
                                                             int total_order, int *start_colp, int collation);

    // all member variables:
  public:
    /* internal identifier name */
    const char *name;
    DB_TYPE id;
    int variable_p;
    int size;
    int disksize;
    int alignment;

  protected:
    initmem_function_type f_initmem;
    initval_function_type f_initval;
    setmem_function_type f_setmem;
    getmem_function_type f_getmem;
    setval_function_type f_setval;
    data_lengthmem_function_type f_data_lengthmem;
    data_lengthval_function_type f_data_lengthval;
    data_writemem_function_type f_data_writemem;
    data_readmem_function_type f_data_readmem;
    data_writeval_function_type f_data_writeval;
    data_readval_function_type f_data_readval;
    index_lengthmem_function_type f_index_lengthmem;
    index_lengthval_function_type f_index_lengthval;
    index_writeval_function_type f_index_writeval;
    index_readval_function_type f_index_readval;
    index_cmpdisk_function_type f_index_cmpdisk;
    freemem_function_type f_freemem;
    data_cmpdisk_function_type f_data_cmpdisk;
    cmpval_function_type f_cmpval;

  public:
    pr_type () = delete;
    pr_type (const char *name_arg, DB_TYPE id_arg, int varp_arg, int size_arg, int disksize_arg, int align_arg,
             initmem_function_type initmem_f_arg, initval_function_type initval_f_arg,
             setmem_function_type setmem_f_arg, getmem_function_type getmem_f_arg, setval_function_type setval_f_arg,
             data_lengthmem_function_type data_lengthmem_f_arg, data_lengthval_function_type data_lengthval_f_arg,
             data_writemem_function_type data_writemem_f_arg, data_readmem_function_type data_readmem_f_arg,
             data_writeval_function_type data_writeval_f_arg, data_readval_function_type data_readval_f_arg,
             index_lengthmem_function_type index_lengthmem_f_arg, index_lengthval_function_type index_lengthval_f_arg,
             index_writeval_function_type index_writeval_f_arg, index_readval_function_type index_readval_f_arg,
             index_cmpdisk_function_type index_cmpdisk_f_arg, freemem_function_type freemem_f_arg,
             data_cmpdisk_function_type data_cmpdisk_f_arg, cmpval_function_type cmpval_f_arg);

    // todo - remove all the const stripping code from function implementation; signatures for all internal functions
    //        (prefixed by f_) and their various implementations inside object_primitive.c should be updated.
    //        postponed for a better days and better design

    // setters/getters
    inline const char *get_name () const;
    inline DB_TYPE get_id () const;
    inline size_t get_alignment () const;

    void set_data_cmpdisk_function (data_cmpdisk_function_type data_cmpdisk_arg);
    data_cmpdisk_function_type get_data_cmpdisk_function () const;
    index_cmpdisk_function_type get_index_cmpdisk_function () const;	/* compares in the index encoding */
    void set_index_cmpdisk_function (index_cmpdisk_function_type index_cmpdisk_arg);

    void set_cmpval_function (cmpval_function_type cmpval_arg);
    cmpval_function_type get_cmpval_function () const;

    // is fixed/variable
    inline bool is_always_variable () const;
    inline bool is_size_computed () const;
    inline bool has_index_readval () const;	/* true if this type has an index-encoding read function */
    inline bool has_computed_disk_size () const;	/* true if the disk size is not a fixed constant */

    // size functions
    inline int get_mem_size_of_mem (const void *mem, const tp_domain * domain = NULL) const;
    inline int get_disk_size_of_mem (const void *mem, const tp_domain * domain = NULL) const;
    inline int get_index_size_of_mem (const void *memptr, const tp_domain * domain) const;
    inline int get_mem_size_of_value (const DB_VALUE * value) const;
    inline int get_disk_size_of_value (const DB_VALUE * value) const;
    inline int get_index_size_of_value (const DB_VALUE * value) const;

    // operations for in-memory representations
    inline void initmem (void *memptr, const tp_domain * domain) const;
    inline int setmem (void *memptr, const tp_domain * domain, const DB_VALUE * value) const;
    inline int getmem (void *memptr, const tp_domain * domain, DB_VALUE * value, bool copy = true) const;
    inline void freemem (void *memptr) const;

    // operations for db_value's
    inline void initval (DB_VALUE * value, int precision, int scale) const;
    inline int setval (DB_VALUE * dest, const DB_VALUE * src, bool copy) const;
    inline DB_VALUE_COMPARE_RESULT cmpval (const DB_VALUE * value, const DB_VALUE * value2, int do_coercion,
                                           int total_order, int *start_colp, int collation) const;

    // operations for disk representation (as usually stored in heap files and list files)
    inline void data_writemem (struct or_buf * buf, const void *memptr, const tp_domain * domain) const;
    inline void data_readmem (struct or_buf * buf, void *memptr, const tp_domain * domain, int size) const;
    inline int data_writeval (struct or_buf * buf, const DB_VALUE * value) const;
    inline int data_readval (struct or_buf * buf, DB_VALUE * value, const tp_domain * domain, int size, bool copy,
                             char *copy_buf, int copy_buf_len) const;
    inline DB_VALUE_COMPARE_RESULT data_cmpdisk (const void *memptr1, const void *memptr2, const tp_domain * domain,
                                                 int do_coercion, int total_order, int *start_colp) const;

    // operations for index representations (ordered)
    inline int index_writeval (struct or_buf * buf, const DB_VALUE * value) const;
    inline int index_readval (struct or_buf * buf, DB_VALUE * value, const tp_domain * domain, int size, bool copy,
                              char *copy_buf, int copy_buf_len) const;
    inline DB_VALUE_COMPARE_RESULT index_cmpdisk (const void *memptr1, const void *memptr2, const tp_domain * domain,
                                                  int do_coercion, int total_order, int *start_colp) const;
} PR_TYPE, *PRIM;
// *INDENT-ON*

/*
 * PRIMITIVE TYPE STRUCTURES
 */

extern const PR_TYPE tp_Null;
extern const PR_TYPE tp_Integer;
extern const PR_TYPE tp_Short;
extern const PR_TYPE tp_Float;
extern const PR_TYPE tp_Double;
extern const PR_TYPE tp_String;
extern const PR_TYPE tp_Set;
extern const PR_TYPE tp_Multiset;
extern const PR_TYPE tp_Sequence;
extern const PR_TYPE tp_Object;
extern const PR_TYPE tp_Midxkey;
extern const PR_TYPE tp_Time;
extern const PR_TYPE tp_Utime;
extern const PR_TYPE tp_Date;
extern const PR_TYPE tp_Datetime;
extern const PR_TYPE tp_Monetary;
extern const PR_TYPE tp_Elo;
extern const PR_TYPE tp_Bfile;
extern const PR_TYPE tp_Cfile;
extern const PR_TYPE tp_Blob;
extern const PR_TYPE tp_Clob;
extern const PR_TYPE tp_Variable;
extern const PR_TYPE tp_Substructure;
extern const PR_TYPE tp_Pointer;
extern const PR_TYPE tp_Error;
extern const PR_TYPE tp_Vobj;
extern const PR_TYPE tp_Oid;
extern const PR_TYPE tp_Numeric;
extern const PR_TYPE tp_Bit;
extern const PR_TYPE tp_VarBit;
extern const PR_TYPE tp_Char;

extern const PR_TYPE tp_ResultSet;
extern const PR_TYPE tp_Bigint;
extern const PR_TYPE tp_Enumeration;
extern const PR_TYPE tp_Timestamptz;
extern const PR_TYPE tp_Timestampltz;
extern const PR_TYPE tp_Datetimetz;
extern const PR_TYPE tp_Datetimeltz;
extern const PR_TYPE tp_Timetz;
extern const PR_TYPE tp_Timeltz;
extern const PR_TYPE tp_Json;

extern const PR_TYPE *tp_Type_null;
extern const PR_TYPE *tp_Type_integer;
extern const PR_TYPE *tp_Type_short;
extern const PR_TYPE *tp_Type_float;
extern const PR_TYPE *tp_Type_double;
extern const PR_TYPE *tp_Type_string;
extern const PR_TYPE *tp_Type_error;
extern const PR_TYPE *tp_Type_pointer;
extern const PR_TYPE *tp_Type_oid;
extern const PR_TYPE *tp_Type_set;
extern const PR_TYPE *tp_Type_multiset;
extern const PR_TYPE *tp_Type_sequence;
extern const PR_TYPE *tp_Type_object;
extern const PR_TYPE *tp_Type_time;
extern const PR_TYPE *tp_Type_utime;
extern const PR_TYPE *tp_Type_date;
extern const PR_TYPE *tp_Type_monetary;
extern const PR_TYPE *tp_Type_elo;
extern const PR_TYPE *tp_Type_bfile;
extern const PR_TYPE *tp_Type_cfile;
extern const PR_TYPE *tp_Type_blob;
extern const PR_TYPE *tp_Type_clob;
extern const PR_TYPE *tp_Type_variable;
extern const PR_TYPE *tp_Type_substructure;
extern const PR_TYPE *tp_Type_vobj;
extern const PR_TYPE *tp_Type_numeric;
extern const PR_TYPE *tp_Type_bit;
extern const PR_TYPE *tp_Type_varbit;
extern const PR_TYPE *tp_Type_char;
extern const PR_TYPE *tp_Type_resultset;
extern const PR_TYPE *tp_Type_midxkey;
extern const PR_TYPE *tp_Type_bigint;
extern const PR_TYPE *tp_Type_datetime;
extern const PR_TYPE *tp_Type_json;


extern const PR_TYPE *tp_Type_id_map[];

/*
 * EXTERNAL FUNCTIONS
 */

inline void
PRIM_SET_NULL (DB_VALUE * value)
{
  value->domain.general_info.is_null = 1;
  value->need_clear = false;
}

/* Type structure accessors */
extern const PR_TYPE *pr_type_from_id (DB_TYPE id);
extern const PR_TYPE *pr_find_type (const char *name);
extern const char *pr_type_name (DB_TYPE id);

STATIC_INLINE bool pr_is_set_type (DB_TYPE type) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE int pr_is_string_type (DB_TYPE type) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE int pr_is_prefix_key_type (DB_TYPE type) __attribute__ ((ALWAYS_INLINE));
extern int pr_is_variable_type (DB_TYPE type);

/* Size calculators */

extern int pr_mem_size (const PR_TYPE * type);
extern int pr_value_mem_size (const DB_VALUE * value);

/* DB_VALUE constructors */

extern DB_VALUE *pr_make_value (void);
extern DB_VALUE *pr_copy_value (DB_VALUE * var);
extern int pr_clone_value (const DB_VALUE * src, DB_VALUE * dest);
#if defined (SERVER_MODE) && !defined (NDEBUG)
/* a leak names the caller of these, not the place inside that took the memory */
#define pr_copy_value(var) (RESTRACK_HERE ("copy of " #var), pr_copy_value (var))
#define pr_make_value() (RESTRACK_HERE ("value container"), pr_make_value ())
#define pr_clone_value(src, dest) (RESTRACK_HERE ("copy of " #src), pr_clone_value (src, dest))
#endif /* SERVER_MODE && !NDEBUG */

extern int pr_clear_value (DB_VALUE * var);
extern void pr_clear_value_array (DB_VALUE * values, int count);
/* *INDENT-OFF* */
void pr_clear_value_vector (std::vector<DB_VALUE> &value_vector);
/* *INDENT-ON* */

extern int pr_free_value (DB_VALUE * var);
extern DB_VALUE *pr_make_ext_value (void);
extern int pr_free_ext_value (DB_VALUE * value);

/* Special transformation functions */

extern DB_VALUE_COMPARE_RESULT pr_midxkey_compare (DB_MIDXKEY * mul1, DB_MIDXKEY * mul2, int do_coercion,
						   int total_order, int num_index_term, int *start_colp,
						   int *diff_column, bool * dom_is_desc, int *result_size);
/* The comparison of two midxkey elements whose domains differ, when the caller decided it: an index scan's
 * comparisons of its search key bounds (CBRD-27583), with the caller's context (its column comparisons). */
typedef DB_VALUE_COMPARE_RESULT (*PR_MIDXKEY_ELEMENT_COMPARE) (const void *context, int column, DB_VALUE * value1,
							       DB_VALUE * value2, int do_coercion, int total_order,
							       bool * can_compare);
extern DB_VALUE_COMPARE_RESULT pr_midxkey_compare_resolved (DB_MIDXKEY * mul1, DB_MIDXKEY * mul2, int do_coercion,
							    int total_order, int num_index_term, int *start_colp,
							    int *diff_column, bool * dom_is_desc, int *result_size,
							    PR_MIDXKEY_ELEMENT_COMPARE element_compare,
							    const void *element_context);
STATIC_INLINE int pr_midxkey_element_disk_size (char *mem, DB_DOMAIN * domain) __attribute__ ((ALWAYS_INLINE));
extern int pr_midxkey_get_element_nocopy (const DB_MIDXKEY * midxkey, int index, DB_VALUE * value, int *prev_indexp,
					  char **prev_ptrp);
extern int pr_midxkey_add_elements (DB_VALUE * keyval, DB_VALUE * dbvals, int num_dbvals,
				    struct tp_domain *dbvals_domain_list);

extern int pr_index_writeval_disk_size (DB_VALUE * value);
extern int pr_data_writeval_disk_size (DB_VALUE * value);
extern bool pr_peek_compressed_string (char *disk, DB_VALUE * value, const struct tp_domain *domain);
extern void pr_data_writeval (struct or_buf *buf, DB_VALUE * value);
extern int pr_numeric_declared_size (const struct tp_domain *domain);
extern int pr_numeric_writeval_sized (struct or_buf *buf, DB_VALUE * value, int disk_size);
extern int pr_numeric_mem_to_declared_size (void *memptr, struct tp_domain *domain);
extern int pr_midxkey_unique_prefix (const DB_VALUE * db_midxkey1, const DB_VALUE * db_midxkey2, DB_VALUE * db_result);
extern int pr_midxkey_get_element_offset (const DB_MIDXKEY * midxkey, int index);
extern int pr_midxkey_add_prefix (DB_VALUE * result, DB_VALUE * prefix, DB_VALUE * postfix, int n_prefix);
extern int pr_midxkey_remove_prefix (DB_VALUE * key, int prefix);
extern int pr_midxkey_common_prefix (DB_VALUE * key1, DB_VALUE * key2);

#if defined (SERVER_MODE)
/* set by a utility run of one session (desc_disk_to_obj) while other sessions decode classes; read and written for
 * every record of an unload, so without a call (the server loads its library at its start) */
#define PR_THREAD_LOCAL_IE thread_local __attribute__ ((tls_model ("initial-exec")))
extern PR_THREAD_LOCAL_IE int pr_Inhibit_oid_promotion;
#else
extern CUB_THREAD_LOCAL int pr_Inhibit_oid_promotion;
#endif

/* Helper function for DB_VALUE printing; caller must free_and_init result. */
extern char *pr_valstring (const DB_VALUE *);

/* area init */
extern int pr_area_init (void);
extern void pr_area_final (void);

extern int pr_complete_enum_value (DB_VALUE * value, struct tp_domain *domain);
extern int pr_get_compression_length (const char *string, int str_length);
extern int pr_get_compressed_data_from_buffer (struct or_buf *buf, char *data, int compressed_size,
					       int expected_decompressed_size);
extern int pr_get_size_and_write_string_to_buffer (struct or_buf *buf, char *val_p, DB_VALUE * value, int *val_size,
						   int align);

extern int pr_data_compress_string (const char *string, int str_length, char *compressed_string,
				    int compress_buffer_size, int *compressed_length);

extern int pr_clear_compressed_string (DB_VALUE * value);
extern int pr_do_db_value_string_compression (DB_VALUE * value);

extern bool pr_lob_mem_is_upload (const void *memptr);

#define PRIM_TEMPORARY_DISK_SIZE 256
#define PRIM_COMPRESSION_LENGTH_OFFSET 4

extern int pr_Enable_string_compression;

/* 1 size byte, 4 bytes the compressed size, 4 bytes the decompressed size, length and the max alignment */
#define PRIM_STRING_MAXIMUM_DISK_SIZE(length) (OR_BYTE_SIZE + OR_INT_SIZE + OR_INT_SIZE + (length) + MAX_ALIGNMENT)

/*
 * pr_is_set_type - Test to see if a type identifier is one of the set types.
 *    return: non-zero if type is one of the set types
 *    type(in):
 * Note:
 *    Since there is an unfortunate amount of special processing for
 *    the set types, this takes care of comparing against all three types.
 */
STATIC_INLINE bool
pr_is_set_type (DB_TYPE type)
{
  return TP_IS_SET_TYPE (type) || type == DB_TYPE_VOBJ;
}

/*
 * pr_is_string_type - Test to see if a type identifier is one of the string
 * types.
 *    return: non-zero if type is one of the string types
 *    type(in):  type to check
 */
STATIC_INLINE int
pr_is_string_type (DB_TYPE type)
{
  return TP_IS_STRING_TYPE (type);
}

/*
 * pr_is_prefix_key_type -
 * types.
 *    return:
 *    type(in):  type to check
 */
STATIC_INLINE int
pr_is_prefix_key_type (DB_TYPE type)
{
  return (type == DB_TYPE_MIDXKEY || pr_is_string_type (type));
}

/*
 * pr_midxkey_element_disk_size - returns the number of bytes that will be
 * written by the "index_write" type function for this memory buffer.
 *    return: byte size of disk representation
 *    mem(in): memory buffer
 *    domain(in): type domain
 */
STATIC_INLINE int
pr_midxkey_element_disk_size (char *mem, DB_DOMAIN * domain)
{
  /*
   * variable types except VARCHAR, VARBIT, CHAR, and NUMERIC
   * cannot be a member of midxkey
   */
  assert (!domain->type->variable_p
	  || (TP_DOMAIN_TYPE (domain) == DB_TYPE_VARCHAR || TP_DOMAIN_TYPE (domain) == DB_TYPE_VARBIT
	      || TP_DOMAIN_TYPE (domain) == DB_TYPE_CHAR || TP_DOMAIN_TYPE (domain) == DB_TYPE_NUMERIC));

  return domain->type->get_index_size_of_mem (mem, domain);
}

//////////////////////////////////////////////////////////////////////////
// Inline/template implementation
//////////////////////////////////////////////////////////////////////////
// *INDENT-OFF*
const char *
pr_type::get_name () const
{
  return name;
}

DB_TYPE
pr_type::get_id () const
{
  return id;
}

size_t
pr_type::get_alignment () const
{
  return (size_t) alignment;
}

bool
pr_type::is_always_variable () const
{
  // NOTE - this is not reliable to determine if a type is always fixed size or not. Numeric type is not variable, but
  // it has size computing functions!
  return variable_p != 0;
}

bool
pr_type::is_size_computed () const
{
  assert ((f_data_lengthmem == NULL) == (f_data_lengthval == NULL));
  return f_data_lengthmem != NULL && f_data_lengthval != NULL;
}

bool
pr_type::has_index_readval () const
{
  return f_index_readval != NULL;
}

/* True when either length function is present, unlike is_size_computed () which requires both to be set. */
bool
pr_type::has_computed_disk_size () const
{
  return f_data_lengthmem != NULL || f_data_lengthval != NULL;
}

int
pr_type::get_disk_size_of_mem (const void *mem, const tp_domain * domain) const
{
  if (f_data_lengthmem != NULL)
    {
      return (*f_data_lengthmem) (const_cast<void *> (mem), const_cast<tp_domain *> (domain), 1);
    }
  else
    {
      assert (disksize != 0 || id == DB_TYPE_NULL);
      return disksize;
    }
}

int
pr_type::get_mem_size_of_mem (const void *mem, const tp_domain * domain) const
{
  if (f_data_lengthmem != NULL)
    {
      return (*f_data_lengthmem) (const_cast<void *> (mem), const_cast<tp_domain *> (domain), 0);
    }
  else
    {
      assert (size != 0 || id == DB_TYPE_NULL);
      return size;
    }
}

int
pr_type::get_mem_size_of_value (const DB_VALUE * value) const
{
  if (f_data_lengthval != NULL)
    {
      return (*f_data_lengthval) (const_cast<DB_VALUE *> (value), 0);
    }
  else
    {
      assert (size != 0 || id == DB_TYPE_NULL);
      return size;
    }
}

int
pr_type::get_disk_size_of_value (const DB_VALUE * value) const
{
  if (f_data_lengthval != NULL)
    {
      return (*f_data_lengthval) (const_cast<DB_VALUE *> (value), 1);
    }
  else
    {
      assert (disksize != 0 || id == DB_TYPE_NULL);
      return disksize;
    }
}

void
pr_type::initmem (void * memptr, const tp_domain * domain) const
{
  /*
   * Initialize an attribute value in instance memory
   * For fixed width attributes, it tries to zero out the memory. This isn't a requirement but it makes the object
   * block look cleaner in the debugger.
   * For variable width attributes, it makes sure the pointers are NULL.
   */
  (*f_initmem) (memptr, const_cast<tp_domain *> (domain));
}

void
pr_type::initval (DB_VALUE * value, int precision, int scale) const
{
  (*f_initval) (value, precision, scale);
}

int
pr_type::setmem (void * memptr, const tp_domain * domain, const DB_VALUE * value) const
{
  // Assign a value into instance memory, copy the value.
  return (*f_setmem) (memptr, const_cast<tp_domain *> (domain), const_cast<DB_VALUE *> (value));
}

int
pr_type::getmem (void * memptr, const tp_domain * domain, DB_VALUE * value, bool copy) const
{
  return (*f_getmem) (memptr, const_cast<tp_domain *> (domain), value, copy);
}

int
pr_type::setval (DB_VALUE * dest, const DB_VALUE * src, bool copy) const
{
  return (*f_setval) (dest, src, copy);
}

void
pr_type::data_writemem (or_buf * buf, const void * memptr, const tp_domain * domain) const
{
  (*f_data_writemem) (buf, const_cast<void *> (memptr), const_cast <tp_domain *> (domain));
}

void
pr_type::data_readmem (or_buf * buf, void * memptr, const tp_domain * domain, int size) const
{
  (*f_data_readmem) (buf, memptr, const_cast<tp_domain *> (domain), size);
}

int
pr_type::data_writeval (or_buf * buf, const DB_VALUE * value) const
{
  return (*f_data_writeval) (buf, const_cast<DB_VALUE *> (value));
}

int
pr_type::data_readval (or_buf * buf, DB_VALUE * value, const tp_domain * domain, int size, bool copy, char * copy_buf,
                       int copy_buf_len) const
{
  return (*f_data_readval) (buf, value, const_cast<tp_domain *> (domain), size, copy, copy_buf, copy_buf_len);
}

int
pr_type::get_index_size_of_mem (const void * memptr, const tp_domain * domain) const
{
  if (f_index_lengthmem != NULL)
    {
      return (*f_index_lengthmem) (const_cast<void *> (memptr), const_cast<tp_domain *> (domain));
    }
  else
    {
      assert (disksize != 0 || id == DB_TYPE_NULL);
      return disksize;
    }
}

int
pr_type::get_index_size_of_value (const DB_VALUE * value) const
{
  if (f_index_lengthval != NULL)
    {
      return (*f_index_lengthval) (const_cast<DB_VALUE *> (value));
    }
  else
    {
      assert (disksize != 0 || id == DB_TYPE_NULL);
      return disksize;
    }
}

int
pr_type::index_writeval (or_buf * buf, const DB_VALUE * value) const
{
  return (*f_index_writeval) (buf, const_cast<DB_VALUE *> (value));
}

int
pr_type::index_readval (or_buf * buf, DB_VALUE * value, const tp_domain * domain, int size, bool copy, char * copy_buf,
                        int copy_buf_len) const
{
  return (*f_index_readval) (buf, value, const_cast<tp_domain *> (domain), size, copy, copy_buf, copy_buf_len);
}

DB_VALUE_COMPARE_RESULT
pr_type::index_cmpdisk (const void * memptr1, const void * memptr2, const tp_domain * domain, int do_coercion,
                        int total_order, int * start_colp) const
{
  return (*f_index_cmpdisk) (const_cast<void *> (memptr1), const_cast<void *> (memptr2),
                             const_cast<tp_domain *> (domain), do_coercion, total_order, start_colp);
}

void
pr_type::freemem (void * memptr) const
{
  if (f_freemem != NULL)
    {
      (*f_freemem) (memptr);
    }
 }

DB_VALUE_COMPARE_RESULT
pr_type::data_cmpdisk (const void * memptr1, const void * memptr2, const tp_domain * domain, int do_coercion,
                       int total_order, int * start_colp) const
{
  return (*f_data_cmpdisk) (const_cast<void *> (memptr1), const_cast<void *> (memptr2),
                            const_cast<tp_domain *> (domain), do_coercion, total_order, start_colp);
}

DB_VALUE_COMPARE_RESULT
pr_type::cmpval (const DB_VALUE * value, const DB_VALUE * value2, int do_coercion, int total_order, int * start_colp,
                 int collation) const
{
  return (*f_cmpval) (const_cast<DB_VALUE *> (value), const_cast<DB_VALUE *> (value2), do_coercion, total_order,
                      start_colp, collation);
}

// *INDENT-ON*

#endif /* _OBJECT_PRIMITIVE_H_ */
