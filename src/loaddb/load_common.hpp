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
 * load_common.hpp - common code used by loader
 */

#ifndef _LOAD_COMMON_HPP_
#define _LOAD_COMMON_HPP_

#include "packable_object.hpp"
#include "dbtype_def.h"
#include "intl_support.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <ios>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "string_opfunc.h"
#if defined (SERVER_MODE)
#include "memory_segment.h"
#endif

#define NUM_LDR_TYPES (LDR_TYPE_MAX + 1)
#define NUM_DB_TYPES (DB_TYPE_LAST + 1)

/* unloaddb's Internal LOB sidecar file: format 1 has a hex body; format 2 (the one written) adds a charset/collation
 * line and stores each body as LZ4 blocks, each [plain size][compressed size][compressed bytes]. */
#define INTERNAL_LOB_SIDECAR_SUFFIX "_lob"
#define INTERNAL_LOB_SIDECAR_MAGIC_V1 "CUBRID_LOB_UNLOAD 1"
#define INTERNAL_LOB_SIDECAR_MAGIC_V2 "CUBRID_LOB_UNLOAD 2"
#define INTERNAL_LOB_SIDECAR_BLOCK_SIZE (1024 * 1024)	/* max plain bytes per block */
#define INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE (OR_INT_SIZE * 2)
#define INTERNAL_LOB_SIDECAR_COMPRESS_NONE 'N'
#define INTERNAL_LOB_SIDECAR_COMPRESS_LZ4 'L'

#include "memory_private_allocator.hpp"

namespace cubload
{

#if defined (SERVER_MODE)
  extern cubmem::heap_id load_current_session_heap_id () noexcept;
#endif

  inline cubmem::heap_id
  load_heap_id () noexcept
  {
#if defined (SERVER_MODE)
    cubmem::heap_id hid = load_current_session_heap_id ();
    return (hid.value != 0) ? hid : shmem_heap_id_unlimited (SHMEM_ID_LOADDB);
#else
    return cubmem::heap_id (0);
#endif
  }

  inline cubmem::heap_id
  load_effective_heap_id (cubmem::heap_id hid) noexcept
  {
#if defined (SERVER_MODE)
    return (hid.value != 0) ? hid : shmem_heap_id_unlimited (SHMEM_ID_LOADDB);
#else
    (void) hid;
    return cubmem::heap_id (0);
#endif
  }

#if defined (SERVER_MODE)
  inline void *
  load_alloc (cubmem::heap_id hid, size_t size)
  {
    return memseg_alloc (load_effective_heap_id (hid).value, size);
  }

  inline void *
  load_realloc (cubmem::heap_id hid, void *ptr, size_t size)
  {
    return memseg_realloc (load_effective_heap_id (hid).value, ptr, size);
  }

  inline void
  load_free (cubmem::heap_id hid, void *ptr) noexcept
  {
    if (ptr != nullptr)
      {
	(void) memseg_free (load_effective_heap_id (hid).value, ptr);
      }
  }

#define load_new(hid, T, ...)       cubmem::alloc_new<T> (cubload::load_effective_heap_id (hid), ##__VA_ARGS__)
#define load_delete(hid, p)         cubmem::alloc_delete (cubload::load_effective_heap_id (hid), (p))
#define load_new_array(hid, T, n)   cubmem::alloc_new_array<T> (cubload::load_effective_heap_id (hid), (n))
#define load_delete_array(hid, p)   cubmem::alloc_delete_array (cubload::load_effective_heap_id (hid), (p))
#else /* !SERVER_MODE */
  inline void *
  load_alloc (cubmem::heap_id, size_t size)
  {
    return std::malloc (size);
  }

  inline void *
  load_realloc (cubmem::heap_id, void *ptr, size_t size)
  {
    return std::realloc (ptr, size);
  }

  inline void
  load_free (cubmem::heap_id, void *ptr) noexcept
  {
    std::free (ptr);
  }

#define load_new(hid, T, ...)       new T (__VA_ARGS__)
#define load_delete(hid, p)         delete (p)
#define load_new_array(hid, T, n)   new T[n] ()
#define load_delete_array(hid, p)   delete[] (p)
#endif /* !SERVER_MODE */

  using load_str = cubmem::string;
  template <typename T>
  using load_vec = cubmem::vector<T>;
  template <typename K, typename V, typename Cmp = std::less<K>>
  using load_map = cubmem::map<K, V, Cmp>;
  template <typename T, typename Cmp = std::less<T>>
  using load_set = cubmem::set<T, Cmp>;
  using load_str_hash = std::hash<cubmem::string>;
  template <typename K, typename V, typename Hash = std::hash<K>, typename Eq = std::equal_to<K>>
  using load_umap = cubmem::unordered_map<K, V, Hash, Eq>;

  using batch_id = int64_t;
  using class_id = int;

  const class_id NULL_CLASS_ID = 0;
  const batch_id NULL_BATCH_ID = 0;
  const class_id FIRST_CLASS_ID = 1;
  const batch_id FIRST_BATCH_ID = 1;

  class batch : public cubpacking::packable_object
  {
    public:
      batch ();
      batch (batch_id id, class_id clsid, load_str &content, int64_t line_offset, int64_t rows);

      batch (batch &&other) noexcept; // MoveConstructible
      batch &operator= (batch &&other) noexcept; // MoveAssignable

      batch (const batch &copy) = delete; // Not CopyConstructible
      batch &operator= (const batch &copy) = delete; // Not CopyAssignable

      batch_id get_id () const;
      class_id get_class_id () const;
      int64_t get_line_offset () const;
      const load_str &get_content () const;
      int64_t get_rows_number () const;

      void pack (cubpacking::packer &serializator) const override;
      void unpack (cubpacking::unpacker &deserializator) override;
      size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    private:
      batch_id m_id;
      class_id m_clsid;
      load_str m_content;
      int64_t m_line_offset;
      int64_t m_rows;
  };

  using batch_handler = std::function<int64_t (const batch &)>;
  using class_handler = std::function<int64_t (const batch &, bool &)>;

  struct internal_lob_sidecar_entry
  {
    char type = '\0';
    DB_BIGINT data_length = 0;      /* payload bytes after decompression */
    DB_BIGINT bit_length = -1;
    std::streamoff body_offset = 0; /* first body byte: hex digits in format 1, blocks in format 2 */
    DB_BIGINT stored_length = 0;    /* bytes the body occupies in the file (format 2 only) */
    char compression = INTERNAL_LOB_SIDECAR_COMPRESS_NONE; /* format 1 hex; format 2 LZ4 */
    std::shared_ptr<const load_str> path;	/* one sidecar file name shared by all of its entries */
  };

  using internal_lob_sidecar_map = load_umap<load_str, internal_lob_sidecar_entry, load_str_hash>;

  int load_internal_lob_sidecar (const load_str &object_file_name, internal_lob_sidecar_map &sidecar,
				 bool &sidecar_available);
  int internal_lob_sidecar_read_raw_chunk (const internal_lob_sidecar_entry &entry, DB_BIGINT byte_offset, char *buf,
      int buf_size, int *nread);

  /*
   * loaddb executables command line arguments
   */
  struct load_args : public cubpacking::packable_object
  {
    load_args ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int parse_ignore_class_file ();

    load_str volume;
    load_str input_file;
    load_str user_name;
    load_str password;
    bool syntax_check;
    bool load_only;
    int estimated_size;
    bool verbose;
    bool disable_statistics;
    int periodic_commit;
    bool verbose_commit;
    bool no_oid_hint;
    load_str schema_file;
    load_str index_file;
    load_str trigger_file;
    load_str object_file;
    load_str error_file;
    bool ignore_logging;
    bool compare_storage_order;
    load_str table_name;
    load_str ignore_class_file;
    load_vec<load_str> ignore_classes;
    load_vec<int> m_ignored_errors;
    static const int PERIODIC_COMMIT_DEFAULT_VALUE = 10240;
    bool no_user_specified_name;
    load_str schema_file_list;
    bool cs_mode;
    // --repartitioning: a row named after a partition, or after a missing partition, is loaded into the table of
    // the target database that holds it (see server_class_installer::locate_class and ldr_find_class)
    bool repartitioning;
    // the tables --repartitioning applies to, by the names the target database gives them
    load_vec<load_str> repartition_tables;
    // the partition names (<table>__p__<partition>) of the object file --repartitioning applies to, each named after
    // the class of the target database its table part names; with repartition_tables empty too, it applies to all
    load_vec<load_str> repartition_partitions;
  };

  /*
   * These are the "types" of strings that the lexer recognizes.  The
   * loader can specialize on each type.
   * These values are used to set up a vector of type setting functions, based
   * on information about each attribute parsed in the %CLASS line.
   * The setter functions are invoked using the enumerated type as an index into
   * the function vector. This gives us a significant saving when processing
   * values in the instance line, over the previous loader.
   */

  enum data_type
  {
    LDR_NULL,
    LDR_INT,
    LDR_STR,
    LDR_NUMERIC,                 /* Default real */
    LDR_DOUBLE,                  /* Reals specified with scientific notation, 'e', or 'E' */
    LDR_FLOAT,                   /* Reals specified with 'f' or 'F' notation */
    LDR_OID,                     /* Object references */
    LDR_CLASS_OID,               /* Class object reference */
    LDR_DATE,
    LDR_TIME,
    LDR_TIMESTAMP,
    LDR_TIMESTAMPLTZ,
    LDR_TIMESTAMPTZ,
    LDR_COLLECTION,
    LDR_ELO_INT,                 /* Internal ELO's */
    LDR_ELO_EXT,                 /* External ELO's */
    LDR_SYS_USER,
    LDR_SYS_CLASS,               /* This type is not allowed currently. */
    LDR_MONETARY,
    LDR_BSTR,                    /* Binary bit strings */
    LDR_XSTR,                    /* Hexidecimal bit strings */
    LDR_DATETIME,
    LDR_DATETIMELTZ,
    LDR_DATETIMETZ,
    LDR_JSON,
    LDR_INTERNAL_LOB_REF,

    LDR_TYPE_MAX = LDR_INTERNAL_LOB_REF
  };

  /*
   * attribute_type
   *
   * attribute type identifiers for ldr_act_restrict_attributes().
   * These attributes are handled specially since there modify the class object
   * directly.
   */

  enum attribute_type
  {
    LDR_ATTRIBUTE_ANY = 0,
    LDR_ATTRIBUTE_SHARED,
    LDR_ATTRIBUTE_CLASS,
    LDR_ATTRIBUTE_DEFAULT
  };

  enum interrupt_type
  {
    LDR_NO_INTERRUPT,
    LDR_STOP_AND_ABORT_INTERRUPT,
    LDR_STOP_AND_COMMIT_INTERRUPT
  };

  struct string_type
  {
    string_type ();
    string_type (char *val, std::size_t size, bool need_free_val);
    ~string_type ();

    void destroy ();
    void destroy (cubmem::heap_id heap_id);

    string_type *next;
    string_type *last;
    char *val;
    size_t size;
    bool need_free_val;
  };

  struct constructor_spec_type
  {
    constructor_spec_type () = delete;
    constructor_spec_type (string_type *id_name, string_type *arg_list);
    ~constructor_spec_type () = default;

    string_type *id_name;
    string_type *arg_list;
  };

  struct class_command_spec_type
  {
    class_command_spec_type () = delete;
    class_command_spec_type (int attr_type, string_type *attr_list, constructor_spec_type *ctor_spec);
    ~class_command_spec_type () = default;

    attribute_type attr_type;
    string_type *attr_list;
    constructor_spec_type *ctor_spec;
  };

  struct constant_type
  {
    constant_type ();
    constant_type (data_type type, void *val);
    ~constant_type () = default;

    constant_type *next;
    constant_type *last;
    void *val;
    data_type type;
  };

  struct object_ref_type
  {
    object_ref_type () = delete;
    object_ref_type (string_type *class_id, string_type *class_name);
    ~object_ref_type () = default;

    string_type *class_id;
    string_type *class_name;
    string_type *instance_number;
  };

  struct monetary_type
  {
    monetary_type () = delete;
    monetary_type (string_type *amount, int currency_type);
    ~monetary_type () = default;

    string_type *amount;
    int currency_type;
  };

  /*
   * text_token - one value's text, taken out of the parse tree
   *
   * Note:
   *    LDR_COLLECTION, LDR_OID and LDR_CLASS_OID do not carry text - they are
   *    the caller's own business - and a token built from one of those is
   *    empty, as is one built from LDR_NULL.
   *
   *    The text points into the parse tree, except for LDR_MONETARY which has
   *    to be assembled, so a token must not outlive the constant it came from.
   */
  class text_token
  {
    public:
      explicit text_token (const constant_type *cons);
      ~text_token ();

      text_token (const text_token &) = delete;
      text_token &operator= (const text_token &) = delete;

      const char *text () const
      {
	return m_text;
      }

      size_t size () const
      {
	return m_size;
      }

    private:
      const char *m_text;
      size_t m_size;

      // for monetary, if the assembled text did not fit in m_buf, then m_heap is allocated and used instead
      cubmem::heap_id m_heap_id;
      char *m_heap;			/* set only when the assembled text did not fit m_buf */
      // numeric size(amount's digits) + grammar currency symbol(the longest ISO currency escape) + string terminator
      char m_buf[NUM_BUF_SIZE + 3 + 1];
  };

  struct stats : public cubpacking::packable_object
  {
    int64_t rows_committed; // equivalent of 'last_commit' from SA_MODE
    std::atomic<int64_t> current_line;
    int64_t last_committed_line;
    int rows_failed; // // equivalent of 'errors' from SA_MODE
    load_str error_message;
    load_str log_message;

    // Default constructor
    stats ();
    // Copy constructor
    stats (const stats &copy);
    // Assignment operator
    stats &operator= (const stats &other);

    void clear ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;
  };

  class load_status : public cubpacking::packable_object
  {
    public:
      load_status ();
      load_status (int load_client_type, bool is_load_completed, bool is_session_failed, load_vec<stats> &load_stats);

      load_status (load_status &&other) noexcept;
      load_status &operator= (load_status &&other) noexcept;

      load_status (const load_status &copy) = delete; // Not CopyConstructible
      load_status &operator= (const load_status &copy) = delete; // Not CopyAssignable

      int get_load_client_type ();
      bool is_load_completed ();
      bool is_load_failed ();
      load_vec<stats> &get_load_stats ();

      void pack (cubpacking::packer &serializator) const override;
      void unpack (cubpacking::unpacker &deserializator) override;
      size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    private:
      int m_load_client_type;	/* ADMIN_LOADDB_COMPAT_UNDER_11_2 or ADMIN_LOADDB_COMPAT_UNDER_11_4 or LOADDB_UTILITY */
      bool m_load_completed;
      bool m_load_failed;
      load_vec<stats> m_load_stats;
  };

  /*
   * cubload::class_installer
   *
   * description
   *
   * how to use
   */
  class class_installer
  {
    public:
      virtual ~class_installer () = default; // Destructor

      /*
       * Function set class_id for class installer instance
       *
       *    return: void
       *    clsid(in): generated id of the class
       */
      virtual void set_class_id (class_id clsid) = 0;

      /*
       * Function to check a class, it is called when a line of the following form "%id foo 42" is reached
       *    in loaddb object file (where class_name will be "foo" and class_id will be 42)
       *
       *    return: void
       *    class_name(in): name of the class
       *    class_id(in)  : id of the class from the object file
       */
      virtual void check_class (const char *class_name, int class_id) = 0;

      /*
       * Function to set up a class and class attributes list. Should be used when loaddb object file doesn't contain
       *     a %class line but instead "-t TABLE or --table=TABLE" parameter was passed to loaddb executable
       *     In this case class attributes list and their order will be fetched from class schema representation
       *
       *    return: NO_ERROR in case of success or error code otherwise
       *    class_name(in): name of the class pass to loaddb executable
       */
      virtual int install_class (const char *class_name) = 0;

      /*
       * Function to set up a class, class attributes and class constructor. It is called when a line of the following
       *    form "%class foo (id, name)" is reached in loaddb object file
       *
       *    return: void
       *    class_name(in): loader string type which contains name of the class
       *    cmd_spec(in)  : class command specification which contains
       *                        attribute list and class constructor specification
       */
      virtual void install_class (string_type *class_name, class_command_spec_type *cmd_spec) = 0;
  };

  /*
   * cubload::object_loader
   *
   * description
   *    A pure virtual class that serves as an interface for inserting rows by the loaddb. Currently there are two
   *    implementations of this class: server loader and client loader.
   *        * server_object_loader: A object loader that is running on the cub_server on multi-threaded environment
   *        * sa_object_loader    : Contains old loaddb code base and is running
   *                                on SA mode (single threaded environment)
   *
   * how to use
   *    Loader is used by the cubload::driver, which later is passed to the cubload::parser. The parser class will then
   *    call specific functions on different grammar rules.
   */
  class object_loader
  {
    public:
      virtual ~object_loader () = default; // Destructor

      /*
       * Function to initialize object loader instance
       *
       *    return: void
       *    clsid(in): generated id of the class
       */
      virtual void init (class_id clsid) = 0;

      /*
       * Destroy function called when loader grammar reached the end of the loaddb object file
       */
      virtual void destroy () = 0;

      /*
       * Function called by the loader grammar before every line with row data from loaddb object file.
       *
       *    return: void
       *    object_id(in): id of the referenced object instance
       */
      virtual void start_line (int object_id) = 0;

      /*
       * Process and inserts a row. constant_type contains the value and the type for each column from the row.
       *
       *    return: void
       *    cons(in): array of constants
       */
      virtual void process_line (constant_type *cons) = 0;

      /*
       * Process and inserts a row of a binary section. The row holds the raw attribute values the way
       * unloaddb --data-format wrote them, see binary_row_reader below for the layout.
       *
       *    return: void
       *    row(in): bytes of one row, the record size field excluded
       */
      virtual void process_binary_line (const string_type *row) = 0;

      /*
       * Called after process_line, should implement login for cleaning up data after insert if required.
       */
      virtual void finish_line () = 0;

      virtual void flush_records () = 0;

      virtual std::size_t get_rows_number () = 0;
  };

///////////////////// common global functions /////////////////////

  /*
   * Splits a loaddb object file into batches of a given size.
   *
   *    return: NO_ERROR in case of success or ER_FAILED if file does not exists
   *    batch_size(in)      : batch size
   *    object_file_name(in): loaddb object file name (absolute path is required)
   *    c_handler(in)       : a function for handling/process a %class or %id line from object file
   *    b_handler(in)       : a function for handling/process a batch of objects
   *    check_only(in)      : --data-file-check-only: Internal LOB references are checked, their payload is not sent
   */
  int split (int batch_size, const load_str &object_file_name, class_handler &c_handler,
	     batch_handler &b_handler, bool check_only);

} // namespace cubload

// alias declaration for legacy C files
using load_stats = cubload::stats;
using load_status = cubload::load_status;

#define IS_OLD_GLO_CLASS(class_name)                    \
	 (strncasecmp ((class_name), "glo", MAX(strlen(class_name), 3)) == 0      || \
	  strncasecmp ((class_name), "glo_name", MAX(strlen(class_name), 8)) == 0  || \
	  strncasecmp ((class_name), "glo_holder", MAX(strlen(class_name), 10)) == 0)


/*
 * Binary object file format, shared by unloaddb (writer) and loaddb (reader).
 * A binary section holds one length prefixed record per row and is closed by a zero length.
 * The size field is written in host byte order.
 */
typedef uint32_t BIN_REC_SIZE_TYPE;
#define BIN_END_OF_RECORDS  (0)
/* the largest row the size field can describe */
#define BIN_MAX_RECORD_SIZE ((int64_t) UINT32_MAX)

/*
 * A binary section of OBJECT_FORMAT_BINARY_COMPRESSED holds its rows in blocks compressed with LZ4:
 *
 *   [uint32 stored size][uint32 raw size][uint32 row count][uint32 checksum][stored size bytes]
 *   ... more blocks ...
 *   [uint32 0]'\n'                <- BIN_END_OF_RECORDS in place of the stored size, as in OBJECT_FORMAT_BINARY
 *
 * The raw bytes of a block are whole rows laid out as OBJECT_FORMAT_BINARY lays them out, [uint32 row size][row],
 * row count of them; a row never spans two blocks. A block is cut once its raw bytes reach BIN_BLOCK_RAW_SIZE, so a
 * row larger than that has a block of its own. The stored bytes are the LZ4 block format (LZ4_compress_* and
 * LZ4_decompress_safe ()), or the raw bytes as they are when the stored size equals the raw size, which is the case
 * for a block LZ4 cannot make smaller.
 *
 * The checksum is XXH32 (seed 0) of the raw bytes, so it covers the stored bytes, the header and the decompression
 * alike; a reader compares it once the block is decompressed. BIN_BLOCK_NO_CHECKSUM (0) means the writer had no XXH32
 * and the reader does not check: a build for Windows writes it, since the LZ4 library it links has no XXH32 to offer,
 * and does not check either. See binary_block_checksum ().
 *
 * The rows of a block count as row count lines, one per row as in OBJECT_FORMAT_BINARY, so line numbers are the same
 * in both formats. split () in load_common.cpp cuts batches on block boundaries and reads the row count from the
 * header to count them without decompressing.
 *
 * A block is the unit of compression rather than a row: a row is too short for LZ4 to find repeated bytes in it,
 * those repeat between the rows. 64KB is the window of LZ4, a larger block hardly compresses better.
 */
typedef uint32_t BIN_BLOCK_SIZE_TYPE;
#define BIN_BLOCK_HEADER_SIZE (4 * sizeof (BIN_BLOCK_SIZE_TYPE))
#define BIN_BLOCK_NO_CHECKSUM (0)
#define BIN_BLOCK_RAW_SIZE    (64 * 1024)
/* the largest raw block, LZ4_MAX_INPUT_SIZE of lz4.h: a block larger than that cannot be compressed or decompressed */
#define BIN_MAX_BLOCK_RAW_SIZE ((int64_t) 0x7E000000)
/* the largest row a compressed section holds, which is the largest raw block with its row size field in it */
#define BIN_MAX_COMPRESSED_RECORD_SIZE (BIN_MAX_BLOCK_RAW_SIZE - (int64_t) sizeof (BIN_REC_SIZE_TYPE))
/*
 * LZ4 never makes a block smaller than 1/255 of its raw bytes: a match costs a token and an offset, and a byte more
 * for every 255 bytes of its length. A stored size below that of the raw size comes from a broken header.
 */
#define BIN_LZ4_MAX_RATIO (255)

/*
 * A NUMERIC value is written field by field, so that the size and the layout of the in-memory buffer
 * (DB_NUMERIC_BUF_SIZE, the sign held apart from the digits) stay out of the file:
 *
 *   [int precision][int scale][1 byte flags][1 byte length][length bytes of the magnitude]
 *
 * The magnitude is an unsigned big-endian integer without its leading zero bytes, so zero has a
 * length of 0. A reader right-aligns it in a buffer of its own size.
 */
#define UNLOAD_RAW_NUMERIC_HEADER_SIZE (sizeof (int) + sizeof (int) + 1 + 1)
#define UNLOAD_RAW_NUMERIC_NEGATIVE    (0x02)
#define UNLOAD_RAW_NUMERIC_FLOATING    (0x01)
#define UNLOAD_RAW_NUMERIC_FLAGS       (UNLOAD_RAW_NUMERIC_NEGATIVE | UNLOAD_RAW_NUMERIC_FLOATING)

/* a NUMERIC of BIN_FORMAT_VERSION_PRE_11_5: [int precision][int scale][the 16 byte two's complement buffer] */
#define UNLOAD_RAW_NUMERIC_PRE_11_5_BUF_SIZE (16)
#define UNLOAD_RAW_NUMERIC_PRE_11_5_SIZE     (sizeof (int) + sizeof (int) + UNLOAD_RAW_NUMERIC_PRE_11_5_BUF_SIZE)

/*
 * A MONETARY value is written field by field as well, rather than as DB_MONETARY, whose padding
 * would put bytes of no meaning into the file:
 *
 *   [double amount][int currency (DB_CURRENCY)]
 */
#define UNLOAD_RAW_MONETARY_SIZE (sizeof (double) + sizeof (int))

/*
 * A TIMESTAMPTZ or DATETIMETZ value leads with a kind byte, since its TZ_ID is not always
 * self-contained:
 *
 *   [UNLOAD_RAW_TZ_RAW][DB_TIMESTAMP | DB_DATE DB_TIME][TZ_ID]   an offset TZ_ID (+09:00)
 *   [UNLOAD_RAW_TZ_TEXT][the value as the text form writes it]     a geographic TZ_ID (Asia/Seoul)
 *
 * An offset TZ_ID holds the offset itself and means the same to every build. A geographic one
 * holds indexes into the timezone library (libcubrid_timezones), which differ between libraries
 * built from different tzdata, so the value goes by its zone name instead and the reader looks the
 * name up in its own library, as loading the text form does.
 */
#define UNLOAD_RAW_TZ_RAW      (0)
#define UNLOAD_RAW_TZ_TEXT     (1)
/* the longest text a geographic value is written as: a date, a time, a zone name and its abbreviation */
#define UNLOAD_RAW_TZ_TEXT_MAX (256)

/* a BIT or VARBIT value is written as its length in bits followed by the bytes holding the bits */
#define UNLOAD_RAW_BIT_LENGTH_SIZE (sizeof (int))

typedef enum
{
  OBJECT_FORMAT_TEXT = 0,
  OBJECT_FORMAT_BINARY,
  OBJECT_FORMAT_BINARY_COMPRESSED,	/* the rows of OBJECT_FORMAT_BINARY in LZ4 blocks, see BIN_BLOCK_HEADER_SIZE */
  OBJECT_FORMAT_LAST
} OBJECT_DATA_FORMAT;

/*
 * The "%format" command line of a class carries, next to the data format itself, the three
 * properties a reader needs to decide whether it can read the binary section that follows:
 *
 *   %format <data format> <format version> <bit platform> <byte order>
 *
 * The format version identifies the encoding of the binary section, not the release that wrote
 * it. unloaddb and loaddb move values through DB_VALUE rather than through disk images, so the
 * disk compatibility level of the release says nothing about it: a release may change its disk
 * image and keep this encoding, or the other way around. Bump BIN_FORMAT_VERSION whenever the
 * bytes written for any type change, and keep the reader able to decode every earlier version.
 * A reader refuses a version newer than its own.
 *
 * Fixed size values are still written in host byte order, so the bit platform and the byte order
 * must match those of the reader.
 *
 * The first version is 3 rather than 1, to leave room for a backport of this format to an earlier
 * release: a backport to 10.0 ~ 11.4 writes 2. An earlier release writes what its own DB_VALUE
 * holds, so it is the reader of the later release that understands the earlier version, not the
 * other way around.
 *
 * BIN_FORMAT_VERSION_PRE_11_5 is the version a backport to 10.0 ~ 11.4 writes. Those releases lay
 * out every value the same way, and differ from BIN_FORMAT_VERSION in two points only:
 *   - NUMERIC: [int precision][int scale][UNLOAD_RAW_NUMERIC_PRE_11_5_BUF_SIZE bytes of the buffer],
 *     the buffer being a two's complement big-endian integer (CBRD-26006 changed it to a magnitude
 *     with the sign apart, and added the floating NUMERIC)
 *   - NCHAR and VARNCHAR columns, of DB_TYPE_NCHAR and DB_TYPE_VARNCHAR, are read as CHAR and
 *     VARCHAR, the way the text form reads N'...' (CBRD-24156 retired those types)
 */
#define BIN_FORMAT_VERSION          (3)
#define BIN_FORMAT_VERSION_PRE_11_5 (2)

#define BIN_FORMAT_ENDIAN_LITTLE (0)
#define BIN_FORMAT_ENDIAN_BIG    (1)

extern int binary_format_bit_platform (void);
extern int binary_format_endian (void);
extern BIN_BLOCK_SIZE_TYPE binary_block_checksum (const char *raw, size_t size);
extern bool binary_block_checksum_matches (const char *raw, size_t size, BIN_BLOCK_SIZE_TYPE checksum);


extern int encode_varint64 (int64_t v, u_char *buf);
extern bool decode_varint64 (u_char *buf, int buf_sz, int64_t *val_ptr, int *consumed);

namespace cubload
{
  /*
   * binary_column - one value of a row of a binary section
   *
   *    type is DB_TYPE_NULL for a NULL value, which carries no bytes. A collection is a column of its
   *    own, whose bytes hold the number of elements as an int, and the elements follow it as the next
   *    columns of the row. See binary_row_reader for the whole layout.
   */
  struct binary_column
  {
    DB_TYPE type;
    const char *data;
    std::size_t size;
    std::size_t offset;		/* offset of the column in the row, for error messages */
    int format_version;		/* BIN_FORMAT_VERSION or an earlier one, which decides how to read data */
  };

  /*
   * binary_row_reader - walks the columns of one row of a binary section
   *
   *    A row is the sequence of its attribute values, each of them written by binary_print () in
   *    src/executables/unload_object_file.c as
   *
   *      [varint64 (size + 1)][db type, 1 byte][size bytes of raw data]
   *
   *    where a varint of zero, a single 0x00 byte, stands for NULL and has no type byte.
   *
   *    A row that does not follow the layout is corrupted. next () then sets
   *    ER_LDR_CORRUPTED_BINARY_RECORD, and every later call fails the same way: a column boundary that
   *    was lost cannot be found again, so nothing behind it can be read. A caller that finds the layout
   *    broken itself, the elements of a collection, marks the row with set_corrupted_at () likewise, so
   *    that what follows is not read as the next attributes.
   *
   *    The format version of the section, from its "%format" line, goes with every column so that
   *    the data can be read the way that version wrote it. See BIN_FORMAT_VERSION.
   */
  class binary_row_reader
  {
    public:
      binary_row_reader (const char *row, std::size_t size, int format_version);

      bool has_more () const
      {
	return !m_corrupted && m_pos < m_size;
      }

      bool is_corrupted () const
      {
	return m_corrupted;
      }

      int next (binary_column &col);

      /* mark the row as corrupted at the offset given, and set ER_LDR_CORRUPTED_BINARY_RECORD for it */
      int set_corrupted_at (std::size_t offset);

    private:
      int set_corrupted ();

      const char *m_row;
      std::size_t m_size;
      std::size_t m_pos;
      bool m_corrupted;
      int m_format_version;
  };
} // namespace cubload

#endif /* _LOAD_COMMON_HPP_ */
