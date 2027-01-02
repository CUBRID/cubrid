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
 * load_class_registry.cpp - class registry for server loaddb
 */

#include "load_class_registry.hpp"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <new>
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubload
{

  // attribute
  attribute::attribute (const load_str &name, std::size_t index, const or_attribute *repr)
    : attribute (name, index, repr->domain, repr->is_notnull != 0, repr->id)
  {
    //
  }

  /* The converters need only the domain, the not-null flag and the representation id.
   * Keeping those instead of a representation pointer lets the same attribute serve both
   * the server side(or_attribute) and the standalone side (SM_ATTRIBUTE), which do not share a representation type.
   */
  attribute::attribute (const load_str &name, std::size_t index, const tp_domain *domain, bool is_not_null,
			int repr_id)
    : m_name (name)
    , m_index (index)
    , m_domain (domain)
    , m_is_not_null (is_not_null)
    , m_repr_id (repr_id)
  {
    /*
     * get_domain () hands the domain out as a reference, and the converters read it without asking
     * whether there is one. Catch an attribute without a domain where it is made, not where it is read.
     */
    assert (domain != NULL);
  }

  const char *
  attribute::get_name () const
  {
    return m_name.c_str ();
  }

  std::size_t
  attribute::get_index () const
  {
    return m_index;
  }

  const tp_domain &
  attribute::get_domain () const
  {
    return *m_domain;
  }

  bool
  attribute::is_not_null () const
  {
    return m_is_not_null;
  }

  int
  attribute::get_repr_id () const
  {
    return m_repr_id;
  }

  // class_entry
  class_entry::class_entry (load_str &class_name, OID &class_oid, class_id clsid,
			    load_vec<const attribute *> &attributes, const OID &first_partition_oid,
			    cubmem::heap_id heap_id)
    : m_heap_id (heap_id)
    , m_clsid (clsid)
    , m_class_oid (class_oid)
    , m_first_partition_oid (first_partition_oid)
    , m_class_name (std::move (class_name))
    , m_attributes (heap_id, attributes.begin (), attributes.end ())
    , m_is_ignored (false)
  {
  }

  class_entry::class_entry (load_str &class_name, class_id clsid, bool is_ignored, cubmem::heap_id heap_id)
    : m_heap_id (heap_id)
    , m_clsid (clsid)
    , m_class_oid (OID_INITIALIZER)
    , m_first_partition_oid (OID_INITIALIZER)
    , m_class_name (class_name)
    , m_attributes (heap_id)
    , m_is_ignored (is_ignored)
  {
    ; // Do nothing
  }

  class_entry::~class_entry ()
  {
    for (const attribute *attr : m_attributes)
      {
	load_delete (m_heap_id, attr);
      }
    m_attributes.clear ();
  }

  const OID &
  class_entry::get_class_oid () const
  {
    return m_class_oid;
  }

  const OID &
  class_entry::get_first_partition_oid () const
  {
    return m_first_partition_oid;
  }

  const char *
  class_entry::get_class_name () const
  {
    return m_class_name.c_str ();
  }

  const attribute &
  class_entry::get_attribute (std::size_t index) const
  {
    // assert that index is within the range
    assert (index < m_attributes.size ());

    return *m_attributes[index];
  }

  size_t
  class_entry::get_attributes_size () const
  {
    return m_attributes.size ();
  }

  bool
  class_entry::is_ignored () const
  {
    return m_is_ignored;
  }

  // class_registry
  class_registry::class_registry (cubmem::heap_id heap_id)
    : m_heap_id (heap_id)
    , m_mutex ()
    , m_class_by_id (heap_id)
  {
    //
  }

  class_registry::~class_registry ()
  {
    for (auto &it : m_class_by_id)
      {
	load_delete (m_heap_id, it.second);
      }
    m_class_by_id.clear ();
  }

  void
  class_registry::register_class (const char *class_name, class_id clsid, OID class_oid,
				  load_vec<const attribute *> &attributes, const OID &first_partition_oid)
  {
    std::unique_lock<std::mutex> ulock (m_mutex);

    const class_entry *c_entry = get_class_entry_without_lock (clsid);
    if (c_entry != NULL)
      {
	// class was registered already
	return;
      }

    load_str c_name (m_heap_id, class_name);
    c_entry = load_new (m_heap_id, class_entry, c_name, class_oid, clsid, attributes,
			first_partition_oid, m_heap_id);
    if (c_entry == nullptr)
      {
	throw std::bad_alloc ();
      }

    m_class_by_id.insert (std::make_pair (clsid, c_entry));
  }

  void
  class_registry::register_ignored_class (class_entry *cls_entry, class_id cls_id)
  {
    std::unique_lock<std::mutex> ulock (m_mutex);

    assert (cls_entry != NULL);
    assert (cls_entry->is_ignored ());

    m_class_by_id.insert (std::make_pair (cls_id, cls_entry));
  }

  const class_entry *
  class_registry::get_class_entry (class_id clsid)
  {
    std::unique_lock<std::mutex> ulock (m_mutex);

    return get_class_entry_without_lock (clsid);
  }

  void
  class_registry::get_all_class_entries (load_vec<const class_entry *> &entries) const
  {
    std::transform (m_class_by_id.begin (), m_class_by_id.end (), std::back_inserter (entries),
		    std::bind (&class_map::value_type::second, std::placeholders::_1));
  }

  const class_entry *
  class_registry::get_class_entry_without_lock (class_id clsid)
  {
    auto found = m_class_by_id.find (clsid);
    if (found != m_class_by_id.end ())
      {
	return found->second;
      }
    else
      {
	return NULL;
      }
  }

} // namespace cubload
