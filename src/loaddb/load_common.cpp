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
 * load_common.cpp - common code used by loader
 */

#include "load_common.hpp"

#include "db_client_type.hpp"
#include "dbtype_def.h"
#include "error_code.h"
#include "error_manager.h"
#include "compressor.hpp"
#include "internal_lob_file.hpp"
#include "release_string.h"
#include "intl_support.h"
#include "language_support.h"
#include "message_catalog.h"
#include "object_representation.h"
#include "util_func.h"
#include "utility.h"
#include "scope_exit.hpp"
#if defined (SERVER_MODE)
#include "network_interface_cl.h"
#include "internal_lob_stream_kind.h"
#endif

#include <climits>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <algorithm>
#include <memory>
#include <new>
#include <vector>

#if !defined (WINDOWS)
/*
 * XXH32 for the checksum of a block of a compressed binary section. The header comes with the LZ4 sources the build
 * links, and is compiled in whole, its functions static, so that nothing depends on the names liblz4 exports. The LZ4
 * library of the Windows build has neither, see binary_block_checksum ().
 */
#define XXH_INLINE_ALL
#include "xxhash.h"
#endif
#if defined (SERVER_MODE)
/* what a thin command tool's utility prints here goes to the tool */
#define UTIL_SERVER_TOOL_STREAMS
#include "utility.h"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

///////////////////// Function declarations /////////////////////
namespace cubload
{
#if defined (SERVER_MODE)
  /*
   * A file the command line of a thin loaddb names, read for it in the server: the server's own host's file for a
   * local tool, the tool's host's for a tool of another host (util_server_fopen ()).
   */
  class tool_ifstream : public std::istream
  {
    public:
      tool_ifstream (const std::string &path, std::ios_base::openmode)
	: std::istream (&m_buf)
      {
	m_buf.fp = util_server_fopen (path.c_str (), "r");
	if (m_buf.fp == NULL)
	  {
	    setstate (std::ios_base::failbit);
	  }
      }

      ~tool_ifstream ()
      {
	close ();
      }

      void close ()
      {
	if (m_buf.fp != NULL)
	  {
	    fclose (m_buf.fp);
	    m_buf.fp = NULL;
	  }
      }

    private:
      struct buf : public std::streambuf
      {
	FILE *fp = NULL;
	char area[64 * 1024];

	int_type underflow () override
	{
	  size_t n = fp != NULL ? fread (area, 1, sizeof (area), fp) : 0;

	  setg (area, area, area + n);
	  return n == 0 ? traits_type::eof () : traits_type::to_int_type (area[0]);
	}

	pos_type seekoff (off_type off, std::ios_base::seekdir dir, std::ios_base::openmode) override
	{
	  /* the file is ahead of the stream by what is still in the area */
	  off_type ahead = egptr () - gptr ();

	  if (fp == NULL)
	    {
	      return pos_type (off_type (-1));
	    }
	  if (dir == std::ios_base::cur && off == 0)
	    {
	      return pos_type (ftello (fp) - ahead);
	    }
	  if (dir == std::ios_base::cur)
	    {
	      off -= ahead;
	    }
	  setg (area, area, area);
	  if (fseeko (fp, off, dir == std::ios_base::beg ? SEEK_SET : dir == std::ios_base::cur ? SEEK_CUR : SEEK_END)
	      != 0)
	    {
	      return pos_type (off_type (-1));
	    }
	  return pos_type (ftello (fp));
	}

	pos_type seekpos (pos_type pos, std::ios_base::openmode mode) override
	{
	  return seekoff (off_type (pos), std::ios_base::beg, mode);
	}
      } m_buf;
  };
  typedef tool_ifstream load_ifstream;
#else
  typedef std::ifstream load_ifstream;
#endif

  /*
   * A wrapper function for calling batch handler. Used by split function and does some extra checks
   */
  int handle_batch (batch_handler &handler, class_id clsid, std::string &batch_content, batch_id &batch_id,
		    int64_t line_offset, int64_t &rows);

  /*
   * Report a failure of split () with the message the scanner gives it in SA mode, led by the line
   */
  static void report_split_error (MSGCAT_LOADDB_MSG msg_id, int lineno, ...);

  /*
   * Check if a given string starts with a given prefix, ignoring the case of ASCII letters
   */
  bool starts_with_ignore_case (const std::string &str, const char *prefix);

  /*
   * Check if a given string ends with a given suffix
   */
  bool ends_with (const std::string &str, const std::string &suffix);

  /*
   * Trim whitespaces on the right of the string. String is passed as reference and it will be modified
   */
  void rtrim (std::string &str);

  int expand_internal_lob_refs (std::string &row, const internal_lob_sidecar_map &sidecar, bool sidecar_available,
				class_id clsid, batch_id id, bool check_only);
}

///////////////////// Function definitions /////////////////////
namespace cubload
{

  batch::batch ()
    : m_id (NULL_BATCH_ID)
    , m_clsid (NULL_CLASS_ID)
    , m_content ()
    , m_line_offset (0)
    , m_rows (0)
  {
    //
  }

  batch::batch (batch_id id, class_id clsid, std::string &content, int64_t line_offset, int64_t rows)
    : m_id (id)
    , m_clsid (clsid)
    , m_content (std::move (content))
    , m_line_offset (line_offset)
    , m_rows (rows)
  {
    //
  }

  batch::batch (batch &&other) noexcept
    : m_id (other.m_id)
    , m_clsid (other.m_clsid)
    , m_content (std::move (other.m_content))
    , m_line_offset (other.m_line_offset)
    , m_rows (other.m_rows)
  {
    //
  }

  batch &
  batch::operator= (batch &&other) noexcept
  {
    m_id = other.m_id;
    m_clsid = other.m_clsid;
    m_content = std::move (other.m_content);
    m_line_offset = other.m_line_offset;
    m_rows = other.m_rows;

    return *this;
  }

  batch_id
  batch::get_id () const
  {
    return m_id;
  }

  class_id
  batch::get_class_id () const
  {
    return m_clsid;
  }

  int64_t
  batch::get_line_offset () const
  {
    return m_line_offset;
  }

  const std::string &
  batch::get_content () const
  {
    return m_content;
  }

  int64_t
  batch::get_rows_number () const
  {
    return m_rows;
  }

  void
  batch::pack (cubpacking::packer &serializator) const
  {
    serializator.pack_bigint (m_id);
    serializator.pack_int (m_clsid);
    serializator.pack_string (m_content);
    serializator.pack_bigint (m_line_offset);
    serializator.pack_bigint (m_rows);
  }

  void
  batch::unpack (cubpacking::unpacker &deserializator)
  {
    deserializator.unpack_bigint (m_id);
    deserializator.unpack_int (m_clsid);
    deserializator.unpack_string (m_content);
    deserializator.unpack_bigint (m_line_offset);
    deserializator.unpack_bigint (m_rows);
  }

  size_t
  batch::get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const
  {
    size_t size = serializator.get_packed_bigint_size (start_offset); // m_id
    size += serializator.get_packed_int_size (size); // m_clsid
    size += serializator.get_packed_string_size (m_content, size);
    size += serializator.get_packed_bigint_size (size); // m_line_offset
    size += serializator.get_packed_bigint_size (size); // m_rows

    return size;
  }

  load_args::load_args ()
    : volume ()
    , input_file ()
    , user_name ()
    , password ()
    , syntax_check (false)
    , load_only (false)
    , estimated_size (0)
    , verbose (false)
    , disable_statistics (false)
    , periodic_commit (0)
    , verbose_commit (false)
    , no_oid_hint (false)
    , schema_file ()
    , index_file ()
    , object_file ()
    , error_file ()
    , ignore_logging (false)
    , compare_storage_order (false)
    , table_name ()
    , ignore_class_file ()
    , ignore_classes ()
    , m_ignored_errors ()
    , no_user_specified_name (false)
    , schema_file_list ()
    , cs_mode (false)
    , no_logging_index (false)
    , repartitioning (false)
    , repartition_tables ()
    , repartition_partitions ()
  {
    //
  }

  void
  load_args::pack (cubpacking::packer &serializator) const
  {
    serializator.pack_string (volume);
    serializator.pack_string (input_file);
    serializator.pack_string (user_name);
    serializator.pack_string (password);
    serializator.pack_bool (syntax_check);
    serializator.pack_bool (load_only);
    serializator.pack_int (estimated_size);
    serializator.pack_bool (verbose);
    serializator.pack_bool (disable_statistics);
    serializator.pack_int (periodic_commit);
    serializator.pack_bool (verbose_commit);
    serializator.pack_bool (no_oid_hint);
    serializator.pack_string (schema_file);
    serializator.pack_string (index_file);
    serializator.pack_string (object_file);
    serializator.pack_string (error_file);
    serializator.pack_bool (ignore_logging);
    serializator.pack_bool (compare_storage_order);
    serializator.pack_string (table_name);
    serializator.pack_string (ignore_class_file);

    serializator.pack_bigint (ignore_classes.size ());
    for (const std::string &ignore_class : ignore_classes)
      {
	serializator.pack_string (ignore_class);
      }
    serializator.pack_bigint (m_ignored_errors.size ());
    for (const int error : m_ignored_errors)
      {
	serializator.pack_int (error);
      }

    serializator.pack_bool (no_user_specified_name);

    serializator.pack_bool (repartitioning);
    serializator.pack_bigint (repartition_tables.size ());
    for (const std::string &table : repartition_tables)
      {
	serializator.pack_string (table);
      }
    serializator.pack_bigint (repartition_partitions.size ());
    for (const std::string &partition : repartition_partitions)
      {
	serializator.pack_string (partition);
      }
  }

  void
  load_args::unpack (cubpacking::unpacker &deserializator)
  {
    deserializator.unpack_string (volume);
    deserializator.unpack_string (input_file);
    deserializator.unpack_string (user_name);
    deserializator.unpack_string (password);
    deserializator.unpack_bool (syntax_check);
    deserializator.unpack_bool (load_only);
    deserializator.unpack_int (estimated_size);
    deserializator.unpack_bool (verbose);
    deserializator.unpack_bool (disable_statistics);
    deserializator.unpack_int (periodic_commit);
    deserializator.unpack_bool (verbose_commit);
    deserializator.unpack_bool (no_oid_hint);
    deserializator.unpack_string (schema_file);
    deserializator.unpack_string (index_file);
    deserializator.unpack_string (object_file);
    deserializator.unpack_string (error_file);
    deserializator.unpack_bool (ignore_logging);
    deserializator.unpack_bool (compare_storage_order);
    deserializator.unpack_string (table_name);
    deserializator.unpack_string (ignore_class_file);

    size_t ignore_classes_size = 0;
    deserializator.unpack_bigint (ignore_classes_size);
    ignore_classes.reserve (ignore_classes_size);

    for (size_t i = 0; i < ignore_classes_size; ++i)
      {
	std::string ignore_class;
	deserializator.unpack_string (ignore_class);
	ignore_classes.push_back (ignore_class);
      }
    size_t ignore_errors_size = 0;

    deserializator.unpack_bigint (ignore_errors_size);
    m_ignored_errors.resize (ignore_errors_size);
    for (size_t i = 0; i < ignore_errors_size; i++)
      {
	deserializator.unpack_int (m_ignored_errors[i]);
      }

    deserializator.unpack_bool (no_user_specified_name);

    deserializator.unpack_bool (repartitioning);
    size_t repartition_tables_size = 0;
    deserializator.unpack_bigint (repartition_tables_size);
    repartition_tables.resize (repartition_tables_size);
    for (size_t i = 0; i < repartition_tables_size; i++)
      {
	deserializator.unpack_string (repartition_tables[i]);
      }
    size_t repartition_partitions_size = 0;
    deserializator.unpack_bigint (repartition_partitions_size);
    repartition_partitions.resize (repartition_partitions_size);
    for (size_t i = 0; i < repartition_partitions_size; i++)
      {
	deserializator.unpack_string (repartition_partitions[i]);
      }
  }

  size_t
  load_args::get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const
  {
    size_t size = serializator.get_packed_string_size (volume, start_offset);
    size += serializator.get_packed_string_size (input_file, size);
    size += serializator.get_packed_string_size (user_name, size);
    size += serializator.get_packed_string_size (password, size);
    size += serializator.get_packed_bool_size (size); // syntax_check
    size += serializator.get_packed_bool_size (size); // load_only
    size += serializator.get_packed_int_size (size); // estimated_size
    size += serializator.get_packed_bool_size (size); // verbose
    size += serializator.get_packed_bool_size (size); // disable_statistics
    size += serializator.get_packed_int_size (size); // periodic_commit
    size += serializator.get_packed_bool_size (size); // verbose_commit
    size += serializator.get_packed_bool_size (size); // no_oid_hint
    size += serializator.get_packed_string_size (schema_file, size);
    size += serializator.get_packed_string_size (index_file, size);
    size += serializator.get_packed_string_size (object_file, size);
    size += serializator.get_packed_string_size (error_file, size);
    size += serializator.get_packed_bool_size (size); // ignore_logging
    size += serializator.get_packed_bool_size (size); // compare_storage_order
    size += serializator.get_packed_string_size (table_name, size);
    size += serializator.get_packed_string_size (ignore_class_file, size);

    size += serializator.get_packed_bigint_size (size); // ignore_classes size
    for (const std::string &ignore_class : ignore_classes)
      {
	size += serializator.get_packed_string_size (ignore_class, size);
      }

    size += serializator.get_packed_bigint_size (size);
    for (const int i : m_ignored_errors)
      {
	size += serializator.get_packed_int_size (size);
      }

    size += serializator.get_packed_bool_size (size); // no_user_specified_name

    size += serializator.get_packed_bool_size (size); // repartitioning
    size += serializator.get_packed_bigint_size (size); // repartition_tables size
    for (const std::string &table : repartition_tables)
      {
	size += serializator.get_packed_string_size (table, size);
      }
    size += serializator.get_packed_bigint_size (size); // repartition_partitions size
    for (const std::string &partition : repartition_partitions)
      {
	size += serializator.get_packed_string_size (partition, size);
      }

    return size;
  }

  int
  load_args::parse_ignore_class_file ()
  {
    if (ignore_class_file.empty ())
      {
	// it means that ignore class file was not provided, just exit without error
	return NO_ERROR;
      }

    load_ifstream file (ignore_class_file, std::fstream::in);
    if (!file)
      {
	return ER_FILE_UNKNOWN_FILE;
      }

    for (std::string line; std::getline (file, line);)
      {
	rtrim (line);
	if (line.size () > DB_MAX_IDENTIFIER_LENGTH)
	  {
	    file.close ();
	    ignore_classes.clear ();
	    return ER_FAILED;
	  }

	const char *fmt= "%s";
	std::string class_name (line.size (), '\0');

	// scan first string, and ignore rest of the line
	sscanf (line.c_str (), fmt, class_name.c_str ());

	char lower_case_string[DB_MAX_IDENTIFIER_LENGTH] = { 0 };

	// The lower case of a name can be longer than the name itself, so check the size it takes in the buffer.
	if (intl_identifier_lower_string_size (class_name.c_str ()) >= DB_MAX_IDENTIFIER_LENGTH)
	  {
	    file.close ();
	    ignore_classes.clear ();
	    return ER_FAILED;
	  }

	// Make the string to be lower case and take into consideration all types of characters.
	intl_identifier_lower (class_name.c_str (), lower_case_string);

	ignore_classes.emplace_back (lower_case_string);
      }

    file.close ();
    return NO_ERROR;
  }

  string_type::string_type ()
    : next (NULL)
    , last (NULL)
    , val (NULL)
    , size (0)
    , need_free_val (false)
  {
    //
  }

  string_type::~string_type ()
  {
    destroy ();
  }

  string_type::string_type (char *val, std::size_t size, bool need_free_val)
    : next (NULL)
    , last (NULL)
    , val (val)
    , size (size)
    , need_free_val (need_free_val)
  {
    //
  }

  void
  string_type::destroy ()
  {
    if (need_free_val)
      {
	delete [] val;

	val = NULL;
	size = 0;
	need_free_val = false;
      }
  }

  constructor_spec_type::constructor_spec_type (string_type *id_name, string_type *arg_list)
    : id_name (id_name)
    , arg_list (arg_list)
  {
    //
  }

  class_command_spec_type::class_command_spec_type (int attr_type, string_type *attr_list,
      constructor_spec_type *ctor_spec)
    : attr_type ((attribute_type) attr_type)
    , attr_list (attr_list)
    , ctor_spec (ctor_spec)
  {
    //
  }

  constant_type::constant_type ()
    : next (NULL)
    , last (NULL)
    , val (NULL)
    , type (LDR_NULL)
  {
    //
  }

  constant_type::constant_type (data_type type, void *val)
    : next (NULL)
    , last (NULL)
    , val (val)
    , type (type)
  {
    //
  }

  object_ref_type::object_ref_type (string_type *class_id, string_type *class_name)
    : class_id (class_id)
    , class_name (class_name)
    , instance_number (NULL)
  {
    //
  }

  monetary_type::monetary_type (string_type *amount, int currency_type)
    : amount (amount)
    , currency_type (currency_type)
  {
    //
  }

  text_token::text_token (const constant_type *cons)
    : m_text (NULL)
    , m_size (0)
    , m_heap (NULL)
  {
    if (cons == NULL)
      {
	return;
      }

    switch (cons->type)
      {
      case LDR_MONETARY:
      {
	/*
	 * The grammar keeps the currency and the amount apart and the
	 * converters want them together, so the text has to be assembled.
	 */
	const monetary_type *mon = static_cast<const monetary_type *> (cons->val);
	const string_type *amount = mon->amount;
	const char *currency = intl_get_money_esc_ISO_symbol ((DB_CURRENCY) mon->currency_type);
	size_t total = amount->size + std::strlen (currency);
	char *out = m_buf;

	if (total >= sizeof (m_buf))
	  {
	    /*
	     * malloc, not new. This file is built for the server too, where
	     * memory_wrapper.hpp turns new into an allocator that returns NULL
	     * instead of throwing - but it does that with a macro, so the
	     * nothrow form cannot be spelled here. malloc behaves the same way
	     * in every build and needs no exception to reach the C error model.
	     */
	    m_heap = (char *) malloc (total + 1);
	    if (m_heap == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
		return;			/* an empty token; the conversion fails and reports */
	      }
	    out = m_heap;
	  }

	std::strcpy (out, currency);
	std::strcat (out, amount->val);

	m_text = out;
	m_size = total;
      }
      break;

      case LDR_COLLECTION:
      case LDR_OID:
      case LDR_CLASS_OID:
      case LDR_NULL:
	/* not text */
	break;

      default:
      {
	const string_type *str = static_cast<const string_type *> (cons->val);

	if (str != NULL)
	  {
	    m_text = str->val;
	    m_size = str->size;
	  }
      }
      break;
      }
  }

  text_token::~text_token ()
  {
    if (m_heap != NULL)
      {
	free (m_heap);
      }
  }


  stats::stats ()
    : rows_committed (0)
    , current_line {0}
    , last_committed_line (0)
    , rows_failed (0)
    , error_message ()
    , log_message ()
  {
    //
  }

  // Copy constructor
  stats::stats (const stats &copy)
    : rows_committed (copy.rows_committed)
    , current_line {copy.current_line.load ()}
    , last_committed_line (copy.last_committed_line)
    , rows_failed (copy.rows_failed)
    , error_message (copy.error_message)
    , log_message (copy.log_message)
  {
    //
  }

  stats &
  stats::operator= (const stats &other)
  {
    this->rows_committed = other.rows_committed;
    this->current_line.store (other.current_line.load ());
    this->last_committed_line = other.last_committed_line;
    this->rows_failed = other.rows_failed;
    this->error_message = other.error_message;
    this->log_message = other.log_message;

    return *this;
  }

  void
  stats::clear ()
  {
    rows_committed = 0;
    current_line.store (0);
    last_committed_line = 0;
    rows_failed = 0;
    error_message.clear ();
    log_message.clear ();
  }

  void
  stats::pack (cubpacking::packer &serializator) const
  {
    serializator.pack_bigint (rows_committed);
    serializator.pack_bigint (current_line.load ());
    serializator.pack_bigint (last_committed_line);
    serializator.pack_int (rows_failed);
    serializator.pack_string (error_message);
    serializator.pack_string (log_message);
  }

  void
  stats::unpack (cubpacking::unpacker &deserializator)
  {
    deserializator.unpack_bigint (rows_committed);

    int64_t current_line_;
    deserializator.unpack_bigint (current_line_);
    current_line.store (current_line_);

    deserializator.unpack_bigint (last_committed_line);
    deserializator.unpack_int (rows_failed);
    deserializator.unpack_string (error_message);
    deserializator.unpack_string (log_message);
  }

  size_t
  stats::get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const
  {
    size_t size = serializator.get_packed_bigint_size (start_offset); // rows_committed
    size += serializator.get_packed_bigint_size (size); // current_line
    size += serializator.get_packed_bigint_size (size); // last_committed_line
    size += serializator.get_packed_int_size (size); // rows_failed
    size += serializator.get_packed_string_size (error_message, size);
    size += serializator.get_packed_string_size (log_message, size);

    return size;
  }

  load_status::load_status ()
    : m_load_client_type (DB_CLIENT_TYPE_LOADDB_UTILITY)
    , m_load_completed (false)
    , m_load_failed (false)
    , m_load_stats ()
  {
  }

  load_status::load_status (int load_client_type, bool load_completed, bool load_failed, std::vector<stats> &load_stats)
    : m_load_client_type (load_client_type)
    , m_load_completed (load_completed)
    , m_load_failed (load_failed)
    , m_load_stats (load_stats)
  {
  }

  load_status::load_status (load_status &&other) noexcept
    : m_load_client_type (other.m_load_client_type)
    , m_load_completed (other.m_load_completed)
    , m_load_failed (other.m_load_failed)
    , m_load_stats (std::move (other.m_load_stats))
  {
  }

  load_status &
  load_status::operator= (load_status &&other) noexcept
  {
    m_load_client_type = other.m_load_client_type;
    m_load_completed = other.m_load_completed;
    m_load_failed = other.m_load_failed;
    m_load_stats = std::move (other.m_load_stats);

    return *this;
  }

  int
  load_status::get_load_client_type ()
  {
    return m_load_client_type;
  }

  bool
  load_status::is_load_completed ()
  {
    return m_load_completed;
  }

  bool
  load_status::is_load_failed ()
  {
    return m_load_failed;
  }

  std::vector<stats> &
  load_status::get_load_stats ()
  {
    return m_load_stats;
  }

  void
  load_status::pack (cubpacking::packer &serializator) const
  {
    serializator.pack_int (m_load_client_type);
    serializator.pack_bool (m_load_completed);
    serializator.pack_bool (m_load_failed);

    serializator.pack_bigint (m_load_stats.size ());
    for (const stats &s : m_load_stats)
      {
	s.pack (serializator);
      }
  }

  void
  load_status::unpack (cubpacking::unpacker &deserializator)
  {
    deserializator.unpack_int (m_load_client_type);
    deserializator.unpack_bool (m_load_completed);
    deserializator.unpack_bool (m_load_failed);

    size_t load_stats_size = 0;
    deserializator.unpack_bigint (load_stats_size);
    m_load_stats.resize (load_stats_size);

    for (size_t i = 0; i < load_stats_size; ++i)
      {
	m_load_stats[i].unpack (deserializator);
      }
  }

  size_t
  load_status::get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const
  {
    size_t size = serializator.get_packed_int_size (start_offset); // m_load_client_type
    size += serializator.get_packed_bool_size (size); // m_load_completed
    size += serializator.get_packed_bool_size (size); // m_load_failed
    size += serializator.get_packed_bigint_size (size); // m_load_stats size
    for (const stats &s : m_load_stats)
      {
	size += s.get_packed_size (serializator, size);
      }

    return size;
  }


#define LOADDB_BUFFER_SIZE_LIMIT ((size_t)(((1024 * 1024 * 2) - 1) * 1024LL)) /* (2GB - 1K) */
  std::string
  internal_lob_sidecar_path (const std::string &object_file)
  {
    const std::string object_suffix = "_objects";

    if (object_file.size () >= object_suffix.size ()
	&& object_file.compare (object_file.size () - object_suffix.size (), object_suffix.size (), object_suffix) == 0)
      {
	return object_file.substr (0, object_file.size () - object_suffix.size ()) + INTERNAL_LOB_SIDECAR_SUFFIX;
      }

    return object_file + INTERNAL_LOB_SIDECAR_SUFFIX;
  }

  static int
  internal_lob_sidecar_set_error ()
  {
    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INTERNAL_LOB_SIDECAR, 0);
    return ER_LDR_INTERNAL_LOB_SIDECAR;
  }

  /* Format 2 records the unload-time charset and collation.  CLOB / BLOB keep no per-value charset, so a charset
   * mismatch is refused when the unload holds a LOB value (its bytes would read as other characters). */
  static int
  internal_lob_sidecar_read_charset (std::istream &sidecar_file, std::string &file_charset, const char *&db_charset)
  {
    std::string line;
    std::size_t tab;

    if (!std::getline (sidecar_file, line))
      {
	return internal_lob_sidecar_set_error ();
      }

    tab = line.find ('\t');
    file_charset = (tab == std::string::npos) ? line : line.substr (0, tab);
    db_charset = lang_charset_name (LANG_SYS_CODESET);
    if (file_charset.empty () || db_charset == NULL)
      {
	return internal_lob_sidecar_set_error ();
      }
    return NO_ERROR;
  }

  static int
  internal_lob_sidecar_hex_value (char ch)
  {
    if (ch >= '0' && ch <= '9')
      {
	return ch - '0';
      }
    if (ch >= 'a' && ch <= 'f')
      {
	return ch - 'a' + 10;
      }
    if (ch >= 'A' && ch <= 'F')
      {
	return ch - 'A' + 10;
      }

    return -1;
  }

  static bool
  internal_lob_sidecar_read_field (std::istream &sidecar_file, std::string &field, char delimiter)
  {
    char ch;

    field.clear ();
    while (sidecar_file.get (ch))
      {
	if (ch == delimiter)
	  {
	    return true;
	  }
	field.push_back (ch);
      }

    return !field.empty ();
  }

  static int
  internal_lob_sidecar_parse_entry (std::istream &sidecar_file, const std::shared_ptr<const std::string> &path,
				    int format_version,
				    internal_lob_sidecar_map &sidecar)
  {
    std::string type_field, key_len_field, key, data_len_field, bit_len_field;
    char *endptr = NULL;
    unsigned long key_len;
    long long data_len;
    long long bit_length;
    std::streamoff hex_offset;
    std::streamoff hex_size;
    internal_lob_sidecar_entry entry;

    if (!internal_lob_sidecar_read_field (sidecar_file, type_field, '\t'))
      {
	return sidecar_file.eof () ? NO_ERROR : internal_lob_sidecar_set_error ();
      }
    if (!internal_lob_sidecar_read_field (sidecar_file, key_len_field, '\t')
	|| !internal_lob_sidecar_read_field (sidecar_file, key, '\t')
	|| !internal_lob_sidecar_read_field (sidecar_file, data_len_field, '\t')
	|| !internal_lob_sidecar_read_field (sidecar_file, bit_len_field, '\t'))
      {
	return internal_lob_sidecar_set_error ();
      }

    if (type_field.size () != 1 || (type_field[0] != 'B' && type_field[0] != 'C'))
      {
	return internal_lob_sidecar_set_error ();
      }

    key_len = strtoul (key_len_field.c_str (), &endptr, 10);
    if (endptr == key_len_field.c_str () || *endptr != '\0' || key_len != key.size ())
      {
	return internal_lob_sidecar_set_error ();
      }

    data_len = strtoll (data_len_field.c_str (), &endptr, 10);
    if (endptr == data_len_field.c_str () || *endptr != '\0' || data_len < 0 || data_len > DB_BIGINT_MAX / 2)
      {
	return internal_lob_sidecar_set_error ();
      }

    bit_length = strtoll (bit_len_field.c_str (), &endptr, 10);
    if (endptr == bit_len_field.c_str () || *endptr != '\0' || bit_length < 0)
      {
	return internal_lob_sidecar_set_error ();
      }
    if ((type_field[0] == 'C' && bit_length != 0)
	|| (type_field[0] == 'B' && !internal_lob_is_valid_blob_bit_length ((DB_BIGINT) data_len,
	    (DB_BIGINT) bit_length)))
      {
	return internal_lob_sidecar_set_error ();
      }

    if (format_version >= 2)
      {
	std::string comp_field, stored_len_field;
	long long stored_len;

	if (!internal_lob_sidecar_read_field (sidecar_file, comp_field, '\t')
	    || !internal_lob_sidecar_read_field (sidecar_file, stored_len_field, '\t'))
	  {
	    return internal_lob_sidecar_set_error ();
	  }
	if (comp_field.size () != 1
	    || (comp_field[0] != INTERNAL_LOB_SIDECAR_COMPRESS_NONE && comp_field[0] != INTERNAL_LOB_SIDECAR_COMPRESS_LZ4))
	  {
	    return internal_lob_sidecar_set_error ();
	  }
	stored_len = strtoll (stored_len_field.c_str (), &endptr, 10);
	if (endptr == stored_len_field.c_str () || *endptr != '\0' || stored_len < 0)
	  {
	    return internal_lob_sidecar_set_error ();
	  }
	entry.compression = comp_field[0];
	entry.stored_length = (DB_BIGINT) stored_len;
      }

    hex_offset = sidecar_file.tellg ();
    if (hex_offset < 0)
      {
	return internal_lob_sidecar_set_error ();
      }

    hex_size = (format_version >= 2) ? (std::streamoff) entry.stored_length : (std::streamoff) data_len * 2;
    sidecar_file.seekg (hex_size, std::ios_base::cur);
    if (!sidecar_file.good ())
      {
	return internal_lob_sidecar_set_error ();
      }

    char newline = '\0';
    if (sidecar_file.get (newline))
      {
	if (newline != '\n')
	  {
	    return internal_lob_sidecar_set_error ();
	  }
      }
    else if (!sidecar_file.eof ())
      {
	return internal_lob_sidecar_set_error ();
      }

    entry.type = type_field[0];
    entry.data_length = (DB_BIGINT) data_len;
    entry.bit_length = (DB_BIGINT) bit_length;
    entry.body_offset = hex_offset;
    entry.path = path;

    sidecar[key] = std::move (entry);
    return NO_ERROR;
  }

  int
  load_internal_lob_sidecar (const std::string &object_file_name, internal_lob_sidecar_map &sidecar,
			     bool &sidecar_available)
  {
    std::string path;
    std::string line;
    std::string file_charset;
    const char *db_charset = NULL;
    int format_version = 1;

    sidecar.clear ();
    sidecar_available = false;

    if (object_file_name.empty ())
      {
	return NO_ERROR;
      }

    path = internal_lob_sidecar_path (object_file_name);
    /* as the object file: in the server, the file of the tool's host */
    load_ifstream sidecar_file (path, std::ios::in | std::ios::binary);
    if (!sidecar_file)
      {
	return NO_ERROR;
      }

    if (!std::getline (sidecar_file, line))
      {
	return internal_lob_sidecar_set_error ();
      }
    if (line == INTERNAL_LOB_SIDECAR_MAGIC_V1)
      {
	format_version = 1;
      }
    else if (line == INTERNAL_LOB_SIDECAR_MAGIC_V2)
      {
	format_version = 2;
      }
    else
      {
	return internal_lob_sidecar_set_error ();
      }

    if (format_version >= 2)
      {
	int error = internal_lob_sidecar_read_charset (sidecar_file, file_charset, db_charset);

	if (error != NO_ERROR)
	  {
	    return error;
	  }
      }

    std::shared_ptr<const std::string> shared_path = std::make_shared<const std::string> (path);

    while (!sidecar_file.eof ())
      {
	int error = internal_lob_sidecar_parse_entry (sidecar_file, shared_path, format_version, sidecar);
	if (error != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
      }

    /* only a stored LOB value is read with the unload-time charset; an unload without one loads anywhere */
    if (!sidecar.empty () && db_charset != NULL && file_charset != db_charset)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INTERNAL_LOB_CHARSET_MISMATCH, 2, file_charset.c_str (),
		db_charset);
	sidecar.clear ();
	return ER_LDR_INTERNAL_LOB_CHARSET_MISMATCH;
      }

    sidecar_available = true;
    return NO_ERROR;
  }

  /* Block index of a format-2 body: (first plain byte, block header position) per block, built on an entry's first
   * read so a read can start at any offset (the writer walks the payload end-first); the last decompressed block is
   * cached.  Thread-local: one loader thread reads one entry at a time. */
  struct internal_lob_sidecar_block_index
  {
    std::string path;
    std::streamoff body_offset = -1;
    std::vector<std::pair<DB_BIGINT, std::streamoff>> blocks;	/* plain start -> header position */
    DB_BIGINT cached_block_start = -1;
    std::vector<char> cached_plain;
  };

  static int
  internal_lob_sidecar_read_block_header (std::istream &sidecar_file, std::streamoff pos, int &plain_size,
					  int &compressed_size)
  {
    char header[INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE];

    sidecar_file.seekg (pos, std::ios_base::beg);
    if (!sidecar_file.good ())
      {
	return internal_lob_sidecar_set_error ();
      }
    sidecar_file.read (header, sizeof (header));
    if (sidecar_file.gcount () != (std::streamsize) sizeof (header))
      {
	return internal_lob_sidecar_set_error ();
      }
    plain_size = OR_GET_INT (header);
    compressed_size = OR_GET_INT (header + OR_INT_SIZE);
    if (plain_size <= 0 || plain_size > INTERNAL_LOB_SIDECAR_BLOCK_SIZE || compressed_size <= 0)
      {
	return internal_lob_sidecar_set_error ();
      }
    return NO_ERROR;
  }

  static int
  internal_lob_sidecar_build_block_index (std::istream &sidecar_file, const internal_lob_sidecar_entry &entry,
					  internal_lob_sidecar_block_index &index)
  {
    DB_BIGINT block_start = 0;
    std::streamoff pos = entry.body_offset;

    index.path.clear ();
    index.body_offset = -1;
    index.blocks.clear ();
    index.cached_block_start = -1;
    index.cached_plain.clear ();

    while (block_start < entry.data_length)
      {
	int plain_size;
	int compressed_size;
	int error = internal_lob_sidecar_read_block_header (sidecar_file, pos, plain_size, compressed_size);

	if (error != NO_ERROR)
	  {
	    return error;
	  }
	index.blocks.emplace_back (block_start, pos);
	pos += (std::streamoff) INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE + compressed_size;
	block_start += plain_size;
      }

    index.path = *entry.path;
    index.body_offset = entry.body_offset;
    return NO_ERROR;
  }

  /* One sidecar stream per thread, kept open across calls.  Every LOB value in a batch is read in 64 KB
   * pieces, and opening the file again for each piece dominated the cost; only a path change reopens. A load
   * drops it and the block index when it ends (split ()): a session thread of the server serves the next load,
   * which may read a sidecar written again under the same path. */
  struct internal_lob_sidecar_open_file
  {
    std::string path;
    std::unique_ptr<load_ifstream> file;	/* as the object file: in the server, the file of the tool's host */
    bool opened = false;
  };

  // *INDENT-OFF*
  static thread_local std::unique_ptr<internal_lob_sidecar_open_file> internal_lob_Sidecar_file;
  static thread_local std::unique_ptr<internal_lob_sidecar_block_index> internal_lob_Sidecar_index;
  // *INDENT-ON*

  static void
  internal_lob_sidecar_cache_end (void)
  {
    internal_lob_Sidecar_file.reset ();
    internal_lob_Sidecar_index.reset ();
  }

  static std::istream *
  internal_lob_sidecar_open (const std::string &path, bool &opened)
  {
    opened = false;
    if (internal_lob_Sidecar_file == nullptr)
      {
	try
	  {
	    internal_lob_Sidecar_file.reset (new internal_lob_sidecar_open_file ());
	  }
	catch (const std::bad_alloc &)
	  {
	  }
	if (internal_lob_Sidecar_file == nullptr)
	  {
	    return nullptr;
	  }
      }

    internal_lob_sidecar_open_file &cache = *internal_lob_Sidecar_file;
    if (cache.path != path || !cache.opened)
      {
	cache.file.reset ();
	cache.opened = false;
	cache.path = path;
	try
	  {
	    cache.file.reset (new load_ifstream (path, std::ios::in | std::ios::binary));
	  }
	catch (const std::bad_alloc &)
	  {
	  }
	if (cache.file == nullptr)
	  {
	    return nullptr;
	  }
	cache.opened = (bool) *cache.file;
      }
    else
      {
	cache.file->clear ();	/* a previous read may have left eof/fail set */
      }
    opened = cache.opened;
    return cache.file.get ();
  }

  static int
  internal_lob_sidecar_read_blocks (const internal_lob_sidecar_entry &entry, DB_BIGINT byte_offset, char *buf,
				    int read_size)
  {
    bool opened = false;
    std::istream *sidecar_file_p = internal_lob_sidecar_open (*entry.path, opened);
    std::vector<char> compressed;
    int copied = 0;

    if (!opened)
      {
	return internal_lob_sidecar_set_error ();
      }
    if (internal_lob_Sidecar_index == nullptr)
      {
	try
	  {
	    internal_lob_Sidecar_index.reset (new internal_lob_sidecar_block_index ());
	  }
	catch (const std::bad_alloc &)
	  {
	  }
	if (internal_lob_Sidecar_index == nullptr)
	  {
	    return internal_lob_sidecar_set_error ();
	  }
      }

    std::istream &sidecar_file = *sidecar_file_p;
    internal_lob_sidecar_block_index &index = *internal_lob_Sidecar_index;

    if (index.path != *entry.path || index.body_offset != entry.body_offset)
      {
	int error = internal_lob_sidecar_build_block_index (sidecar_file, entry, index);

	if (error != NO_ERROR)
	  {
	    return error;
	  }
      }

    /* the block whose plain range contains byte_offset */
    auto block = std::upper_bound (index.blocks.begin (), index.blocks.end (), byte_offset,
				   [] (DB_BIGINT offset, const std::pair<DB_BIGINT, std::streamoff> &candidate)
    {
      return offset < candidate.first;
    });
    if (block == index.blocks.begin ())
      {
	return internal_lob_sidecar_set_error ();
      }
    --block;

    while (copied < read_size)
      {
	if (block == index.blocks.end ())
	  {
	    return internal_lob_sidecar_set_error ();
	  }

	const DB_BIGINT block_start = block->first;

	if (index.cached_block_start != block_start)
	  {
	    int plain_size;
	    int compressed_size;
	    int error = internal_lob_sidecar_read_block_header (sidecar_file, block->second, plain_size, compressed_size);

	    if (error != NO_ERROR)
	      {
		return error;
	      }
	    compressed.resize ((std::size_t) compressed_size);
	    sidecar_file.read (compressed.data (), (std::streamsize) compressed_size);
	    if (sidecar_file.gcount () != (std::streamsize) compressed_size)
	      {
		return internal_lob_sidecar_set_error ();
	      }
	    index.cached_block_start = -1;
	    index.cached_plain.resize ((std::size_t) plain_size);
	    if (cubcompress::decompress<cubcompress::LZ4> (compressed.data (), compressed_size, index.cached_plain.data (),
		plain_size) != plain_size)
	      {
		index.cached_plain.clear ();
		return internal_lob_sidecar_set_error ();
	      }
	    index.cached_block_start = block_start;
	  }

	{
	  const int plain_size = (int) index.cached_plain.size ();
	  const int in_block = (int) (byte_offset + copied - block_start);
	  int take = plain_size - in_block;

	  if (in_block < 0 || in_block >= plain_size)
	    {
	      return internal_lob_sidecar_set_error ();
	    }
	  if (take > read_size - copied)
	    {
	      take = read_size - copied;
	    }
	  std::memcpy (buf + copied, index.cached_plain.data () + in_block, (std::size_t) take);
	  copied += take;
	}
	++block;
      }

    return NO_ERROR;
  }

  int
  internal_lob_sidecar_read_raw_chunk (const internal_lob_sidecar_entry &entry, DB_BIGINT byte_offset, char *buf,
				       int buf_size, int *nread)
  {
    std::vector<char> hex_data;
    DB_BIGINT remaining;
    int read_size;

    if (buf == NULL || buf_size < 0 || nread == NULL || byte_offset < 0 || byte_offset > entry.data_length)
      {
	return internal_lob_sidecar_set_error ();
      }
    *nread = 0;
    if (buf_size == 0 || byte_offset == entry.data_length)
      {
	return NO_ERROR;
      }

    remaining = entry.data_length - byte_offset;
    read_size = (remaining > (DB_BIGINT) buf_size) ? buf_size : (int) remaining;
    if (read_size < 0 || read_size > INT_MAX / 2)
      {
	return internal_lob_sidecar_set_error ();
      }

    if (entry.compression == INTERNAL_LOB_SIDECAR_COMPRESS_LZ4)
      {
	int error = internal_lob_sidecar_read_blocks (entry, byte_offset, buf, read_size);

	if (error != NO_ERROR)
	  {
	    return error;
	  }
	*nread = read_size;
	return NO_ERROR;
      }

    bool opened = false;
    std::istream *sidecar_file_p = internal_lob_sidecar_open (*entry.path, opened);
    if (!opened)
      {
	return internal_lob_sidecar_set_error ();
      }
    std::istream &sidecar_file = *sidecar_file_p;

    sidecar_file.seekg (entry.body_offset + (std::streamoff) byte_offset * 2, std::ios_base::beg);
    if (!sidecar_file.good ())
      {
	return internal_lob_sidecar_set_error ();
      }

    hex_data.resize ((std::size_t) read_size * 2);
    sidecar_file.read (hex_data.data (), (std::streamsize) hex_data.size ());
    if (sidecar_file.gcount () != (std::streamsize) hex_data.size ())
      {
	return internal_lob_sidecar_set_error ();
      }

    for (int i = 0; i < read_size; i++)
      {
	int hi = internal_lob_sidecar_hex_value (hex_data[ (std::size_t) i * 2]);
	int lo = internal_lob_sidecar_hex_value (hex_data[ (std::size_t) i * 2 + 1]);
	if (hi < 0 || lo < 0)
	  {
	    return internal_lob_sidecar_set_error ();
	  }
	buf[i] = (char) ((hi << 4) | lo);
      }

    *nread = read_size;
    return NO_ERROR;
  }

  /*
   * internal_lob_make_ref_from_sidecar_entry () - Send one Internal LOB value of batch id to the server and build
   *                                               the slot reference its row will carry.
   *    Frames go end-first, each headed by its byte offset, straight to the batch worker's reverse chunk writer.
   */
  static int
  internal_lob_make_ref_from_sidecar_entry (class_id clsid, batch_id id, const internal_lob_sidecar_entry &entry,
      std::string &ref)
  {
#if defined (SERVER_MODE)
    const int frame_payload_size = 64 * 1024;
    OR_ALIGNED_BUF (INTERNAL_LOB_LOAD_STREAM_FRAME_HEADER_SIZE + 64 * 1024) a_frame;
    char *frame = OR_ALIGNED_BUF_START (a_frame);
    char *payload = frame + INTERNAL_LOB_LOAD_STREAM_FRAME_HEADER_SIZE;
    DB_BIGINT end = entry.data_length;
    INT64 slot = 0;
    OR_ALIGNED_BUF (INTERNAL_LOB_LOAD_STREAM_CONFIG_SIZE) a_config;
    char *config = OR_ALIGNED_BUF_START (a_config);
    char *ptr = config;
    DB_BIGINT logical_length = entry.type == 'B' ? entry.bit_length : entry.data_length;
    INT64 batch_id_value = (INT64) id;
    int error;
    bool abort_stream = false;

    ptr = or_pack_int (ptr, INTERNAL_LOB_LOAD_STREAM_CONFIG_VERSION);
    ptr = or_pack_int (ptr, entry.type == 'B' ? INTERNAL_LOB_STREAM_TYPE_BLOB : INTERNAL_LOB_STREAM_TYPE_CLOB);
    OR_PUT_INT64 (ptr, &entry.data_length);
    ptr += OR_INT64_SIZE;
    OR_PUT_INT64 (ptr, &logical_length);
    ptr += OR_INT64_SIZE;
    ptr = or_pack_int (ptr, (int) clsid);
    OR_PUT_INT64 (ptr, &batch_id_value);
    error = stream_from_init (STREAM_KIND_INTERNAL_LOB_LOAD, config, OR_ALIGNED_BUF_SIZE (a_config));
    if (error != NO_ERROR)
      {
	return error;
      }
    abort_stream = true;

    while (end > 0)
      {
	int size = end > (DB_BIGINT) frame_payload_size ? frame_payload_size : (int) end;
	DB_BIGINT start = end - size;
	INT64 offset_value = (INT64) start;
	int nread = 0;

	error = internal_lob_sidecar_read_raw_chunk (entry, start, payload, size, &nread);
	if (error != NO_ERROR)
	  {
	    goto cleanup;
	  }
	if (nread != size)
	  {
	    error = internal_lob_sidecar_set_error ();
	    goto cleanup;
	  }

	OR_PUT_INT64 (frame, &offset_value);
	error = stream_from_send_data (frame, INTERNAL_LOB_LOAD_STREAM_FRAME_HEADER_SIZE + size);
	if (error != NO_ERROR)
	  {
	    goto cleanup;
	  }

	end = start;
      }

    error = stream_from_end (&slot);
    if (error != NO_ERROR)
      {
	goto cleanup;
      }
    abort_stream = false;

    ref = "^L'";
    ref.push_back (entry.type);
    ref.push_back ('|');
    ref.append (std::to_string ((long long) slot));
    ref.push_back ('\'');
    return NO_ERROR;

cleanup:
    if (abort_stream)
      {
	(void) stream_from_abort ();
      }
    return error;
#else
    /* Unreachable: only the loader of a session gets here.  SA mode goes through ldr_sa_load (), which streams
     * the sidecar payload into heap_internal_lob_insert_stream ().  A new caller needs a streaming path of
     * its own, never a whole-value literal - a 4 GB value cannot be materialized. */
    assert (false);
    (void) clsid;
    (void) id;
    (void) entry;
    (void) ref;
    return internal_lob_sidecar_set_error ();
#endif
  }

  int
  expand_internal_lob_refs (std::string &row, const internal_lob_sidecar_map &sidecar, bool sidecar_available,
			    class_id clsid, batch_id id, bool check_only)
  {
    std::string expanded;
    bool in_quote = false;
    bool in_dquote = false;
    bool changed = false;

    for (size_t pos = 0; pos < row.size (); pos++)
      {
	char ch = row[pos];

	if (in_dquote)
	  {
	    /* the lexer ends a double-quoted string at the next quote; no doubled or escaped quote */
	    expanded.push_back (ch);
	    in_dquote = (ch != '"');
	    continue;
	  }
	if (ch == '"' && !in_quote)
	  {
	    in_dquote = true;
	    expanded.push_back (ch);
	    continue;
	  }

	if (ch == '\'')
	  {
	    if (in_quote && pos + 1 < row.size () && row[pos + 1] == '\'')
	      {
		expanded.append ("''");
		pos++;
		continue;
	      }
	    in_quote = !in_quote;
	    expanded.push_back (ch);
	    continue;
	  }

	if (!in_quote && ch == '^' && pos + 2 < row.size () && (row[pos + 1] == 'L' || row[pos + 1] == 'l')
	    && row[pos + 2] == '\'')
	  {
	    size_t token_start = pos + 3;
	    size_t token_end = row.find ('\'', token_start);
	    if (token_end == std::string::npos)
	      {
		return internal_lob_sidecar_set_error ();
	      }

	    std::string token = row.substr (token_start, token_end - token_start);
	    if (token.size () < 3 || token[1] != '|' || !sidecar_available)
	      {
		return internal_lob_sidecar_set_error ();
	      }

	    char type = token[0];
	    std::string key = token.substr (2);
	    auto found = sidecar.find (key);
	    if (found == sidecar.end () || found->second.type != type)
	      {
		return internal_lob_sidecar_set_error ();
	      }

	    /* check-only stores no row: the reference keeps its sidecar key and no payload is sent */
	    if (check_only)
	      {
		expanded.append (row, pos, token_end + 1 - pos);
		pos = token_end;
		continue;
	      }

	    std::string replacement;
	    int error = internal_lob_make_ref_from_sidecar_entry (clsid, id, found->second, replacement);
	    if (error != NO_ERROR)
	      {
		return error;
	      }
	    expanded.append (replacement);

	    pos = token_end;
	    changed = true;
	    continue;
	  }

	expanded.push_back (ch);
      }

    if (changed)
      {
	row.swap (expanded);
      }

    return NO_ERROR;
  }

  static int
  append_incomplete_row (std::string &batch_buffer, std::string &one_row_buffer, batch_handler &b_handler,
			 class_id &clsid, batch_id &batch_id, int lineno,
			 int &one_row_lineno, int &batch_start_offset, int64_t &batch_rows,
			 const internal_lob_sidecar_map &internal_lob_sidecar, bool internal_lob_sidecar_available,
			 bool check_only)
  {
    int error_code = NO_ERROR;

    assert (one_row_buffer.empty() == false);

    // The content contained in one_row_buffer may not be a complete row.
    // TODO: How about handling errors right away without having to send them to the server?
    if ((one_row_buffer.size() + batch_buffer.size()) >= LOADDB_BUFFER_SIZE_LIMIT)
      {
	error_code = handle_batch (b_handler, clsid, batch_buffer, batch_id, batch_start_offset, batch_rows);
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }
	// Next batch should start from the following line.
	batch_start_offset = lineno - one_row_lineno + 1;
      }

    // the row joins the batch handle_batch will number next; its Internal LOB values are sent to that batch
    error_code = expand_internal_lob_refs (one_row_buffer, internal_lob_sidecar, internal_lob_sidecar_available, clsid,
					   batch_id + 1, check_only);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    batch_buffer.append (one_row_buffer);
    one_row_buffer.clear();
    one_row_lineno = 0;

    return error_code;
  }

  /*
   * gathering_binary_record () - read one record of a binary section into one_row_buffer
   *   return: NO_ERROR, or ER_FAILED when the section is truncated or a block header is damaged, or the record is too
   *           large to be sent to the server, which are reported here; ER_LDR_CORRUPTED_BINARY_RECORD when the end of
   *           records marker is not followed by its new line
   *   object_file(in/out): object file positioned on a record size field
   *   file_end(in): size of the object file, or -1 when it is unknown
   *   lineno(in): line the record is counted as, from 1, for the message of a record too large
   *   class_is_ignored(in): true when the rows of the current class are not loaded
   *   compressed(in): true for a section of OBJECT_FORMAT_BINARY_COMPRESSED, whose records are blocks of rows
   *   format_line_size(in): size of the %format command line which leads every batch of the section
   *   binary_mode(out): set to false once the end of the section has been reached
   *   rows(out): number of rows, and of lines, the record counts as: the row count of a block, one otherwise
   *   one_row_buffer(out): size field and row bytes, left untouched for an ignored class
   *
   * Note: a section holds one length prefixed record per row and is closed by a zero length,
   *       see the BINARY_BLOCK rules in load_lexer.l for the layout. The size field is copied
   *       into one_row_buffer as well, since the scanner of the server needs it to frame the row.
   *
   *       A record of a compressed section is a block of rows, see BIN_BLOCK_HEADER_SIZE, and goes into a batch as
   *       it is, header included: the server decompresses it. The row count of the header is taken as it is, the
   *       scanner checks it against the rows it finds in the block.
   *
   *       The size field is checked against the bytes left in the file before one_row_buffer is sized after it, as
   *       binary_input_has () in load_lexer.l does in SA mode, so that the size field of a truncated or damaged file is
   *       reported as such and does not make loaddb allocate up to LOADDB_BUFFER_SIZE_LIMIT first.
   *
   *       A truncated section and a block header the scanner refuses are reported with the messages and the line the
   *       scanner gives them in SA mode, see the BINARY_BLOCK rules and read_binary_block () in load_lexer.l.
   */
  static int
  gathering_binary_record (load_ifstream &object_file, std::streampos file_end, int lineno, bool class_is_ignored,
			   bool compressed, std::size_t format_line_size, bool &binary_mode, int64_t &rows,
			   std::string &one_row_buffer)
  {
    BIN_REC_SIZE_TYPE binary_length = 0;
    BIN_BLOCK_SIZE_TYPE block_header[3] = { 0, 0, 0 };	/* raw size, row count and checksum of a block */
    std::size_t header_size = sizeof (binary_length);
    std::streampos record_offset = object_file.tellg ();

    static_assert (BIN_BLOCK_HEADER_SIZE == sizeof (binary_length) + sizeof (block_header), "the header of a block");

    rows = 1;

    object_file.read ((char *)&binary_length, sizeof (binary_length));
    if (object_file.gcount() != sizeof (binary_length))
      {
	/* the end of records marker is missing, or a size field is cut */
	report_split_error (LOADDB_MSG_TRUNCATED_BINARY_SECTION, lineno);
	return ER_FAILED;
      }

    if (binary_length == BIN_END_OF_RECORDS)
      {
	/*
	 * The marker and the new line which follows it make one line, see the BINARY_BLOCK rules in
	 * load_lexer.l, so the new line is consumed with it rather than read as an empty text line.
	 */
	if (object_file.get () != '\n')
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_CORRUPTED_BINARY_RECORD, 1, (long long) record_offset);
	    return ER_LDR_CORRUPTED_BINARY_RECORD;
	  }
      }
    else if (compressed)
      {
	object_file.read ((char *) block_header, sizeof (block_header));
	if (object_file.gcount() != sizeof (block_header))
	  {
	    report_split_error (LOADDB_MSG_TRUNCATED_BINARY_SECTION, lineno);
	    return ER_FAILED;
	  }
	if (block_header[1] == 0)
	  {
	    /* a block is never empty */
	    report_split_error (LOADDB_MSG_CORRUPTED_BINARY_BLOCK, lineno);
	    return ER_FAILED;
	  }

	rows = block_header[1];
	header_size = BIN_BLOCK_HEADER_SIZE;
      }

    if (class_is_ignored)
      {
	object_file.seekg (binary_length, std::ios::cur);
	if (binary_length == BIN_END_OF_RECORDS)
	  {
	    binary_mode = false;
	  }
	return NO_ERROR;
      }

    /*
     * A batch is sent to the server in one piece and has to stay under LOADDB_BUFFER_SIZE_LIMIT, see
     * [CBRD-25517]. A record is never split over two batches, so one that does not fit an empty batch,
     * together with the %format command line which leads it, cannot be sent at all. The record is not
     * corrupted, it is only too large for CS mode: SA mode reads the object file itself and has no such
     * limit, so the message points there.
     */
    const std::size_t overhead = 1 + format_line_size + header_size;
    const std::size_t max_record_size = overhead < LOADDB_BUFFER_SIZE_LIMIT ? LOADDB_BUFFER_SIZE_LIMIT - overhead : 0;
    if ((std::size_t) binary_length > max_record_size)
      {
	const char *msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
				 LOADDB_MSG_BINARY_ROW_TOO_LARGE);

	fprintf (stderr, msg_format, lineno, (long long) binary_length, (long long) max_record_size);
	util_log_write_errstr (msg_format, lineno, (long long) binary_length, (long long) max_record_size);
	return ER_FAILED;
      }

    if (binary_length != BIN_END_OF_RECORDS && file_end != std::streampos (-1))
      {
	std::streampos pos = object_file.tellg ();

	if (pos == std::streampos (-1) || pos > file_end || (std::streamoff) binary_length > file_end - pos)
	  {
	    report_split_error (LOADDB_MSG_TRUNCATED_BINARY_SECTION, lineno);
	    return ER_FAILED;
	  }
      }

    one_row_buffer.resize (header_size + binary_length);
    memcpy (&one_row_buffer[0], &binary_length, sizeof (binary_length));
    if (binary_length == BIN_END_OF_RECORDS)
      {
	/*
	 * A section is closed by the end of records marker and by the new line which follows it in
	 * the object file. The grammar needs that new line to complete the line the rows of the
	 * section make up, and a batch can end right here, so it is carried along in the batch
	 * content.
	 */
	one_row_buffer.resize (sizeof (binary_length) + 1);
	one_row_buffer[sizeof (binary_length)] = '\n';
	binary_mode = false;
      }
    else
      {
	if (compressed)
	  {
	    memcpy (&one_row_buffer[sizeof (binary_length)], block_header, sizeof (block_header));
	  }

	object_file.read (&one_row_buffer[header_size], binary_length);
	if (object_file.gcount() != binary_length)
	  {
	    report_split_error (LOADDB_MSG_TRUNCATED_BINARY_SECTION, lineno);
	    return ER_FAILED;
	  }
      }

    return NO_ERROR;
  }


  /* the arguments of the %format command: data format, format version, bit platform and byte order */
#define LOADDB_FORMAT_ARG_COUNT (4)

  /*
   * read_format_command () - read the arguments of a %format command line as the scanner reads them
   *   return: true when the line has its LOADDB_FORMAT_ARG_COUNT arguments, false when the scanner rejects it
   *   line(in): the command line as read from the object file, "%format" included and the new line excluded
   *   args(out): the arguments
   *   rest_is_blank(out): true when only blanks, and a carriage return at the end, follow the last argument
   *
   * Note: see the FORMAT_ARG and BINARY_MODE rules in load_lexer.l: an argument is an unsigned integer up to INT_MAX,
   *       blanks around it are skipped, and the line of a binary format has to end after its last argument. The line
   *       of the text format may go on, as text rows do, so what follows is told apart rather than rejected here.
   */
  static bool
  read_format_command (const std::string &line, int (&args)[LOADDB_FORMAT_ARG_COUNT], bool &rest_is_blank)
  {
    const char *p = line.c_str () + strlen ("%format");

    for (int i = 0; i < LOADDB_FORMAT_ARG_COUNT; i++)
      {
	long long value = 0;

	while (*p == ' ' || *p == '\t')
	  {
	    p++;
	  }

	if (*p < '0' || *p > '9')
	  {
	    return false;
	  }

	for (; *p >= '0' && *p <= '9'; p++)
	  {
	    value = value * 10 + (*p - '0');
	    if (value > INT_MAX)
	      {
		return false;
	      }
	  }

	args[i] = (int) value;
      }

    while (*p == ' ' || *p == '\t')
      {
	p++;
      }

    if (*p == '\r')
      {
	p++;
      }

    rest_is_blank = (*p == '\0');

    return true;
  }

  /*
   * report_split_error () - report a %format command line, or a binary section, which split () cannot go on with
   *   return: void
   *   msg_id(in): message of the failure
   *   lineno(in): line of the command line, or the line the record that failed is counted as, from 1
   *   ...(in): arguments of the message
   *
   * Note: the message is led by the line, as the scanner reports it in SA mode.
   */
  static void
  report_split_error (MSGCAT_LOADDB_MSG msg_id, int lineno, ...)
  {
    const char *line_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_LINE);
    const char *msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, msg_id);
    char msg[1024];
    int len;
    va_list args;

    len = snprintf (msg, sizeof (msg), line_format, lineno);
    if (len < 0 || (std::size_t) len >= sizeof (msg))
      {
	len = 0;
      }

    va_start (args, lineno);
    vsnprintf (msg + len, sizeof (msg) - len, msg_format, args);
    va_end (args);

    fprintf (stderr, "%s", msg);
    util_log_write_errstr ("%s", msg);
  }

  /*
   * prepend_format_command () - start a binary batch with the %format command line
   *   return: void
   *   batch_buffer(in/out): batch content, must be empty
   *   format_string(in): the %format command line of the current class, new line included
   *   first_binary_batch(in/out): true while the very first batch of the binary section is built
   *   batch_start_offset(in/out): line offset the batch is reported with
   *
   * Note: the scanner of a batch always starts in its initial start condition, see init_driver ()
   *       in load_session.cpp, so every batch which carries binary rows has to repeat the %format
   *       command line of its class.
   *
   *       Only the first batch finds that command line at the very position it occupies in the
   *       object file, since split () leaves batch_start_offset on it when the class begins. In
   *       every following batch the command line is injected in front of a row, so it shifts the
   *       rows of the batch by one line and the offset has to be pulled back to compensate.
   */
  static void
  prepend_format_command (std::string &batch_buffer, const std::string &format_string, bool &first_binary_batch,
			  int &batch_start_offset)
  {
    assert (batch_buffer.empty ());

    if (first_binary_batch)
      {
	first_binary_batch = false;
      }
    else
      {
	batch_start_offset--;
      }

    batch_buffer.append (format_string);
  }

  int
  split (int batch_size, const std::string &object_file_name, class_handler &c_handler,
	 batch_handler &b_handler, bool check_only)
  {
    int error_code;
    int64_t batch_rows = 0;
    int lineno = 0;
    int one_row_lineno = 0;
    int batch_start_offset = 0;
    class_id clsid = FIRST_CLASS_ID;
    batch_id batch_id = NULL_BATCH_ID;
    std::string batch_buffer;
    std::string one_row_buffer;
    internal_lob_sidecar_map internal_lob_sidecar;
    bool internal_lob_sidecar_available = false;
    // *INDENT-OFF*
    scope_exit sidecar_cache_end ([] () noexcept { internal_lob_sidecar_cache_end (); });
    // *INDENT-ON*
    bool class_is_ignored = false;
    short single_quote_checker = 0;
    bool  size_over = false;
    /*
     * The command line is kept whole, as the scanner reads it: its arguments may be padded with blanks or leading
     * zeros, and a line the scanner rejects has to reach the server as it is to be reported as in SA mode.
     */
    std::string format_string;
    bool binary_mode = false;
    bool compressed_mode = false;
    bool first_binary_batch = true;
    bool text_row;
    int64_t unit_rows = 1;
#define DEFAULT_STRING_SZ (4096)
#define DEFAULT_ONEROW_BUF_SZ (1024*1024*1) // 1MB
    size_t size_bk = DEFAULT_STRING_SZ;

    if (object_file_name.empty ())
      {
	return ER_FILE_UNKNOWN_FILE;
      }

    load_ifstream object_file (object_file_name, std::fstream::in | std::fstream::binary);
    if (!object_file)
      {
	// file does not exists
	return ER_FILE_UNKNOWN_FILE;
      }

    /* the size of the file, which a record of a binary section is checked against, see gathering_binary_record () */
    std::streampos object_file_end = -1;

    object_file.seekg (0, std::ios::end);
    object_file_end = object_file.tellg ();
    object_file.clear ();
    object_file.seekg (0, std::ios::beg);

    assert (batch_size > 0);

    /* one_row_buffer reuses allocated space.
     * batch_buffer does not reuse allocated space. Instead, it reallocates to the maximum size it used.
     */
    one_row_buffer.reserve (DEFAULT_ONEROW_BUF_SZ);
    batch_buffer.reserve (DEFAULT_STRING_SZ);

    error_code = load_internal_lob_sidecar (object_file_name, internal_lob_sidecar,
					    internal_lob_sidecar_available);
    if (error_code != NO_ERROR)
      {
	object_file.close ();
	return error_code;
      }

    for (std::string line; true; ++lineno, ++one_row_lineno)
      {
	/* a line of text, or a record of a binary section, is one row; a block of a compressed section is more */
	unit_rows = 1;
	text_row = (binary_mode == false);

	if (binary_mode == false)
	  {
	    if (!std::getline (object_file, line))
	      {
		break;
	      }

	    if (single_quote_checker == 0)
	      {
		/* the scanner takes these commands in any case, see load_lexer.l */
		bool is_id_line = starts_with_ignore_case (line, "%id");
		bool is_class_line = starts_with_ignore_case (line, "%class");
		bool is_format = starts_with_ignore_case (line, "%format");

		if (is_id_line || is_class_line)
		  {
		    format_string.clear ();
		    binary_mode = false;
		    if (one_row_buffer.empty() == false)
		      {
			error_code = append_incomplete_row (batch_buffer, one_row_buffer, b_handler, clsid, batch_id,
							    lineno, one_row_lineno, batch_start_offset, batch_rows,
							    internal_lob_sidecar, internal_lob_sidecar_available,
							    check_only);
			if (error_code != NO_ERROR)
			  {
			    object_file.close ();
			    return error_code;
			  }
		      }

		    if (is_class_line)
		      {
			// in case of class line collect remaining for current class
			// and start new batch for the new class

			error_code = handle_batch (b_handler, clsid, batch_buffer, batch_id, batch_start_offset, batch_rows);
			if (error_code != NO_ERROR)
			  {
			    object_file.close ();
			    return error_code;
			  }

			++clsid;
			batch_buffer.reserve (DEFAULT_STRING_SZ);
			size_bk = DEFAULT_STRING_SZ;
		      }

		    // New class so we check if the previous one was ignored.
		    // If so, then we should empty the current batch since we do not send it to the server.

		    line.append ("\n"); // feed lexer with new line
		    batch c_batch (batch_id, clsid, line, lineno, 1);
		    error_code = c_handler (c_batch, class_is_ignored);
		    if (error_code != NO_ERROR)
		      {
			object_file.close ();
			return error_code;
		      }

		    // Next batch should start from the following line.
		    batch_start_offset = lineno + 1;
		    continue;
		  }
		else if (is_format)
		  {
		    int args[LOADDB_FORMAT_ARG_COUNT];
		    int data_format;
		    bool rest_is_blank;

		    /*
		     * The records of a section cannot be told apart unless its data format is known, so a command line
		     * the scanner rejects before it reads the section cannot be left to the server: it is reported here,
		     * with the message the scanner gives in SA mode.
		     */
		    if (!read_format_command (line, args, rest_is_blank))
		      {
			report_split_error (LOADDB_MSG_INVALID_FORMAT_COMMAND, lineno + 1);
			object_file.close ();
			return ER_FAILED;
		      }

		    data_format = args[0];
		    if (data_format == OBJECT_FORMAT_TEXT)
		      {
			/*
			 * The rows which follow are text, as the scanner reads them after this command line, so the
			 * line stays on the text path and goes to the server as a line of its batch.
			 */
			format_string.clear ();
		      }
		    else
		      {
			/* in the order set_ldr_data_format () and the BINARY_MODE rules in load_lexer.l check them */
			if ((args[1] != BIN_FORMAT_VERSION && args[1] != BIN_FORMAT_VERSION_PRE_11_5)
			    || args[2] != binary_format_bit_platform () || args[3] != binary_format_endian ())
			  {
			    report_split_error (LOADDB_MSG_INCOMPATIBLE_BINARY_FORMAT, lineno + 1, args[1],
						args[2], args[3], BIN_FORMAT_VERSION_PRE_11_5,
						BIN_FORMAT_VERSION, binary_format_bit_platform (),
						binary_format_endian ());
			    object_file.close ();
			    return ER_FAILED;
			  }

			if (data_format != OBJECT_FORMAT_BINARY && data_format != OBJECT_FORMAT_BINARY_COMPRESSED)
			  {
			    report_split_error (LOADDB_MSG_UNSUPPORTED_DATA_FORMAT, lineno + 1, data_format);
			    object_file.close ();
			    return ER_FAILED;
			  }

			if (!rest_is_blank)
			  {
			    report_split_error (LOADDB_MSG_INVALID_FORMAT_COMMAND, lineno + 1);
			    object_file.close ();
			    return ER_FAILED;
			  }

			/* the line leads each batch of the section */
			rtrim (line);
			format_string = line + "\n";
			compressed_mode = (data_format == OBJECT_FORMAT_BINARY_COMPRESSED);
			binary_mode = true;
			first_binary_batch = true;
			continue;
		      }
		  }
	      }

	    if (class_is_ignored)
	      {
		assert (single_quote_checker == 0);
		// Skip the remaining lines until we find another class.
		continue;
	      }

	    // check for matching single quotes
	    for (const char &c: line)
	      {
		if (c == '\'')
		  {
		    single_quote_checker ^= 1;
		  }
	      }

	    if (single_quote_checker == 0)
	      {
		// strip trailing whitespace
		rtrim (line);

		if (line.empty ())
		  {
		    continue;
		  }
	      }

	    // it is a line containing row data so append it
	    one_row_buffer.append (line);

	    // since std::getline eats end line character, add it back in order to make loaddb lexer happy
	    one_row_buffer.append ("\n");

	    // it could be that a row is wrapped on the next line,
	    // this means that the row ends on the last line that does not end with '+' (plus) character
	    if (ends_with (line, "+"))
	      {
		continue;
	      }

	    // if single_quote_checker is 1, it means that a single quote was opened but not closed
	    if (single_quote_checker == 1)
	      {
		continue;
	      }
	  }
	else
	  {
	    error_code = gathering_binary_record (object_file, object_file_end, lineno + 1, class_is_ignored,
						  compressed_mode, format_string.size (), binary_mode, unit_rows,
						  one_row_buffer);
	    if (error_code != NO_ERROR)
	      {
		object_file.close ();
		return error_code;
	      }

	    /*
	     * A record counts as one line, whatever bytes it holds, and the end of records marker as
	     * one more; the scanner counts the same way, see the BINARY_BLOCK rules in load_lexer.l.
	     * A block of a compressed section counts as the lines of its rows, so the record takes
	     * them all, and the lines of the row being gathered are those as well.
	     */
	    lineno += (int) (unit_rows - 1);
	    one_row_lineno += (int) (unit_rows - 1);

	    if (class_is_ignored)
	      {
		continue;
	      }

	    if (batch_buffer.empty ())
	      {
		prepend_format_command (batch_buffer, format_string, first_binary_batch, batch_start_offset);
	      }
	  }

	// a row that does not fit closes the current batch first: its Internal LOB values below must reach the
	// worker of the batch the row actually joins
	size_over = (one_row_buffer.size() + batch_buffer.size()) >= LOADDB_BUFFER_SIZE_LIMIT;
	if (size_over)
	  {
	    if (size_bk < batch_buffer.size())
	      {
		size_bk = batch_buffer.size();
	      }

	    error_code = handle_batch (b_handler, clsid, batch_buffer, batch_id, batch_start_offset, batch_rows);
	    if (error_code != NO_ERROR)
	      {
		object_file.close ();
		return error_code;
	      }
	    batch_buffer.reserve (size_bk);
	    // Next batch should start from the first line of this row.
	    batch_start_offset = lineno - one_row_lineno + 1;

	    if (binary_mode && batch_buffer.empty ())
	      {
		prepend_format_command (batch_buffer, format_string, first_binary_batch, batch_start_offset);
	      }
	  }

	// the row joins the batch handle_batch will number next; a binary record holds no reference (unloaddb
	// writes a class with an Internal LOB column as text)
	if (text_row)
	  {
	    error_code = expand_internal_lob_refs (one_row_buffer, internal_lob_sidecar, internal_lob_sidecar_available,
						   clsid, batch_id + 1, check_only);
	    if (error_code != NO_ERROR)
	      {
		object_file.close ();
		return error_code;
	      }
	  }

	batch_buffer.append (one_row_buffer);
	one_row_buffer.clear();
	one_row_lineno = 0;
	batch_rows += unit_rows;

	// check if we have a full batch, which a block of rows can take past batch_size
	if (batch_rows >= batch_size)
	  {
	    if (size_bk < batch_buffer.size())
	      {
		size_bk = batch_buffer.size();
	      }

	    error_code = handle_batch (b_handler, clsid, batch_buffer, batch_id, batch_start_offset, batch_rows);
	    if (error_code != NO_ERROR)
	      {
		object_file.close ();
		return error_code;
	      }
	    batch_buffer.reserve (size_bk);
	    // Next batch should start from the following line.
	    batch_start_offset = lineno + 1;
	  }
      }

    if (one_row_buffer.empty() == false)
      {
	error_code = append_incomplete_row (batch_buffer, one_row_buffer, b_handler, clsid, batch_id,
					    lineno, one_row_lineno, batch_start_offset, batch_rows, internal_lob_sidecar,
					    internal_lob_sidecar_available, check_only);
	if (error_code != NO_ERROR)
	  {
	    object_file.close ();
	    return error_code;
	  }
      }

    // collect remaining rows
    error_code = handle_batch (b_handler, clsid, batch_buffer, batch_id, batch_start_offset, batch_rows);

    object_file.close ();

    return error_code;
  }

  int
  handle_batch (batch_handler &handler, class_id clsid, std::string &batch_content, batch_id &batch_id,
		int64_t line_offset, int64_t &rows)
  {
    if (batch_content.empty ())
      {
	// batch is empty, therefore do nothing and return
	return NO_ERROR;
      }

    batch batch_ (++batch_id, clsid, batch_content, line_offset, rows);
    int error_code = handler (batch_);

    // prepare to start new batch for the class
    batch_content.clear ();
    rows = 0;

    return error_code;
  }

  inline bool
  starts_with_ignore_case (const std::string &str, const char *prefix)
  {
    size_t len = strlen (prefix);

    return str.size () >= len && strncasecmp (str.c_str (), prefix, len) == 0;
  }

  inline bool
  ends_with (const std::string &str, const std::string &suffix)
  {
    return str.size () >= suffix.size () && 0 == str.compare (str.size () - suffix.size (), suffix.size (), suffix);
  }

  inline void
  rtrim (std::string &str)
  {
    str.erase (str.find_last_not_of (" \t\f\v\n\r") + 1);
  }

} // namespace cubload



int
binary_format_bit_platform (void)
{
  return rel_bit_platform ();
}

int
binary_format_endian (void)
{
  const uint32_t probe = 1;

  return (* (const unsigned char *) &probe == 1) ? BIN_FORMAT_ENDIAN_LITTLE : BIN_FORMAT_ENDIAN_BIG;
}

/*
 * binary_block_checksum () - checksum of the raw bytes of a block of a compressed binary section
 *   return: XXH32 of the bytes with seed 0, or BIN_BLOCK_NO_CHECKSUM in a build for Windows
 *   raw(in): raw bytes of the block, the rows as they are before compression
 *   size(in): number of raw bytes
 *
 * Note: Windows is not supported from now on, but a patch of an older release may still be built for it, and its
 *       LZ4 library has no XXH32. The block then goes without a checksum, which a reader takes as nothing to check.
 *       A real checksum of 0 is written as is and is not checked either, which is one block in 2^32.
 */
BIN_BLOCK_SIZE_TYPE
binary_block_checksum (const char *raw, size_t size)
{
#if defined (WINDOWS)
  (void) raw;
  (void) size;
  return BIN_BLOCK_NO_CHECKSUM;
#else
  return (BIN_BLOCK_SIZE_TYPE) XXH32 (raw, size, 0);
#endif
}

/*
 * binary_block_checksum_matches () - check the raw bytes of a block against the checksum of its header
 *   return: false when the block has a checksum and the bytes do not come to it
 *   raw(in): raw bytes of the block, after decompression
 *   size(in): number of raw bytes
 *   checksum(in): checksum field of the block header
 *
 * Note: a block without a checksum, BIN_BLOCK_NO_CHECKSUM, passes. So does every block in a build for Windows, which
 *       has no XXH32 to compute one with.
 */
bool
binary_block_checksum_matches (const char *raw, size_t size, BIN_BLOCK_SIZE_TYPE checksum)
{
#if defined (WINDOWS)
  (void) raw;
  (void) size;
  (void) checksum;
  return true;
#else
  return checksum == BIN_BLOCK_NO_CHECKSUM || binary_block_checksum (raw, size) == checksum;
#endif
}

/*
 * Variable length integer encoding used by the binary object file format.
 *
 * The encoders only handle non negative values. A negative value skips the loop below and is
 * silently truncated to its lowest seven bits, so callers must guarantee the sign themselves.
 *
 * If you need to handle negative numbers, use zigzag encoding.
 * encoding:  (n << 1) ^ (n >> 63)
 * decoding:  (n >> 1) ^ -(n & 1)
 */

int
encode_varint64 (int64_t v, u_char *buf)
{
  int i = 0;
  assert (v >= 0);

  while (v >= 0x80)
    {
      buf[i++] = (u_char) (v & 0x7F) | 0x80;
      v >>= 7;
    }

  buf[i++] = (u_char) (v & 0x7F);
  return i;
}

bool
decode_varint64 (u_char *buf, int buf_sz, int64_t *val_ptr, int *consumed)
{
  int64_t result = 0;
  int shift = 0;

  for (int i = 0; i < buf_sz; i++)
    {
      if (shift >= 64 || (shift == 63 && buf[i] > 1))
	{
	  return false;
	}

      result |= (int64_t) (buf[i] & 0x7F) << shift;
      if ((buf[i] & 0x80) == 0)
	{
	  *val_ptr = result;
	  *consumed = i + 1;
	  return true;
	}

      shift += 7;
    }

  return false;
}

namespace cubload
{
  binary_row_reader::binary_row_reader (const char *row, std::size_t size, int format_version)
    : m_row (row)
    , m_size (size)
    , m_pos (0)
    , m_corrupted (false)
    , m_format_version (format_version)
  {
    //
  }

  int
  binary_row_reader::set_corrupted ()
  {
    return set_corrupted_at (m_pos);
  }

  int
  binary_row_reader::set_corrupted_at (std::size_t offset)
  {
    m_corrupted = true;
    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_CORRUPTED_BINARY_RECORD, 1, (long long) offset);
    return ER_LDR_CORRUPTED_BINARY_RECORD;
  }

  /*
   * next () - read the next column of the row
   *   return: NO_ERROR, or ER_LDR_CORRUPTED_BINARY_RECORD when the row does not follow the layout
   *   col(out): the column, its data points into the row
   */
  int
  binary_row_reader::next (binary_column &col)
  {
    int64_t length = 0;
    int consumed = 0;

    if (m_corrupted || m_pos >= m_size)
      {
	return set_corrupted ();
      }

    col.offset = m_pos;
    col.format_version = m_format_version;

    /* a varint64 takes ten bytes at most */
    std::size_t avail = m_size - m_pos;
    if (avail > 10)
      {
	avail = 10;
      }

    if (!decode_varint64 ((u_char *) (m_row + m_pos), (int) avail, &length, &consumed) || length < 0)
      {
	return set_corrupted ();
      }
    m_pos += consumed;

    if (length == 0)
      {
	/* NULL, there is no type byte */
	col.type = DB_TYPE_NULL;
	col.data = NULL;
	col.size = 0;
	return NO_ERROR;
      }

    /* the length counts the data only, the type byte follows the length and is not in it */
    std::size_t data_size = (std::size_t) (length - 1);
    if (m_pos >= m_size || data_size > m_size - m_pos - 1)
      {
	return set_corrupted ();
      }

    col.type = (DB_TYPE) (unsigned char) m_row[m_pos];
    m_pos++;

    if (col.type == DB_TYPE_NULL || col.type > DB_TYPE_LAST)
      {
	return set_corrupted ();
      }

    if (m_format_version == BIN_FORMAT_VERSION_PRE_11_5)
      {
	/* the NCHAR types that 10.0 ~ 11.4 have are the CHAR types here, see BIN_FORMAT_VERSION_PRE_11_5 */
	if (col.type == DB_TYPE_NCHAR_DEPRECATED)
	  {
	    col.type = DB_TYPE_CHAR;
	  }
	else if (col.type == DB_TYPE_VARNCHAR_DEPRECATED)
	  {
	    col.type = DB_TYPE_VARCHAR;
	  }
      }

    col.data = m_row + m_pos;
    col.size = data_size;
    m_pos += data_size;

    return NO_ERROR;
  }
} // namespace cubload
