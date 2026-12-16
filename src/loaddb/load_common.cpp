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
#include "release_string.h"
#include "intl_support.h"
#include "message_catalog.h"
#include "util_func.h"
#include "utility.h"

#include <climits>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>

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

  static int
  append_incomplete_row (std::string &batch_buffer, std::string &one_row_buffer, batch_handler &b_handler,
			 class_id &clsid, batch_id &batch_id, int lineno,
			 int &one_row_lineno, int &batch_start_offset, int64_t &batch_rows)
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
  split (int batch_size, const std::string &object_file_name, class_handler &c_handler, batch_handler &b_handler)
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

    for (std::string line; true; ++lineno, ++one_row_lineno)
      {
	/* a line of text, or a record of a binary section, is one row; a block of a compressed section is more */
	unit_rows = 1;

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
							    lineno, one_row_lineno, batch_start_offset, batch_rows);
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

	if ((one_row_buffer.size() + batch_buffer.size()) >= LOADDB_BUFFER_SIZE_LIMIT)
	  {
	    size_over = true;
	  }
	else
	  {
	    batch_buffer.append (one_row_buffer);
	    one_row_buffer.clear();
	    one_row_lineno = 0;

	    batch_rows += unit_rows;
	    size_over = false;
	  }

	// check if we have a full batch, which a block of rows can take past batch_size
	if (batch_rows >= batch_size || size_over)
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
	    batch_start_offset =  size_over ?  (lineno - one_row_lineno + 1) : (lineno + 1);
	  }

	if (size_over)
	  {
	    if (one_row_buffer.empty() == false)
	      {
		if (binary_mode && batch_buffer.empty ())
		  {
		    prepend_format_command (batch_buffer, format_string, first_binary_batch, batch_start_offset);
		  }

		batch_buffer.append (one_row_buffer);
		one_row_buffer.clear();
	      }
	    one_row_lineno = 0;
	    batch_rows += unit_rows;
	  }
      }

    if (one_row_buffer.empty() == false)
      {
	error_code = append_incomplete_row (batch_buffer, one_row_buffer, b_handler, clsid, batch_id,
					    lineno, one_row_lineno, batch_start_offset, batch_rows);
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
