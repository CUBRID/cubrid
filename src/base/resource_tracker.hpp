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
// resource_tracker.hpp - interface to track and debug resource usage (allocations, page fixes)
//
// the purpose of this interface is to track resource usage and detect possible issues:
//
//    1. resource leaks (at the end of the scope, used resources are not freed/retired)
//    2. resource over-usage (a resource exceeds a maximum allowed of usage).
//    3. invalid free/retire.
//
// how to use:
//
//    1. specialize your tracker based on resource type:
//
//        using my_tracker_type = cubbase::resource_tracker<my_resource_type>;
//
//        note - my_resource_type must be comparable; resource_tracker uses internally a std::map specialized by
//               provided type and std::less of same type.
//        todo - template for compare function
//
//    2. create an instance of your tracker.
//
//        my_tracker_type my_tracker ("My Tracker", true, MAX_RESOURCES, "my res", MAX_REUSE);
//
//    3. start tracking:
//
//        my_tracker.push_track ();
//
//    4. track resource; resource over-usage may be detected:
//
//        my_tracker.increment (__FILE__, __LINE__, my_res_to_track, use_count /* default 1 */)
//
//        to tell more about it when it leaks, give its size and what it is for:
//
//        my_tracker.increment (cubbase::resource_origin (__FILE__, __LINE__, __func__, "what it is for"), size, "kind",
//                              my_res_to_track)
//
//    5. un-track resource; resource invalid free/retire may be detected:
//
//        my_tracker.decrement (my_res_to_track, use_count /* default 1 */);
//
//    6. stop tracking; resource leaks may be detected:
//
//        my_tracker.pop_track ();
//

#ifndef _RESOURCE_TRACKER_HPP_
#define _RESOURCE_TRACKER_HPP_

#include "resource_origin.hpp"

#include <algorithm>
#include <cstdint>
#include <forward_list>
#include <map>
#include <new>
#include <sstream>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#include <cassert>

#if defined (SERVER_MODE) && !defined (NDEBUG)
extern void memseg_debug_rv_guard_suspend (void);
extern void memseg_debug_rv_guard_resume (void);
#endif

namespace cubbase
{
#if defined (SERVER_MODE) && !defined (NDEBUG)
  struct restrack_rv_diag_guard
  {
    restrack_rv_diag_guard () noexcept
    {
      memseg_debug_rv_guard_suspend ();
    }
    ~restrack_rv_diag_guard () noexcept
    {
      memseg_debug_rv_guard_resume ();
    }
  };
#endif
  //
  // resource_tracker_item - helper structure used by resource tracker to store information one resource.
  //
  struct resource_tracker_item
  {
    public:

      resource_tracker_item (const resource_origin &origin, std::size_t size, const char *kind, std::uint64_t sequence,
			     unsigned reuse);

      resource_origin m_origin;             // first increment
      resource_origin m_grown;              // where it was moved to its present size, if it was (resource_tracker::move ())
      std::size_t m_size;                   // bytes, 0 when unknown
      const char *m_kind;                   // the memory it is from
      std::uint64_t m_sequence;             // the number of the increment in its tracker
      unsigned m_reuse_count;               // current reuse count
  };
  // printing a resource_tracker_item to output stream
  std::ostream &operator<< (std::ostream &os, const resource_tracker_item &item);

  //
  // resource tracker - see more details on file description
  //
  // Res template is used to allow any resource specialization. It is restricted to comparable types.
  //
  template <typename Res>
  class resource_tracker
  {
    public:

      // internal types
      using res_type = Res;
      using map_type = std::map<res_type, resource_tracker_item>;

      // ctor/dtor
      resource_tracker (const char *name, bool enabled, std::size_t max_resources, const char *res_name,
			unsigned max_reuse = 1);
      ~resource_tracker (void);

      // using resources
      // increment "uses" for given resource.
      // if it is first use, file & line are saved.
      // detects if maximum uses is exceeded.
      void increment (const char *filename, const int line, const res_type &res, unsigned use_count = 1);
      void increment (const resource_origin &origin, std::size_t size, const char *kind, const res_type &res,
		      unsigned use_count = 1);
      // the resource from is now the resource to, of the given size: a realloc. The first origin stays.
      void move (const res_type &from, const res_type &to, const resource_origin &origin, std::size_t size);
      // the resource to, tracked already, takes the place of from: it shows the first origin of from
      void inherit_origin (const res_type &from, const res_type &to);
      // decrement "uses" for given resource.
      // if use count becomes 0, resource is removed from tracker
      // detects invalid free/retire (existing use count is less than given count)
      void decrement (const res_type &res, unsigned use_count = 1);
      // decrement a resource that this tracker may not know: one taken by another thread or left out on purpose.
      // looks on every level.
      void decrement_if_tracked (const res_type &res);

      // tracking; is stackable (allows nested tracking).
      // push tracking; a new level of tracking is started
      void push_track (void);
      // pop tracking; finish last level of tacking. resource leaks are checked for last level
      // is_dumped: the leaks were written already (dump_leaks ())
      void pop_track (bool is_dumped = false);
      // write what the last level still holds, without stopping there: for an owner of several trackers, whose first
      // pop_track () would stop the server before the others have told theirs
      void dump_leaks (void) const;
      // clear all tracks.
      void clear_all (void);

      bool is_empty (void) const;

    private:

      map_type &get_current_map (void);     // get map for current level of tracking

      void abort (void);                    // abort tracking when maximum number of resources is exceeded
      void dump (void) const;               // dump all tracked resources on all levels
      void dump_map (const map_type &map, std::ostream &out) const;   // dump one tracker level, a line for each origin
      unsigned get_total_use_count (void) const;        // compute and return total use count

      static const std::size_t MAX_DUMPED_ORIGINS = 40;

      const char *m_name;                   // tracker name; used for dumping
      const char *m_res_alias;              // resource alias; used for dumping

      bool m_enabled;                       // if disabled, all tracker functions do nothing.
      // it is used to avoid branching when calling tracker functions.
      bool m_is_aborted;                    // set to true when tracking had to be aborted;
      std::size_t m_max_resources;          // maximum number of resources allowed to track; if exceeded, the tracker
      // is aborted
      std::size_t m_resource_count;         // current resource count
      unsigned m_max_reuse;                 // maximum reuse for a resource. by default is one.

      // a list of maps of tracked resources.
      // each map represents one level in tracker
      // list holds all levels
      std::forward_list<map_type> m_tracked_stack;
      std::size_t m_lost_levels;            // levels on top of the list that found no memory; nothing is tracked in them
#if !defined (NDEBUG)
      std::uint64_t m_sequence;             // number of resources tracked so far
#endif // !NDEBUG
  };


  //////////////////////////////////////////////////////////////////////////
  // other functions & stuff
  //////////////////////////////////////////////////////////////////////////

  // functions used mainly to disable debug crashing and convert into an error; for unit testing
  // todo - convert from global to instance

  // pop existing error
  // returns true if error exists and false otherwise. error is reset.
  bool restrack_pop_error (void);
  // if set_error is true, error is set. if set_error is false, error remains as is.
  void restrack_set_error (bool set_error);
  // set assert mode
  // if suppress is true, assert is suppressed and error is set instead; if false, assert is allowed.
  void restrack_set_suppress_assert (bool suppress);
  // get current assert mode
  bool restrack_is_assert_suppressed (void);
  // check condition to be true; based on assert mode, assert is hit or error is set
  inline void restrack_assert (bool cond);

  void restrack_log (const std::string &str);

#if !defined (NDEBUG)
  // what the owner of the trackers knows about the work of this thread, written at the head of every dump
  using restrack_context_writer = void (*) (std::ostream &os);
  void restrack_set_context_writer (restrack_context_writer writer);
  void restrack_write_context (std::ostream &os);
#endif // !NDEBUG

  //////////////////////////////////////////////////////////////////////////
  // template/inline implementation
  //////////////////////////////////////////////////////////////////////////

  template <typename Res>
  resource_tracker<Res>::resource_tracker (const char *name, bool enabled, std::size_t max_resources,
      const char *res_name, unsigned max_reuse /* = 1 */)
    : m_name (name)
    , m_res_alias (res_name)
    , m_enabled (enabled)
    , m_is_aborted (false)
    , m_max_resources (max_resources)
    , m_resource_count (0)
    , m_max_reuse (max_reuse)
    , m_tracked_stack ()
    , m_lost_levels (0)
#if !defined (NDEBUG)
    , m_sequence (0)
#endif // !NDEBUG
  {
    //
  }

  template <typename Res>
  resource_tracker<Res>::~resource_tracker (void)
  {
    // check no leaks
    restrack_assert (m_tracked_stack.empty ());
    restrack_assert (m_resource_count == 0);

    clear_all ();
  }

  template <typename Res>
  void
  resource_tracker<Res>::increment (const char *filename, const int line, const res_type &res,
				    unsigned use_count /* = 1 */)
  {
    increment (resource_origin (filename, line), 0, "", res, use_count);
  }

  template <typename Res>
  void
  resource_tracker<Res>::increment (const resource_origin &origin, std::size_t size, const char *kind,
				    const res_type &res, unsigned use_count /* = 1 */)
  {
    if (!m_enabled || m_is_aborted)
      {
	return;
      }

    if (m_tracked_stack.empty ())
      {
	// not active
	return;
      }

    // given use_count cannot exceed max reuse
    restrack_assert (use_count <= m_max_reuse);

    // get current level map
    map_type &map = get_current_map ();

    // add resource to map or increment the use count of existing entry
    //
    // std::map::try_emplace returns a pair <it_insert_or_found, did_insert>
    // it_insert_or_found = did_insert ? iterator to inserted : iterator to existing
    // it_insert_or_found is an iterator to pair <res_type, resource_tracker_item>
    //
    // as of c++17 we could just do:
    // auto inserted = map.try_emplace (res, origin, size, kind, sequence, use_count);
    //
    // however, for now we have to use next piece of code I got from
    // https://en.cppreference.com/w/cpp/container/map/emplace
    std::uint64_t sequence = 0;
#if !defined (NDEBUG)
    sequence = ++m_sequence;
#endif // !NDEBUG
    std::pair<typename map_type::iterator, bool> inserted;
    try
      {
#if defined (SERVER_MODE) && !defined (NDEBUG)
	restrack_rv_diag_guard rv_guard;
#endif
	inserted = map.emplace (std::piecewise_construct, std::forward_as_tuple (res),
				std::forward_as_tuple (origin, size, kind, sequence, use_count));
      }
    catch (const std::bad_alloc &)
      {
	// as abort (), which needs memory for its message
	m_is_aborted = true;
	return;
      }
    if (inserted.second)
      {
	// did insert
	if (++m_resource_count > m_max_resources)
	  {
	    // max size reached. abort the tracker
	    abort ();
	    return;
	  }
      }
    else
      {
	// already exists
	// increment use_count
	inserted.first->second.m_reuse_count += use_count;

	restrack_assert (inserted.first->second.m_reuse_count <= m_max_reuse);
      }
  }

  template <typename Res>
  void
  resource_tracker<Res>::decrement (const res_type &res, unsigned use_count /* = 1 */)
  {
    if (!m_enabled || m_is_aborted)
      {
	return;
      }

    if (m_tracked_stack.empty ())
      {
	// not active
	return;
      }

    map_type &map = get_current_map ();

    // note - currently resources from different levels cannot be mixed. one level cannot free resources from another
    //        level... if we want to do that, I don't think the stacking has any use anymore. we can just keep only
    //        one level and that's that.

    // std::map::find returns a pair to <res_type, resource_tracker_item>
    auto tracked = map.find (res);
    if (tracked == map.end ())
      {
	// not found; invalid free
	restrack_assert (false);
      }
    else
      {
	// decrement
	if (use_count > tracked->second.m_reuse_count)
	  {
	    // more than expected; invalid free
	    restrack_assert (false);
	    map.erase (tracked);
	    m_resource_count--;
	  }
	else
	  {
	    tracked->second.m_reuse_count -= use_count;
	    if (tracked->second.m_reuse_count == 0)
	      {
		// remove from map
		map.erase (tracked);
		m_resource_count--;
	      }
	  }
      }
  }

  template <typename Res>
  void
  resource_tracker<Res>::decrement_if_tracked (const res_type &res)
  {
    for (auto &map : m_tracked_stack)
      {
	auto tracked = map.find (res);
	if (tracked != map.end ())
	  {
	    if (--tracked->second.m_reuse_count == 0)
	      {
		map.erase (tracked);
		m_resource_count--;
	      }
	    return;
	  }
      }
  }

  template <typename Res>
  void
  resource_tracker<Res>::move (const res_type &from, const res_type &to, const resource_origin &origin, std::size_t size)
  {
    if (!m_enabled || m_is_aborted || m_tracked_stack.empty ())
      {
	return;
      }

    map_type &map = get_current_map ();
    auto tracked = map.find (from);
    if (tracked == map.end ())
      {
	// not found; invalid realloc
	restrack_assert (false);
	return;
      }
    resource_tracker_item item = tracked->second;
    map.erase (tracked);
    item.m_grown = origin;
    item.m_size = size;
    bool is_added = false;
    try
      {
#if defined (SERVER_MODE) && !defined (NDEBUG)
	restrack_rv_diag_guard rv_guard;
#endif
	is_added = map.emplace (to, item).second;
      }
    catch (const std::bad_alloc &)
      {
	m_is_aborted = true;
	m_resource_count--;
	return;
      }
    restrack_assert (is_added);
  }

  template <typename Res>
  void
  resource_tracker<Res>::inherit_origin (const res_type &from, const res_type &to)
  {
    if (!m_enabled || m_is_aborted || m_tracked_stack.empty ())
      {
	return;
      }

    map_type &map = get_current_map ();
    auto old_item = map.find (from);
    auto new_item = map.find (to);
    if (old_item == map.end () || new_item == map.end ())
      {
	restrack_assert (false);
	return;
      }
    new_item->second.m_grown = new_item->second.m_origin;
    new_item->second.m_origin = old_item->second.m_origin;
  }

  template <typename Res>
  bool
  resource_tracker<Res>::is_empty (void) const
  {
    return m_resource_count == 0;
  }

  template <typename Res>
  unsigned
  resource_tracker<Res>::get_total_use_count (void) const
  {
    // iterate through all resources and collect use count
    unsigned total = 0;
    for (const auto &stack_it : m_tracked_stack)
      {
	for (const auto &map_it : stack_it)
	  {
	    total += map_it.second.m_reuse_count;
	  }
      }
    return total;
  }

  template <typename Res>
  typename resource_tracker<Res>::map_type &
  resource_tracker<Res>::get_current_map (void)
  {
    return m_tracked_stack.front ();
  }

  template <typename Res>
  void
  resource_tracker<Res>::clear_all (void)
  {
    // clear stack
    while (!m_tracked_stack.empty ())
      {
	pop_track ();
      }
    restrack_assert (m_resource_count == 0);
  }

  template <typename Res>
  void
  resource_tracker<Res>::abort (void)
  {
    m_is_aborted = true;
#if !defined (NDEBUG)
#if defined (SERVER_MODE)
    restrack_rv_diag_guard rv_guard;
#endif
    std::stringstream out;
    out << std::endl << "   +--- " << m_name << ": more than " << m_max_resources
	<< " resources, no longer tracked until this work ends; its leaks are not looked for" << std::endl;
    restrack_write_context (out);
    restrack_log (out.str ());
#endif // !NDEBUG
  }

  template <typename Res>
  void
  resource_tracker<Res>::dump (void) const
  {
#if !defined (NDEBUG)
#if defined (SERVER_MODE)
    restrack_rv_diag_guard rv_guard;
#endif
    std::stringstream out;

    out << std::endl;
    out << "   +--- " << m_name << std::endl;
    restrack_write_context (out);
    out << "         +--- amount = " << get_total_use_count () << " (threshold = " << m_max_resources << ")" << std::endl;

    std::size_t level = 0;
    for (const auto &stack_it : m_tracked_stack)
      {
	out << "         +--- stack_level = " << level << std::endl;
	dump_map (stack_it, out);
	level++;
      }

    restrack_log (out.str ());
#endif // !NDEBUG
  }

  template <typename Res>
  void
  resource_tracker<Res>::dump_map (const map_type &map, std::ostream &out) const
  {
#if !defined (NDEBUG)
    // a char * is an address here, not a string
    using printed_type = typename std::conditional<std::is_pointer<res_type>::value, const void *, res_type>::type;

    struct group
    {
      std::size_t count = 0;
      std::size_t bytes = 0;
      const typename map_type::value_type *first = nullptr;
    };
    std::map<std::pair<resource_origin, resource_origin>, group> groups;
    for (const auto &map_it : map)
      {
	group &g = groups[std::make_pair (map_it.second.m_origin, map_it.second.m_grown)];
	g.count++;
	g.bytes += map_it.second.m_size;
	if (g.first == nullptr || map_it.second.m_sequence < g.first->second.m_sequence)
	  {
	    g.first = &map_it;
	  }
      }

    std::vector<group> sorted;
    for (const auto &it : groups)
      {
	sorted.push_back (it.second);
      }
    std::stable_sort (sorted.begin (), sorted.end (), [] (const group &a, const group &b)
    {
      return std::tie (a.bytes, a.count) > std::tie (b.bytes, b.count);
    });

    out << "            +--- tracked " << m_res_alias << " count = " << map.size () << " from " << sorted.size ()
	<< " places" << std::endl;
    for (std::size_t i = 0; i < sorted.size () && i < MAX_DUMPED_ORIGINS; i++)
      {
	out << "            +--- count=" << sorted[i].count << " bytes=" << sorted[i].bytes << " | " << sorted[i].first->second
	    << " | first " << m_res_alias << "=" << static_cast<printed_type> (sorted[i].first->first) << std::endl;
      }
    if (sorted.size () > MAX_DUMPED_ORIGINS)
      {
	out << "            +--- and " << sorted.size () - MAX_DUMPED_ORIGINS << " more places" << std::endl;
      }
#endif // !NDEBUG
  }

  template <typename Res>
  void
  resource_tracker<Res>::push_track (void)
  {
    if (!m_enabled)
      {
	return;
      }

    if (m_tracked_stack.empty () && m_lost_levels == 0)
      {
	// fresh start. set abort as false
	m_resource_count = 0;
	m_is_aborted = false;
      }

    if (m_lost_levels == 0)
      {
	try
	  {
#if defined (SERVER_MODE) && !defined (NDEBUG)
	    restrack_rv_diag_guard rv_guard;
#endif
	    m_tracked_stack.emplace_front ();
	    return;
	  }
	catch (const std::bad_alloc &)
	  {
	    m_is_aborted = true;
	  }
      }
    m_lost_levels++;
  }

  template <typename Res>
  void
  resource_tracker<Res>::dump_leaks (void) const
  {
    if (m_enabled && !m_is_aborted && !m_tracked_stack.empty () && !m_tracked_stack.front ().empty ())
      {
	dump ();
      }
  }

  template <typename Res>
  void
  resource_tracker<Res>::pop_track (bool is_dumped /* = false */)
  {
    if (!m_enabled)
      {
	return;
      }

    if (m_lost_levels > 0)
      {
	m_lost_levels--;
	return;
      }

    if (m_tracked_stack.empty ())
      {
	restrack_assert (false);
	return;
      }

    // get current level map
    map_type &map = m_tracked_stack.front ();
    if (!map.empty ())
      {
	if (!m_is_aborted)
	  {
	    // resources are leaked
	    if (!is_dumped)
	      {
		dump ();
	      }
	    restrack_assert (false);
	  }
	else
	  {
	    // tracker was aborted; we don't know if there are really leaks
	  }
	// remove resources
	m_resource_count -= map.size ();
      }
    // remove level from stack
    m_tracked_stack.pop_front ();

    // if no levels, resource count should be zero
    restrack_assert (!m_tracked_stack.empty () || m_resource_count == 0);
  }

  //////////////////////////////////////////////////////////////////////////
  // other
  //////////////////////////////////////////////////////////////////////////
  void
  restrack_assert (bool cond)
  {
#if !defined (NDEBUG)
    if (restrack_is_assert_suppressed ())
      {
	restrack_set_error (!cond);
      }
    else
      {
	assert (cond);
      }
#endif // NDEBUG
  }

} // namespace cubbase

#endif // _RESOURCE_TRACKER_HPP_
