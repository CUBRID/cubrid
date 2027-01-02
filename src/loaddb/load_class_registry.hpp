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
 * load_class_registry.hpp - class registry for server loaddb
 */

#ifndef _LOAD_CLASS_REGISTRY_HPP_
#define _LOAD_CLASS_REGISTRY_HPP_

#include "load_common.hpp"
#include "object_representation_sr.h"
#include "storage_common.h"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace cubload
{

  class attribute
  {
    public:
      attribute () = delete; // Not DefaultConstructible
      attribute (const load_str &name, std::size_t index, const or_attribute *repr);
      attribute (const load_str &name, std::size_t index, const tp_domain *domain, bool is_not_null,
		 int repr_id);

      attribute (attribute &&other) = delete; // Not MoveConstructible
      attribute (const attribute &copy) = delete; // Not CopyConstructible

      attribute &operator= (attribute &&other) = delete; // Not MoveAssignable
      attribute &operator= (const attribute &copy) = delete; // Not CopyAssignable

      const char *get_name () const;
      std::size_t get_index () const;
      const tp_domain &get_domain () const;
      bool is_not_null () const;
      int get_repr_id () const;

    private:
      const load_str m_name;
      const std::size_t m_index;
      const tp_domain *m_domain;
      const bool m_is_not_null;
      const int m_repr_id;
  };

  class class_entry
  {
    public:
      class_entry () = delete; // Not DefaultConstructible
      class_entry (load_str &class_name, OID &class_oid, class_id clsid, load_vec<const attribute *> &attributes,
		   const OID &first_partition_oid, cubmem::heap_id heap_id);
      class_entry (load_str &class_name, class_id clsid, bool is_ignored, cubmem::heap_id heap_id);
      ~class_entry ();

      class_entry (class_entry &&other) = delete; // Not MoveConstructible
      class_entry (const class_entry &copy) = delete; // Not CopyConstructible
      class_entry &operator= (class_entry &&other) = delete; // Not MoveAssignable
      class_entry &operator= (const class_entry &copy) = delete; // Not CopyAssignable

      const OID &get_class_oid () const;
      const OID &get_first_partition_oid () const;
      const char *get_class_name () const;
      const attribute &get_attribute (std::size_t index) const;
      size_t get_attributes_size () const;
      bool is_ignored () const;

    private:
      cubmem::heap_id m_heap_id;
      class_id m_clsid;
      OID m_class_oid;
      // with --repartitioning, the partition of the class whose name the rows are loaded under, which is checked
      // first when the rows are routed to the partitions of the class (see server_object_loader::init); null otherwise
      OID m_first_partition_oid;
      load_str m_class_name;
      load_vec<const attribute *> m_attributes;
      const bool m_is_ignored;
  };

  class class_registry
  {
    public:
      explicit class_registry (cubmem::heap_id heap_id);
      ~class_registry ();

      class_registry (class_registry &&other) = delete; // Not MoveConstructible
      class_registry (const class_registry &copy) = delete; // Not CopyConstructible

      class_registry &operator= (class_registry &&other) = delete; // Not MoveAssignable
      class_registry &operator= (const class_registry &copy) = delete; // Not CopyAssignable

      const class_entry *get_class_entry (class_id clsid);
      void get_all_class_entries (load_vec<const class_entry *> &entries) const;
      void register_class (const char *class_name, class_id clsid, OID class_oid,
			   load_vec<const attribute *> &attributes, const OID &first_partition_oid);
      void register_ignored_class (class_entry *cls_entry, class_id cls_id);

    private:
      using class_map = load_map<class_id, const class_entry *, std::greater<class_id>>;

      cubmem::heap_id m_heap_id;
      std::mutex m_mutex;
      class_map m_class_by_id;

      const class_entry *get_class_entry_without_lock (class_id clsid) ;
  };

} // namespace cubload

#endif /* _LOAD_CLASS_REGISTRY_HPP_ */
