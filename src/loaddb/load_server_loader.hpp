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
 * load_server_loader.hpp: Loader server definitions. Updated using design from fast loaddb prototype
 */

#ifndef _LOAD_SERVER_LOADER_HPP_
#define _LOAD_SERVER_LOADER_HPP_

#include "dbtype_def.h"
#include "heap_attrinfo.h"
#include "heap_file.h"
#include "heap_pending_record.hpp"
#include "record_descriptor.hpp"
#include "load_common.hpp"
#include "memory_private_allocator.hpp"
#include "partition_sr.h"

#include <vector>

namespace cubload
{

  // forward declaration
  class session;
  class attribute;
  class class_entry;
  class error_handler;

  class server_class_installer : public class_installer
  {
    public:
      server_class_installer () = delete;
      server_class_installer (session &session, error_handler &error_handler);
      ~server_class_installer () override = default;

      void set_class_id (class_id clsid) override;

      void check_class (const char *class_name, int class_id) override;
      int install_class (const char *class_name) override;
      void install_class (string_type *class_name, class_command_spec_type *cmd_spec) override;

      bool is_class_ignored (const char *classname);
      void to_lowercase_identifier (const char *idname, cubmem::extensible_block &eb);

    private:
      session &m_session;
      error_handler &m_error_handler;

      class_id m_clsid;

      LC_FIND_CLASSNAME locate_class (const char *class_name, OID &class_oid, OID &first_partition_oid);
      LC_FIND_CLASSNAME locate_class_by_name (const char *class_name, OID &class_oid, LOCK lock);
      LC_FIND_CLASSNAME locate_class_for_all_users (const char *class_name, OID &class_oid, LOCK lock);
      int find_partition_root (const OID &class_oid, OID &root_oid);
      int locate_table_of_partition_name (const char *class_name, OID &target_oid, std::string &partition_name);
      int is_repartition_target (const OID &class_oid, const std::string &partition_name, bool &is_listed);
      void register_class_with_attributes (const char *class_name, class_command_spec_type *cmd_spec);
      void get_class_attributes (heap_cache_attrinfo &attrinfo, attribute_type attr_type, or_attribute *&or_attributes,
				 int *n_attributes);
  };

  class server_object_loader : public object_loader
  {
    public:
      server_object_loader () = delete;
      server_object_loader (session &session, error_handler &error_handler);
      ~server_object_loader () override = default;

      void init (class_id clsid) override;
      void destroy () override;

      void start_line (int object_id) override;
      void process_line (constant_type *cons) override;
      void process_binary_line (const string_type *row) override;
      void finish_line () override;
      void flush_records () override;

      std::size_t get_rows_number () override;

    private:
      int process_constant (constant_type *cons, const attribute &attr);

      /*
       * sink_heap - the heap attribute info takes the value.
       *
       * The server side's one destination for a converted value, named to
       * match the two the standalone loader has (ldr_sink_instance () and
       * ldr_sink_class_object () in load_sa_loader.cpp, where the rule the
       * three of them share is written out).
       */
      int sink_heap (const attribute &attr, db_value &val);
      bool report_value_error ();
      int process_generic_constant (constant_type *cons, const attribute &attr, bool is_element);
      int process_internal_lob_constant (constant_type *cons, const attribute &attr);
      int process_collection_constant (constant_type *cons, const attribute &attr);
      int process_binary_value (binary_row_reader &reader, const binary_column &col, const attribute &attr);

      void clear_db_values ();
      db_value &get_attribute_db_value (size_t attr_index);
      int prepare_record (heap_pending_record &record);
      int choose_internal_lob_partition (heap_pending_record &record, int &partition_pos);

      void start_scancache (const OID &class_oid);
      void stop_scancache ();
      void end_scancache (heap_scancache &scancache, const OID &class_oid);

      void start_buckets ();
      void stop_buckets ();
      void insert_records (heap_scancache &scancache, std::vector<heap_pending_record> &records);

      void start_attrinfo (const OID &class_oid);
      void stop_attrinfo ();

      session &m_session;
      error_handler &m_error_handler;
      cubthread::entry *m_thread_ref;

      class_id m_clsid;

      const class_entry *m_class_entry;
      bool m_attrinfo_started;
      heap_cache_attrinfo m_attrinfo;
      std::vector<db_value> m_db_values;
      std::vector<heap_pending_record> m_recdes_collected;
      std::size_t m_retained_bytes;

      bool m_scancache_started;
      heap_scancache m_scancache;

      // private copy of the context of the partitioned class when the target class is that class or one of its
      // partitions; it is loaded for each batch (see init)
      PRUNING_CONTEXT m_pcontext;
      bool m_pcontext_loaded;
      // the target class is a partitioned class, whose rows are routed to its partitions
      bool m_is_partitioned_class;
      // m_is_partitioned_class and the class has a BLOB or CLOB attribute: a row's partition is chosen before its
      // record is built, which stores the Internal LOB values in the LOB file of that partition
      bool m_routes_internal_lobs;
      // the class has a BLOB or CLOB attribute
      bool m_has_internal_lobs;
      // position in m_pcontext of the partition a row is checked against first when it is routed, or -1 (see
      // class_entry::get_first_partition_oid)
      int m_first_partition_pos;

      // the rows of a batch routed to one partition, and the scan cache that inserts them into it
      struct partition_bucket
      {
	OID class_oid;
	HFID hfid;
	bool scancache_started;
	heap_scancache scancache;
	std::vector<heap_pending_record> records;
      };
      // one bucket for each partition, in the order of m_pcontext.partitions; sized once for each batch, so that a
      // started scan cache never moves
      std::vector<partition_bucket> m_buckets;
      // record slots that the arrays of m_buckets hold, used or not; flush_records () frees the arrays
      std::size_t m_bucket_slots;

      std::size_t m_rows;

      /* whether the row being read has had an error reported for it */
      bool m_row_reported;
  };

} // namespace cubload
#endif /* _LOAD_SERVER_LOADER_HPP_ */
