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


/* Canonical, bounded serialization of the RK actually used for a row log. */
#include "config.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "replication_key.h"
#include "porting.h"
#include "error_manager.h"
#include "intl_support.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "storage_common.h"
#include "dbtype.h"
#include "db_json.hpp"
#if !defined (SERVER_MODE)
#include "authenticate.h"
#include "class_object.h"
#include "schema_manager.h"
#endif
#include "memory_segment.h"

static inline void *
rkey_rt_malloc (size_t sz)
{
  return shmem_alloc_unlimited (SHMEM_ID_CDC, sz);
}

static inline void *
rkey_rt_calloc (size_t n, size_t sz)
{
  return shmem_calloc_unlimited (SHMEM_ID_CDC, n, sz);
}

static inline void *
rkey_rt_realloc (void *p, size_t sz)
{
  return shmem_realloc_unlimited (SHMEM_ID_CDC, p, sz);
}

static inline char *
rkey_rt_strdup (const char *s)
{
  return shmem_strdup_unlimited (SHMEM_ID_CDC, s);
}

static inline void
rkey_rt_free (void *p)
{
  shmem_free (p);
}

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

struct repl_key_buffer
{
  char *data;
  int length;
  int capacity;
};

/*
 * repl_key_type_is_supported () - check whether an index type can be an RK
 *   return: true for PRIMARY KEY, UNIQUE, or REVERSE UNIQUE
 *   type(in): BTREE_TYPE value
 */
static bool
repl_key_type_is_supported (int type)
{
  return type == BTREE_PRIMARY_KEY || type == BTREE_UNIQUE || type == BTREE_REVERSE_UNIQUE;
}

/*
 * repl_key_buffer_reserve_space() - make room for the next write
 *   return: true on success, false on size or allocation error
 *   b(in/out): buffer whose capacity may grow; length is unchanged
 *   extra(in): bytes needed for the next write
 */
static bool
repl_key_buffer_reserve_space (repl_key_buffer * b, int extra)
{
  if (extra < 0 || b->length > INT_MAX - extra)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "RK metadata is too large.");
      return false;
    }

  int needed = b->length + extra;
  if (needed <= b->capacity)
    {
      return true;
    }

  int capacity = b->capacity > 0 && b->capacity <= INT_MAX / 2 ? b->capacity * 2 : needed;
  if (capacity < needed)
    {
      capacity = needed;
    }

  char *data = (char *) rkey_rt_realloc (b->data, capacity);
  if (data == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, capacity);
      return false;
    }

  b->data = data;
  b->capacity = capacity;
  return true;
}

/*
 * repl_key_put_int() - append one integer to the RK buffer
 *   return: true on success, false if space cannot be reserved
 *   b(in/out): output buffer
 *   value(in): integer to serialize
 */
static bool
repl_key_put_int (repl_key_buffer * b, int value)
{
  if (!repl_key_buffer_reserve_space (b, OR_INT_SIZE))
    {
      return false;
    }

  OR_PUT_INT (b->data + b->length, value);
  b->length += OR_INT_SIZE;
  return true;
}

/*
 * repl_key_invalid() - report malformed or missing RK metadata
 *   return: ER_HA_GENERIC_ERROR
 */
static int
repl_key_invalid (void)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Invalid or missing RK metadata.");
  return ER_HA_GENERIC_ERROR;
}

/*
 * repl_key_put_name() - append a normalized identifier and alignment padding
 *   return: true on success, false on invalid length or allocation error
 *   b(in/out): output buffer
 *   name(in): identifier; NULL is serialized as an empty name
 * Note: On failure, a length prefix may remain; repl_key_pack discards the buffer.
 */
static bool
repl_key_put_name (repl_key_buffer * b, const char *name)
{
  if (name == NULL)
    {
      name = "";
    }

  int length = intl_identifier_lower_string_size (name) + 1;
  if (length <= 0 || length > INT_MAX - (int) INT_ALIGNMENT)
    {
      repl_key_invalid ();
      return false;
    }

  int padded = DB_ALIGN (length, INT_ALIGNMENT);
  if (!repl_key_put_int (b, length) || !repl_key_buffer_reserve_space (b, padded))
    {
      return false;
    }

  memset (b->data + b->length, 0, padded);
  intl_identifier_lower (name, b->data + b->length);
  b->length += padded;
  return true;
}

/*
 * repl_key_put_bytes() - append raw bytes with their length and alignment padding
 *   return: true on success, false on invalid length or allocation error
 *   b(in/out): output buffer
 *   bytes(in): bytes to append; may be NULL only when size is 0
 *   size(in): number of bytes
 */
static bool
repl_key_put_bytes (repl_key_buffer * b, const char *bytes, int size)
{
  if (size < 0 || size > INT_MAX - (int) INT_ALIGNMENT || (size > 0 && bytes == NULL))
    {
      repl_key_invalid ();
      return false;
    }

  int padded = DB_ALIGN (size, INT_ALIGNMENT);
  if (!repl_key_put_int (b, size) || !repl_key_buffer_reserve_space (b, padded))
    {
      return false;
    }

  memset (b->data + b->length, 0, padded);
  if (size > 0)
    {
      memcpy (b->data + b->length, bytes, size);
    }
  b->length += padded;
  return true;
}

/*
 * repl_key_put_domain_chain() - append a domain chain by its definition alone
 *   return: true on success, false on error (er_set)
 *   b(in/out): output buffer
 *   domain(in): first domain of the chain to serialize
 *   is_element(in): true for the element domains of a collection
 * Note: The bytes must be the same on two nodes whose definitions are the same, whatever their domain caches hold
 *	 and however they store strings. So each domain is packed alone, without its cache index, class OID, next
 *	 domain, element domains, enum labels or JSON schema: or_pack_domain writes an element domain the cache holds
 *	 as a cache index, and an enum label or a JSON schema of 255 bytes or more compressed when
 *	 enable_string_compression is on. The element domains are then appended by this function, and the enum labels
 *	 and the JSON schema as their uncompressed text. A MIDXKEY domain is refused, as its packed form needs its
 *	 element domains.
 *	 A column can also have a domain that a query cached first, as the domain cache does not compare every field: not
 *	 the codeset of BIT, VARBIT and BLOB, the is_desc of JSON and ENUM, the collation_flag of ENUM, nor the codeset
 *	 of a string that is an element of a collection. These fields are not part of a column definition, or follow
 *	 from the collation, and are packed with a fixed value. The direction of an RK column is packed by repl_key_pack.
 */
static bool
repl_key_put_domain_chain (repl_key_buffer * b, const TP_DOMAIN * domain, bool is_element)
{
  int count = 0;
  for (const TP_DOMAIN * d = domain; d != NULL; d = d->next)
    {
      count++;
    }

  if (!repl_key_put_int (b, count))
    {
      return false;
    }

  for (const TP_DOMAIN * d = domain; d != NULL; d = d->next)
    {
      if (TP_DOMAIN_TYPE (d) == DB_TYPE_MIDXKEY)
	{
	  repl_key_invalid ();
	  return false;
	}

      TP_DOMAIN alone = *d;
      alone.built_in_index = 0;
      alone.next = NULL;
      alone.setdomain = NULL;
      alone.json_validator = NULL;
      alone.is_desc = false;
      DOM_SET_ENUM (&alone, NULL, 0);

      switch (TP_DOMAIN_TYPE (d))
	{
	case DB_TYPE_BIT:
	case DB_TYPE_VARBIT:
	case DB_TYPE_BLOB:
	  alone.codeset = INTL_CODESET_RAW_BITS;
	  break;
	case DB_TYPE_ENUMERATION:
	  alone.collation_flag = TP_DOMAIN_COLL_NORMAL;
	  break;
	case DB_TYPE_CHAR:
	case DB_TYPE_VARCHAR:
	case DB_TYPE_CLOB:
	  if (is_element)
	    {
	      alone.codeset = INTL_CODESET_RAW_BITS;
	      alone.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }
	  break;
	default:
	  break;
	}

      int domain_length = or_packed_domain_size (&alone, 0);
      if (domain_length <= 0)
	{
	  repl_key_invalid ();
	  return false;
	}

      if (!repl_key_put_int (b, domain_length) || !repl_key_buffer_reserve_space (b, domain_length))
	{
	  return false;
	}

      char *end = or_pack_domain (b->data + b->length, &alone, 0, 0);
      if (end == NULL || end != b->data + b->length + domain_length)
	{
	  repl_key_invalid ();
	  return false;
	}
      b->length += domain_length;

      if (TP_DOMAIN_TYPE (d) == DB_TYPE_ENUMERATION)
	{
	  int n_elements = DOM_GET_ENUM_ELEMENTS (d) != NULL ? DOM_GET_ENUM_ELEMS_COUNT (d) : 0;
	  if (!repl_key_put_int (b, n_elements))
	    {
	      return false;
	    }

	  for (int i = 1; i <= n_elements; i++)
	    {
	      DB_ENUM_ELEMENT *element = &DOM_GET_ENUM_ELEM (d, i);
	      if (!repl_key_put_bytes (b, DB_GET_ENUM_ELEM_STRING (element), DB_GET_ENUM_ELEM_STRING_SIZE (element)))
		{
		  return false;
		}
	    }
	}

      if (TP_DOMAIN_TYPE (d) == DB_TYPE_JSON)
	{
	  const char *schema = NULL;
	  if (d->json_validator != NULL)
	    {
	      schema = db_json_get_schema_raw_from_validator (d->json_validator);
	      if (schema == NULL)
		{
		  repl_key_invalid ();
		  return false;
		}
	    }

	  if (!repl_key_put_int (b, schema != NULL)
	      || (schema != NULL && !repl_key_put_bytes (b, schema, (int) strlen (schema))))
	    {
	      return false;
	    }
	}

      if (!repl_key_put_domain_chain (b, d->setdomain, true))
	{
	  return false;
	}
    }

  return true;
}

/*
 * repl_key_put_domain() - append a domain chain prefixed with the length of its bytes
 *   return: true on success, false on error (er_set)
 *   b(in/out): output buffer
 *   domain(in): domain to serialize
 * Note: The length lets repl_key_is_valid step over the domain without reading it.
 */
static bool
repl_key_put_domain (repl_key_buffer * b, const TP_DOMAIN * domain)
{
  int length_offset = b->length;
  if (!repl_key_put_int (b, 0) || !repl_key_put_domain_chain (b, domain, false))
    {
      return false;
    }

  OR_PUT_INT (b->data + length_offset, b->length - length_offset - OR_INT_SIZE);
  return true;
}

/*
 * repl_key_pack() - serialize the chosen constraint and its ordered RK columns
 *   return: NO_ERROR or an error code
 *   name(in): constraint name
 *   type(in): index type
 *   count(in): number of RK columns
 *   columns(in): ordered RK columns
 *   data(out): allocated descriptor owned by the caller
 *   length(out): descriptor length in bytes
 */
int
repl_key_pack (const char *name, int type, int count, const REPL_KEY_COLUMN * columns, char **data, int *length)
{
  repl_key_buffer b = { NULL, 0, 0 };
  *data = NULL;
  *length = 0;

  if (name == NULL || *name == '\0' || count <= 0 || columns == NULL || !repl_key_type_is_supported (type))
    {
      return repl_key_invalid ();
    }

  if (!repl_key_put_int (&b, type) || !repl_key_put_name (&b, name) || !repl_key_put_int (&b, count))
    {
      goto error;
    }

  for (int i = 0; i < count; i++)
    {
      const REPL_KEY_COLUMN *c = &columns[i];
      TP_DOMAIN *domain = c->domain;

      /* Indexed attributes are scalar domains; never serialize cache pointers or physical class OIDs. */
      if (c->id < 0 || c->name == NULL || c->name[0] == '\0' || domain == NULL
	  || domain->next != NULL || domain->setdomain != NULL || !tp_valid_indextype (TP_DOMAIN_TYPE (domain)))
	{
	  repl_key_invalid ();
	  goto error;
	}

      /* The packed domain below carries the type, precision, scale, codeset, collation and enum values. An OBJECT
       * column is described by its type alone: the class it refers to has no identity both nodes share (its OID
       * differs per node, and its name changes under a RENAME that holds no lock on this class), and the slave
       * finds the row by the logged key value whatever that class is. */
      if (!repl_key_put_int (&b, c->id) || !repl_key_put_name (&b, c->name)
	  || !repl_key_put_int (&b, c->descending != 0) || !repl_key_put_int (&b, c->not_null != 0))
	{
	  goto error;
	}

      if (!repl_key_put_domain (&b, domain))
	{
	  goto error;
	}
    }

  *data = b.data;
  *length = b.length;
  return NO_ERROR;
error:
  if (b.data != NULL)
    {
      rkey_rt_free (b.data);
      b.data = NULL;
    }

  int error = er_errid ();
  return error != NO_ERROR ? error : repl_key_invalid ();
}

/*
 * repl_layout_pack() - serialize the column layout a row image of one representation is read in
 *   return: NO_ERROR or an error code
 *   fixed_length(in): total size of the fixed width attributes
 *   n_variable(in): number of variable width attributes
 *   count(in): number of attributes
 *   columns(in): attributes in their storage order
 *   data(out): allocated descriptor owned by the caller
 *   length(out): descriptor length in bytes
 * Note: A column is described by what reading the image depends on (fixed or variable, its location, its domain)
 *	 and by its name, so that two columns of the same domain swapped between the nodes still differ; a column id
 *	 is left out, as the image itself is never read by id and ids may differ per node after a DDL failed on one
 *	 node. The OOS items before a row do name their column by id: where the ids differ, such a row passes this
 *	 check, and it is up to locator_fixup_oos_oids_in_recdes () to find that its OOS items name no column. An OBJECT
 *	 column is described by its type alone, as its class OID differs per node.
 */
int
repl_layout_pack (int fixed_length, int n_variable, int count, const REPL_LAYOUT_COLUMN * columns, char **data,
		  int *length)
{
  repl_key_buffer b = { NULL, 0, 0 };
  *data = NULL;
  *length = 0;

  if (count < 0 || (count > 0 && columns == NULL))
    {
      return repl_key_invalid ();
    }

  if (!repl_key_put_int (&b, fixed_length) || !repl_key_put_int (&b, n_variable) || !repl_key_put_int (&b, count))
    {
      goto error;
    }

  for (int i = 0; i < count; i++)
    {
      const REPL_LAYOUT_COLUMN *c = &columns[i];

      if (c->domain == NULL)
	{
	  repl_key_invalid ();
	  goto error;
	}

      if (!repl_key_put_name (&b, c->name) || !repl_key_put_int (&b, c->is_fixed != 0)
	  || !repl_key_put_int (&b, c->location) || !repl_key_put_domain (&b, c->domain))
	{
	  goto error;
	}
    }

  *data = b.data;
  *length = b.length;
  return NO_ERROR;
error:
  if (b.data != NULL)
    {
      do
	{
	  rkey_rt_free (b.data);
	  (b.data) = NULL;
	}
      while (0);
    }

  int error = er_errid ();
  return error != NO_ERROR ? error : repl_key_invalid ();
}

struct repl_key_reader
{
  const char *data;
  int remaining;
};

/*
 * repl_key_get_int() - read one integer within the input bounds
 *   return: true on success, false if fewer than OR_INT_SIZE bytes remain
 *   r(in/out): reader position and remaining length
 *   value(out): decoded integer
 */
static bool
repl_key_get_int (repl_key_reader * r, int *value)
{
  if (r->remaining < OR_INT_SIZE)
    {
      return false;
    }

  int word;
  memcpy (&word, r->data, OR_INT_SIZE);
  *value = OR_GET_INT ((char *) &word);
  r->data += OR_INT_SIZE;
  r->remaining -= OR_INT_SIZE;
  return true;
}

/*
 * repl_key_get_name() - read a bounded, NUL-terminated name
 *   return: true on success, false for an invalid name or length
 *   r(in/out): reader position and remaining length
 *   name(out): pointer into the input buffer; do not free
 */
static bool
repl_key_get_name (repl_key_reader * r, const char **name)
{
  int length;
  if (!repl_key_get_int (r, &length) || length <= 0 || length > r->remaining || length > INT_MAX - (int) INT_ALIGNMENT)
    {
      return false;
    }

  int padded = DB_ALIGN (length, INT_ALIGNMENT);
  if (padded > r->remaining || r->data[length - 1] != '\0' || (int) strlen (r->data) != length - 1)
    {
      return false;
    }

  *name = r->data;
  r->data += padded;
  r->remaining -= padded;
  return true;
}

/*
 * repl_key_unpack_log() - extract the class, key, and RK descriptor from a row log
 *   return: true on success, false for a malformed log
 *   data(in): packed log payload
 *   length(in): payload length in bytes
 *   class_name, key, metadata(out): pointers into data; do not free. metadata is NULL with a zero length
 *                                    for a row log written before the RK digest was logged
 *   key_length, metadata_length(out): lengths of the corresponding fields; metadata is the RK digest, followed by
 *                                     the layout digest when metadata_length is REPL_ROW_METADATA_SIZE
 */
bool
repl_key_unpack_log (const char *data, int length, const char **class_name, const char **key, int *key_length,
		     const char **metadata, int *metadata_length)
{
  if (data == NULL || length <= 0)
    {
      return false;
    }

  repl_key_reader r = { data, length };
  int class_name_length;
  if (!repl_key_get_int (&r, key_length) || *key_length <= 0
      || !repl_key_get_int (&r, &class_name_length) || class_name_length <= 0
      || class_name_length % INT_ALIGNMENT != 0 || class_name_length > r.remaining)
    {
      return false;
    }

  /* or_pack_string_with_length stores the padded size, unlike RK metadata names. */
  const char *terminator = (const char *) memchr (r.data, '\0', class_name_length);
  if (terminator == NULL || terminator == r.data || r.data + class_name_length - terminator > (int) INT_ALIGNMENT)
    {
      return false;
    }

  for (const char *p = terminator; p < r.data + class_name_length; p++)
    {
      if (*p != '\0')
	{
	  return false;
	}
    }

  *class_name = r.data;
  r.data += class_name_length;
  r.remaining -= class_name_length;

  int padding = (MAX_ALIGNMENT - (r.data - data) % MAX_ALIGNMENT) % MAX_ALIGNMENT;
  if (padding > r.remaining || *key_length > r.remaining - padding)
    {
      return false;
    }

  r.data += padding;
  r.remaining -= padding;
  *key = r.data;
  r.data += *key_length;
  r.remaining -= *key_length;

  padding = (INT_ALIGNMENT - (r.data - data) % INT_ALIGNMENT) % INT_ALIGNMENT;
  if (padding > r.remaining)
    {
      return false;
    }

  r.data += padding;
  r.remaining -= padding;

  if (r.remaining == 0)
    {
      /* a row log written before the RK digest was logged ends here */
      *metadata = NULL;
      *metadata_length = 0;
      return true;
    }

  /* a _db_serial write-back appends its prior value after the digest, so the digest need not end the log */
  if (!repl_key_get_int (&r, metadata_length) || !REPL_METADATA_LENGTH_IS_VALID (*metadata_length)
      || *metadata_length > r.remaining)
    {
      return false;
    }

  *metadata = r.data;
  return true;
}

/*
 * repl_key_is_valid() - check the RK descriptor's fields and bounds
 *   return: true if valid, false otherwise
 *   data(in): packed descriptor
 *   length(in): descriptor length in bytes
 */
static bool
repl_key_is_valid (const char *data, int length)
{
  if (data == NULL || length <= 0)
    {
      return false;
    }

  repl_key_reader r = { data, length };
  int type, count;
  const char *name;
  if (!repl_key_get_int (&r, &type) || !repl_key_type_is_supported (type)
      || !repl_key_get_name (&r, &name) || name[0] == '\0' || !repl_key_get_int (&r, &count)
      || count <= 0 || count > r.remaining / (OR_INT_SIZE * 7))
    {
      return false;
    }

  for (int i = 0; i < count; i++)
    {
      int id, desc, not_null, domain_length;
      const char *column;

      if (!repl_key_get_int (&r, &id) || id < 0 || !repl_key_get_name (&r, &column) || column[0] == '\0'
	  || !repl_key_get_int (&r, &desc) || (desc != 0 && desc != 1)
	  || !repl_key_get_int (&r, &not_null) || (not_null != 0 && not_null != 1)
	  || !repl_key_get_int (&r, &domain_length) || domain_length <= 0 || domain_length > r.remaining
	  || domain_length % INT_ALIGNMENT != 0)
	{
	  return false;
	}

      r.data += domain_length;
      r.remaining -= domain_length;
    }

  return r.remaining == 0;
}

/*
 * repl_key_digest() - digest a packed descriptor for a row log
 *   return: void
 *   data(in): packed descriptor
 *   length(in): descriptor length in bytes
 *   digest(out): REPL_KEY_DIGEST_SIZE bytes, the 64-bit FNV-1a hash of data stored big-endian
 */
void
repl_key_digest (const char *data, int length, char *digest)
{
  UINT64 hash = 14695981039346656037ULL;

  for (int i = 0; i < length; i++)
    {
      hash ^= (unsigned char) data[i];
      hash *= 1099511628211ULL;
    }

  for (int i = REPL_KEY_DIGEST_SIZE - 1; i >= 0; i--)
    {
      digest[i] = (char) (hash & 0xff);
      hash >>= 8;
    }
}

/*
 * repl_key_matches_digest() - compare a row log's digest with a local descriptor
 *   return: true only if the digest is well-formed, the descriptor is valid and their digests are equal
 *   digest(in): digest read from the row log
 *   digest_length(in): its length in bytes
 *   data(in): local packed descriptor
 *   length(in): descriptor length in bytes
 */
bool
repl_key_matches_digest (const char *digest, int digest_length, const char *data, int length)
{
  char local_digest[REPL_KEY_DIGEST_SIZE];

  if (digest == NULL || digest_length != REPL_KEY_DIGEST_SIZE || !repl_key_is_valid (data, length))
    {
      return false;
    }

  repl_key_digest (data, length, local_digest);

  return memcmp (digest, local_digest, REPL_KEY_DIGEST_SIZE) == 0;
}

/*
 * repl_key_describe_digest() - format a digest for an error message or a log dump
 *   return: void
 *   digest(in): digest bytes
 *   digest_length(in): its length in bytes
 *   output(out): text buffer, "digest=<16 hex digits>" or "(invalid RK digest)"
 *   capacity(in): size of output in bytes
 */
void
repl_key_describe_digest (const char *digest, int digest_length, char *output, int capacity)
{
  if (capacity <= 0)
    {
      return;
    }

  if (digest == NULL || digest_length != REPL_KEY_DIGEST_SIZE)
    {
      snprintf (output, capacity, "(invalid RK digest)");
      return;
    }

  snprintf (output, capacity, "digest=%02x%02x%02x%02x%02x%02x%02x%02x", (unsigned char) digest[0],
	    (unsigned char) digest[1], (unsigned char) digest[2], (unsigned char) digest[3], (unsigned char) digest[4],
	    (unsigned char) digest[5], (unsigned char) digest[6], (unsigned char) digest[7]);
}

#if !defined (SERVER_MODE)
/*
 * repl_key_from_class() - describe the client-side RK used for a SQL log
 *   return: NO_ERROR or an error code
 *   class_obj(in): class whose RK is selected
 *   data(out): allocated descriptor owned by the caller, or NULL if no RK exists
 *   length(out): descriptor length in bytes
 */
int
repl_key_from_class (struct db_object *class_obj, char **data, int *length)
{
  SM_CLASS *class_ = NULL;
  SM_CLASS_CONSTRAINT *chosen;
  REPL_KEY_COLUMN *columns = NULL;
  int error = au_fetch_class_force (class_obj, &class_, AU_FETCH_READ);
  *data = NULL;
  *length = 0;

  if (error != NO_ERROR)
    {
      return error;
    }

  chosen = classobj_find_cons_replication_key (class_->constraints);
  if (chosen == NULL)
    {
      return NO_ERROR;
    }

  int kind = chosen->type == SM_CONSTRAINT_PRIMARY_KEY ? BTREE_PRIMARY_KEY
    : chosen->type == SM_CONSTRAINT_REVERSE_UNIQUE ? BTREE_REVERSE_UNIQUE : BTREE_UNIQUE;

  int count = 0;
  while (chosen->attributes[count] != NULL)
    {
      count++;
    }

  columns = (REPL_KEY_COLUMN *) calloc (count, sizeof (*columns));
  if (columns == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, count * sizeof (*columns));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (int i = 0; i < count; i++)
    {
      SM_ATTRIBUTE *a = chosen->attributes[i];
      columns[i].id = a->id;
      columns[i].name = a->header.name;
      columns[i].domain = a->domain;
      columns[i].descending = chosen->asc_desc ? chosen->asc_desc[i] : 0;
      columns[i].not_null = (a->flags & SM_ATTFLAG_NON_NULL) != 0;
    }

  error = repl_key_pack (chosen->name, kind, count, columns, data, length);
  do
    {
      rkey_rt_free (columns);
      (columns) = NULL;
    }
  while (0);
  return error;
}
#endif
