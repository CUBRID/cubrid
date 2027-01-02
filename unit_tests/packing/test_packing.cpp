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

#include "test_debug.hpp"
#include "test_packing.hpp"

#include "dbtype.h"
#include "error_manager.h"
#include "load_common.hpp"
#include "mem_block.hpp"
#include "method_struct_oid_info.hpp"
#include "method_struct_query.hpp"
#include "object_representation.h"
#include "pinnable_buffer.hpp"
#include "pl_signature.hpp"
#include "thread_compat.hpp"
#include "thread_manager.hpp"

#if !defined (WINDOWS)
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#endif /* !WINDOWS */
#include <iostream>
#include <vector>

namespace test_packing
{

  void generate_str (char *str, size_t len)
  {
    const char chars[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ+_)(*&^%$#@!";
    size_t i = 0;
    while (i < len)
      {
	str[i] = chars[std::rand () % sizeof (chars)];
	i++;
      }
    str[i] = '\0';
  }

  void po1::pack (cubpacking::packer &serializator) const
  {
    serializator.pack_int (i1);
    serializator.pack_short (sh1);
    serializator.pack_bigint (b1);
    serializator.pack_int_array (int_a, sizeof (int_a) / sizeof (int_a[0]));
    for (size_t i = 0; i < sizeof (values) / sizeof (values[0]); i++)
      {
	serializator.pack_db_value (values[i]);
      }
    serializator.pack_c_string (small_str, strlen (small_str));
    serializator.pack_string (large_str);

    serializator.pack_string (str1);

    serializator.pack_c_string (str2, sizeof (str2) - 1);
  }

  void po1::unpack (cubpacking::unpacker &deserializator)
  {
    deserializator.unpack_int (i1);
    deserializator.unpack_short (sh1);
    deserializator.unpack_bigint (b1);
    deserializator.unpack_int_array (int_a, sizeof (int_a) / sizeof (int_a[0]));
    test_common::custom_assert (!deserializator.has_error ());

    for (size_t i = 0; i < sizeof (values) / sizeof (values[0]); i++)
      {
	deserializator.unpack_db_value (values[i]);
      }
    deserializator.unpack_c_string (small_str, sizeof (small_str));
    deserializator.unpack_string (large_str);

    deserializator.unpack_string (str1);
    deserializator.unpack_c_string (str2, sizeof (str2));
  }

  bool po1::is_equal (const cubpacking::packable_object *other)
  {
    const po1 *other_po1 = dynamic_cast<const po1 *> (other);

    if (other_po1 == NULL)
      {
	return false;
      }

    if (i1 != other_po1->i1
	|| sh1 != other_po1->sh1
	|| b1 != other_po1->b1)
      {
	return false;
      }
    for (size_t i = 0; i < sizeof (int_a) / sizeof (int_a[0]); i++)
      {
	if (int_a[i] != other_po1->int_a[i])
	  {
	    return false;
	  }
      }

    for (size_t i = 0; i < sizeof (values) / sizeof (values[0]); i++)
      {
	if (db_value_compare (&values[i], &other_po1->values[i]) != DB_EQ)
	  {
	    return false;
	  }
      }

    if (strcmp (small_str, other_po1->small_str) != 0)
      {
	return false;
      }

    if (large_str.compare (other_po1->large_str) != 0)
      {
	return false;
      }

    if (str1.compare (other_po1->str1) != 0)
      {
	return false;
      }

    if (strcmp (str2, other_po1->str2) != 0)
      {
	return false;
      }

    return true;
  }

  size_t po1::get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const
  {
    size_t entry_size = 0;

    entry_size += serializator.get_packed_int_size (entry_size);
    entry_size += serializator.get_packed_short_size (entry_size);
    entry_size += serializator.get_packed_bigint_size (entry_size);
    entry_size += serializator.get_packed_int_array_size (entry_size, sizeof (int_a) / sizeof (int_a[0]));
    for (size_t i = 0; i < sizeof (values) / sizeof (values[0]); i++)
      {
	entry_size += serializator.get_packed_db_value_size (values[i], entry_size);
      }
    entry_size += serializator.get_packed_c_string_size (small_str, sizeof (small_str), entry_size);
    entry_size += serializator.get_packed_string_size (large_str, entry_size);

    entry_size += serializator.get_packed_string_size (str1, entry_size);
    entry_size += serializator.get_packed_c_string_size (str2, sizeof (str2), entry_size);
    return entry_size;
  }

  void po1::generate_obj (void)
  {
    char *tmp_str;
    size_t str_size;

    i1 = std::rand ();
    sh1 = std::rand ();
    b1 = std::rand ();
    for (size_t i = 0; i < sizeof (int_a) / sizeof (int_a[0]); i++)
      {
	int_a[i] = std::rand ();
      }
    for (size_t i = 0; i < sizeof (values) / sizeof (values[0]); i++)
      {
	switch (std::rand () % 5)
	  {
	  case 0:
	    db_make_int (&values[i], std::rand());
	    break;
	  case 1:
	    db_make_short (&values[i], std::rand());
	    break;
	  case 2:
	    db_make_bigint (&values[i], std::rand());
	    break;
	  case 3:
	    db_make_double (&values[i], (double) std::rand() / (std::rand() + 1.0f));
	    break;
	  case 4:
	    str_size = std::rand () % 1000 + 1;
	    tmp_str = new char[str_size + 1];
	    generate_str (tmp_str, str_size);
	    db_make_char (&values[i], (int) str_size, tmp_str, (int) str_size, INTL_CODESET_ISO88591,
			  LANG_COLL_ISO_BINARY);
	    break;
	  }
      }

    generate_str (small_str, sizeof (small_str) - 1);

    str_size = std::rand () % 10000 + 1;
    tmp_str = new char[str_size + 1];
    generate_str (tmp_str, str_size);
    large_str = tmp_str;

    str_size = std::rand () % 10000 + 1;
    tmp_str = new char[str_size + 1];
    generate_str (tmp_str, str_size);
    str1 = tmp_str;

    generate_str (str2, sizeof (str2) - 1);
  }

/////////////////////////////

  void buffer_manager::allocate_bufer (cubmem::pinnable_buffer *&buf, const size_t &amount)
  {
    char *ptr;
    ptr = new char[amount];

    cubmem::pinnable_buffer *new_buf = new cubmem::pinnable_buffer;
    new_buf->init (ptr, amount, this);

    buffers.push_back (new_buf);
    buf = new_buf;
  }

  void buffer_manager::free_storage()
  {
    for (auto it : buffers)
      {
	delete [] (it->get_buffer ());

	unpin (it);

	delete (it);
      }

    test_common::custom_assert (check_references () == true);
    unpin_all ();
  }

/////////////////////


  int init_common_cubrid_modules (void)
  {
    int res;
    THREAD_ENTRY *thread_p = NULL;


    lang_init ();
    tp_init ();
    lang_set_charset_lang ("en_US.iso88591");

    cubthread::initialize (thread_p);
    res = cubthread::initialize_thread_entries ();
    if (res != NO_ERROR)
      {
	ASSERT_ERROR ();
	return res;
      }
    return NO_ERROR;
  }

#define TEST_OBJ_CNT 100
  int test_packing1 (void)
  {
    int res = 0;
    int i;
    size_t obj_size = 0;

    init_common_cubrid_modules ();

    po1 *test_objects = new po1[TEST_OBJ_CNT];
    po1 *test_objects_unpack = new po1[TEST_OBJ_CNT];

    for (i = 0; i < TEST_OBJ_CNT; i++)
      {
	test_objects[i].generate_obj ();
      }

    char *ptr1, *ptr2;
    size_t buf_size = 1024 * 1024;
    ptr1 = new char[buf_size];
    ptr2 = new char[buf_size];
    cubmem::pinnable_buffer buf1 (ptr1, buf_size);
    cubmem::pinnable_buffer buf2 (ptr2, buf_size);

    cubpacking::packer packer_instance { buf1.get_buffer (), buf1.get_buffer_size () };
    cubpacking::unpacker unpacker_instance { buf2.get_buffer (), buf2.get_buffer_size () };

    obj_size = 0;
    for (i = 0; i < TEST_OBJ_CNT; i++)
      {
	obj_size += test_objects[i].get_packed_size (packer_instance);
      }

    //assert (obj_size < buf1.get_buffer_size ());

    for (i = 0; i < TEST_OBJ_CNT; i++)
      {
	test_objects[i].pack (packer_instance);
      }

    memcpy (buf2.get_buffer (), buf1.get_buffer (), buf1.get_buffer_size());

    for (i = 0; i < TEST_OBJ_CNT; i++)
      {
	test_objects_unpack[i].unpack (unpacker_instance);
      }

    for (i = 0; i < TEST_OBJ_CNT; i++)
      {
	if (test_objects_unpack[i].is_equal (&test_objects[i]) == false)
	  {
	    res = -1;
	    test_common::custom_assert (false);
	  }
      }

    delete []ptr1;
    delete []ptr2;

    delete []test_objects;
    delete []test_objects_unpack;

    return res;
  }

  int test_packing_buffer1 (void)
  {
    int res = 0;

    buffer_manager bm;
    cubmem::pinnable_buffer *buf[100];

    for (int i = 0; i < 100; i++)
      {
	bm.allocate_bufer (buf[i], 1024);
	test_common::custom_assert (buf[i] != NULL);

	memset (buf[i]->get_buffer (), 33, buf[i]->get_buffer_size ());
      }

    bm.unpin (buf[0]);
    bm.unpin (buf[1]);

    bm.pin (buf[0]);

    bm.free_storage ();

    res = (bm.check_references () == true) ? 0 : -1;

    return res;
  }


  int test_pack_oid_list (void)
  {
    cubmem::extensible_block blk;
    cubpacking::packer packer;

    OID classes[10];
    int cnt_classes = sizeof (classes) / sizeof (classes[0]);

    for (int i = 0; i < cnt_classes; i++)
      {
	classes[i].volid = i;
	classes[i].pageid= i + 100;
	classes[i].slotid= i + 10;
      }

    blk.extend_to (OR_INT_SIZE + cnt_classes * OR_OID_SIZE);
    packer.set_buffer_and_pack_all (blk, cnt_classes);

    for (int i = 0; i < cnt_classes; i++)
      {
	packer.append_to_buffer_and_pack_all (blk, classes[i]);
      }

    cubpacking::unpacker unpacker (blk.get_ptr (), blk.get_size ());

    int cnt_classes_unpack;
    unpacker.unpack_all (cnt_classes_unpack);

    test_common::custom_assert (cnt_classes_unpack == cnt_classes);
    for (int i = 0; i < cnt_classes_unpack; i++)
      {
	OID cl;
	unpacker.unpack_all (cl);

	test_common::custom_assert (OID_EQ (&cl, &classes[i]));
      }

    return 0;
  }
  int test_packing_all (void)
  {
    po1 po_pack_1;
    po1 po_pack_2;
    po1 po_unpack_1;
    po1 po_unpack_2;

    po_pack_1.generate_obj ();
    po_pack_2.generate_obj ();

    cubpacking::packer serializer;
    cubpacking::unpacker deserializer;

    cubmem::extensible_block eb;

    serializer.set_buffer_and_pack_all (eb, po_pack_1.i1, po_pack_1.b1, po_pack_1.sh1, po_pack_1.values[0],
					po_pack_1.str1, po_pack_2);

    deserializer.set_buffer (serializer.get_buffer_start (), serializer.get_current_size ());
    deserializer.unpack_all (po_unpack_1.i1, po_unpack_1.b1, po_unpack_1.sh1, po_unpack_1.values[0],
			     po_unpack_1.str1, po_unpack_2);

    if (po_pack_1.i1 != po_unpack_1.i1)
      {
	test_common::custom_assert (false);
	return ER_FAILED;
      }
    if (po_pack_1.b1 != po_unpack_1.b1)
      {
	test_common::custom_assert (false);
	return ER_FAILED;
      }
    if (po_pack_1.sh1 != po_unpack_1.sh1)
      {
	test_common::custom_assert (false);
	return ER_FAILED;
      }
    if (po_pack_1.str1 != po_unpack_1.str1)
      {
	test_common::custom_assert (false);
	return ER_FAILED;
      }
    if (!po_pack_2.is_equal (&po_unpack_2))
      {
	test_common::custom_assert (false);
	return ER_FAILED;
      }

    test_pack_oid_list ();

    return NO_ERROR;
  }

  /*
   * Malformed input. A request from a client is untrusted: each case below feeds the unpacker a buffer that ends right
   * before a PROT_NONE page, so any read or write past the end faults instead of passing silently. A case runs in a
   * child process; the child exits 0 when the unpacker reports an error and touched nothing outside the buffer.
   */
#if !defined (WINDOWS)
  namespace malformed
  {
    /* exit code of a case whose guard page could not be set up: never read as a pass */
    static const int SETUP_FAILED = 2;

    /* returns a pointer to 'len' bytes ending exactly at a PROT_NONE page; exits the child when it cannot */
    static char *
    tail_buffer (const char *bytes, size_t len)
    {
      long page_size = sysconf (_SC_PAGESIZE);
      if (page_size <= 0 || len > (size_t) page_size)
	{
	  _exit (SETUP_FAILED);
	}
      const size_t PAGE = (size_t) page_size;
      char *base = (char *) mmap (NULL, PAGE * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (base == MAP_FAILED)
	{
	  _exit (SETUP_FAILED);
	}
      if (mprotect (base + PAGE, PAGE, PROT_NONE) != 0)
	{
	  _exit (SETUP_FAILED);
	}
      char *start = base + PAGE - len;
      memcpy (start, bytes, len);
      return start;
    }

    /* large-string header: LARGE_STRING_CODE, pad to 4, length word */
    static size_t
    put_large_string_header (char *out, int length)
    {
      out[0] = (char) 0xff;
      out[1] = out[2] = out[3] = 0;
      OR_PUT_INT (out + 4, length);
      return 8;
    }

    static int
    case_memblock_length_minus_one ()
    {
      char raw[16] = {0};
      size_t n = put_large_string_header (raw, -1);
      n += 8;			/* a few payload bytes */
      char *buf = tail_buffer (raw, n);
      cubpacking::unpacker up (buf, n);
      cubmem::extensible_block blk;
      up.unpack_string_to_memblock (blk);
      return up.has_error () ? 0 : 1;
    }

    static int
    case_large_string_length_word_past_end ()
    {
      /* only the code byte and its pad: the length word lies past the end */
      char raw[4] = { (char) 0xff, 0, 0, 0};
      char *buf = tail_buffer (raw, sizeof (raw));
      cubpacking::unpacker up (buf, sizeof (raw));
      cubmem::extensible_block blk;
      up.unpack_string_to_memblock (blk);
      return up.has_error () ? 0 : 1;
    }

    static int
    case_short_string_past_end ()
    {
      /* short string declares 200 bytes, buffer holds 7 */
      char raw[8] = { (char) 200, 'a', 'b', 'c', 'd', 'e', 'f', 'g'};
      char *buf = tail_buffer (raw, sizeof (raw));
      cubpacking::unpacker up (buf, sizeof (raw));
      std::string str;
      up.unpack_string (str);
      return up.has_error () && str.empty () ? 0 : 1;
    }

    static int
    case_error_is_sticky ()
    {
      /* an int array declares 1000 entries and fails the range check; the int right after the count must not be read */
      char raw[8];
      OR_PUT_INT (raw, 1000);
      OR_PUT_INT (raw + 4, 77);
      char *buf = tail_buffer (raw, sizeof (raw));
      cubpacking::unpacker up (buf, sizeof (raw));
      std::vector<int> array (1000, 0);
      int i = 0;
      up.unpack_int_array (array.data (), 1000);
      up.unpack_int (i);
      return up.has_error () && i == 0 ? 0 : 1;
    }

    static int
    case_int_array_count_over_capacity ()
    {
      /* the stream says 64 ints; the caller's array holds 4 and ends at the guard page */
      const int count = 64;
      std::vector<char> raw (OR_INT_SIZE * (count + 1));
      OR_PUT_INT (raw.data (), count);
      for (int k = 0; k < count; k++)
	{
	  OR_PUT_INT (raw.data () + OR_INT_SIZE * (k + 1), k);
	}
      char *buf = tail_buffer (raw.data (), raw.size ());
      char zero[OR_INT_SIZE * 4] = {0};
      int *array = (int *) tail_buffer (zero, sizeof (zero));
      cubpacking::unpacker up (buf, raw.size ());
      up.unpack_int_array (array, 4);
      return up.has_error () ? 0 : 1;
    }

    static int
    case_align_past_end_writes_nothing ()
    {
      /* the unpacker sees 5 bytes: an int, then a bigint whose alignment pads past the end; the bytes after the
       * end belong to someone else and must not be touched */
      alignas (8) char raw[16];
      memset (raw, 0xab, sizeof (raw));
      OR_PUT_INT (raw, 7);
      cubpacking::unpacker up (raw, 5);
      int i = 0;
      std::int64_t b = 0;
      up.unpack_int (i);
      up.unpack_bigint (b);
      for (size_t k = 5; k < sizeof (raw); k++)
	{
	  if ((unsigned char) raw[k] != 0xab)
	    {
	      return 1;
	    }
	}
      return up.has_error () ? 0 : 1;
    }

    static int
    case_struct_count_negative ()
    {
      /* an oid_get_request whose attribute-name count is -1: an error, not an empty list */
      alignas (8) char raw[64] = {0};
      cubpacking::packer pk (raw, sizeof (raw));
      OID oid = OID_INITIALIZER;
      pk.pack_oid (oid);
      pk.pack_int (-1);
      cubpacking::unpacker up (raw, pk.get_curr_ptr () - raw);
      cubmethod::oid_get_request req;
      req.unpack (up);
      return up.has_error () && req.attr_names.empty () ? 0 : 1;
    }

    static int
    case_execute_info_count_negative ()
    {
      /* an execute_info whose column-info count is -1, then has_call_info false */
      alignas (8) char raw[128] = {0};
      cubpacking::packer pk (raw, sizeof (raw));
      pk.pack_int (1);
      pk.pack_int (0);
      cubmethod::query_result_info qresult;
      qresult.pack (pk);
      pk.pack_int (-1);
      pk.pack_bool (false);
      cubpacking::unpacker up (raw, pk.get_curr_ptr () - raw);
      cubmethod::execute_info info;
      info.unpack (up);
      return up.has_error () && info.column_infos.empty () ? 0 : 1;
    }

    static int
    case_pl_arg_count_huge ()
    {
      /* a PL argument list whose count is 2^20 with no mode or type behind it */
      alignas (8) char raw[16] = {0};
      cubpacking::packer pk (raw, sizeof (raw));
      pk.pack_int (1 << 20);
      cubpacking::unpacker up (raw, pk.get_curr_ptr () - raw);
      cubpl::pl_arg arg;
      arg.unpack (up);
      return up.has_error () && arg.arg_size == 0 ? 0 : 1;
    }

    static int
    case_pl_signature_array_count_negative ()
    {
      /* a PL signature array whose count is -1: an error, not an empty array */
      alignas (8) char raw[16] = {0};
      cubpacking::packer pk (raw, sizeof (raw));
      pk.pack_int (-1);
      cubpacking::unpacker up (raw, pk.get_curr_ptr () - raw);
      cubpl::pl_signature_array sig_array;
      sig_array.unpack (up);
      return up.has_error () && sig_array.num_sigs == 0 ? 0 : 1;
    }

    static int
    case_load_args_repartition_count_huge ()
    {
      /* loaddb arguments end with the counts of two empty lists, the tables and the partitions to repartition: each
       * count in turn says 2^40 with no name behind it */
      for (int from_end = 1; from_end <= 2; from_end++)
	{
	  alignas (8) char raw[1024] = {0};
	  cubload::load_args packed;
	  cubpacking::packer pk (raw, sizeof (raw));
	  packed.pack (pk);
	  std::int64_t count = ((std::int64_t) 1) << 40;
	  OR_PUT_INT64 (raw + (pk.get_curr_ptr () - raw) - from_end * OR_BIGINT_SIZE, &count);
	  cubpacking::unpacker up (raw, pk.get_curr_ptr () - raw);
	  cubload::load_args args;
	  args.unpack (up);
	  if (!up.has_error () || !args.repartition_tables.empty () || !args.repartition_partitions.empty ())
	    {
	      return 1;
	    }
	}
      return 0;
    }

    static int
    case_vector_count_huge ()
    {
      /* a vector count of 2^40 with no elements behind it */
      alignas (8) char raw[8];
      std::int64_t count = ((std::int64_t) 1) << 40;
      OR_PUT_INT64 (raw, &count);
      cubpacking::unpacker up (raw, sizeof (raw));
      std::vector<int> v;
      up.unpack_all (v);
      return up.has_error () && v.empty () ? 0 : 1;
    }

    static int
    case_vector_count_negative ()
    {
      /* a negative vector count is an input error, not an empty vector */
      alignas (8) char raw[8];
      std::int64_t count = -1;
      OR_PUT_INT64 (raw, &count);
      cubpacking::unpacker up (raw, sizeof (raw));
      std::vector<int> v;
      up.unpack_all (v);
      return up.has_error () && v.empty () ? 0 : 1;
    }

    static int
    case_buffer_length_negative ()
    {
      /* a buffer length the caller sizes its buffer with (record_descriptor::unpack) */
      alignas (8) char raw[4];
      OR_PUT_INT (raw, -1);
      cubpacking::unpacker up (raw, sizeof (raw));
      int len = 0;
      up.peek_unpack_buffer_length (len);
      return up.has_error () && len == 0 ? 0 : 1;
    }

    static int
    case_c_string_longer_than_buffer ()
    {
      /* a 10-byte string into a 4-byte caller buffer */
      alignas (8) char raw[12] = {10, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 0};
      cubpacking::unpacker up (raw, sizeof (raw));
      char out[4] = {0};
      up.unpack_c_string (out, sizeof (out));
      return up.has_error () && out[0] == '\0' ? 0 : 1;
    }

    static int
    case_caller_error_is_kept ()
    {
      /* the caller stops the unpacker for its own failure: nothing more is read and the error stays the caller's */
      alignas (8) char raw[8];
      OR_PUT_INT (raw, 77);
      OR_PUT_INT (raw + 4, 78);
      cubpacking::unpacker up (raw, sizeof (raw));
      up.set_error (ER_OUT_OF_VIRTUAL_MEMORY);
      int i = -1;
      up.unpack_int (i);
      up.set_error ();
      return up.has_error () && i == 0 && up.get_error_code () == ER_OUT_OF_VIRTUAL_MEMORY ? 0 : 1;
    }

    static int
    case_db_value_past_end ()
    {
      /* the value is whole in memory but the message ends inside it: an error and a NULL value, not the value */
      DB_VALUE in, out;
      db_make_bigint (&in, 77);
      cubpacking::packer pk;
      cubmem::extensible_block eb;
      pk.set_buffer_and_pack_all (eb, in);
      const size_t size = pk.get_current_size ();

      cubpacking::unpacker whole (eb.get_ptr (), size);
      whole.unpack_db_value (out);
      if (whole.has_error () || DB_IS_NULL (&out) || db_get_bigint (&out) != 77)
	{
	  return 1;
	}
      cubpacking::unpacker cut (eb.get_ptr (), size - 4);
      cut.unpack_db_value (out);
      int i = -1;
      cut.unpack_int (i);
      return cut.has_error () && DB_IS_NULL (&out) && i == 0 ? 0 : 1;
    }

    static int
    case_exact_size_is_accepted ()
    {
      /* well-formed input that ends at the last byte of the buffer: the checks must not reject the boundary values */
      const size_t lengths[] = { 0, 1, 254, 255, 256 };
      for (size_t len : lengths)
	{
	  const std::string in (len, 'a');
	  const std::vector<int> no_ints;
	  /* the count keeps the total a multiple of 8: the buffer ends at a page, so its start is aligned as packed */
	  const std::vector<int> ints (len < 4 ? 4 : 3, 5);
	  cubpacking::packer pk;
	  cubmem::extensible_block eb;
	  pk.set_buffer_and_pack_all (eb, no_ints, ints, 7);
	  const size_t string_offset = pk.get_current_size ();
	  pk.set_buffer_and_pack_all (eb, no_ints, ints, 7, in);
	  const size_t size = pk.get_current_size ();
	  if (size % 8 != 0)
	    {
	      return SETUP_FAILED;
	    }

	  char *buf = tail_buffer (eb.get_ptr (), size);
	  cubpacking::unpacker up (buf, size);
	  std::vector<int> out_no_ints, out_ints;
	  int i = 0;
	  std::string out;
	  up.unpack_all (out_no_ints, out_ints, i, out);
	  if (up.has_error () || !out_no_ints.empty () || out_ints != ints || i != 7 || out != in)
	    {
	      return 1;
	    }

	  /* without the last byte of the string it must be an error; the length takes 1 byte, or 8 from 255 bytes on */
	  cubpacking::unpacker cut (buf, string_offset + (len < 255 ? 1 : 8) + len - 1);
	  cut.unpack_all (out_no_ints, out_ints, i, out);
	  if (!cut.has_error ())
	    {
	      return 1;
	    }
	}
      return 0;
    }

    static int
    run_case (const char *name, int (*fn) ())
    {
      pid_t pid = fork ();
      if (pid < 0)
	{
	  std::cout << "    malformed " << name << ": fork failed, errno " << errno << std::endl;
	  return 1;
	}
      if (pid == 0)
	{
	  _exit (fn ());
	}
      int status = 0;
      pid_t waited;
      do
	{
	  waited = waitpid (pid, &status, 0);
	}
      while (waited < 0 && errno == EINTR);
      if (waited != pid)
	{
	  std::cout << "    malformed " << name << ": waitpid failed, errno " << errno << std::endl;
	  return 1;
	}
      if (WIFEXITED (status) && WEXITSTATUS (status) == 0)
	{
	  std::cout << "    malformed " << name << ": ok" << std::endl;
	  return 0;
	}
      if (WIFSIGNALED (status))
	{
	  std::cout << "    malformed " << name << ": signal " << WTERMSIG (status) << std::endl;
	}
      else if (WIFEXITED (status) && WEXITSTATUS (status) == SETUP_FAILED)
	{
	  std::cout << "    malformed " << name << ": guard page setup failed" << std::endl;
	}
      else
	{
	  std::cout << "    malformed " << name << ": no error reported" << std::endl;
	}
      return 1;
    }
  }
#endif /* !WINDOWS */

  int test_packing_malformed (void)
  {
#if defined (WINDOWS)
    /* the cases need a guard page and a child process per case (mmap, fork) */
    std::cout << "    malformed: skipped on Windows" << std::endl;
    return NO_ERROR;
#else /* WINDOWS */
    int failed = 0;
    /* an input error is reported with er_set (): the error manager must be up, writing to stderr */
    if (er_init (NULL, ER_NEVER_EXIT) != NO_ERROR)
      {
	return ER_FAILED;
      }
    failed += malformed::run_case ("memblock_length_minus_one", malformed::case_memblock_length_minus_one);
    failed += malformed::run_case ("large_string_length_word_past_end",
				   malformed::case_large_string_length_word_past_end);
    failed += malformed::run_case ("short_string_past_end", malformed::case_short_string_past_end);
    failed += malformed::run_case ("error_is_sticky", malformed::case_error_is_sticky);
    failed += malformed::run_case ("int_array_count_over_capacity", malformed::case_int_array_count_over_capacity);
    failed += malformed::run_case ("align_past_end_writes_nothing", malformed::case_align_past_end_writes_nothing);
    failed += malformed::run_case ("vector_count_huge", malformed::case_vector_count_huge);
    failed += malformed::run_case ("vector_count_negative", malformed::case_vector_count_negative);
    failed += malformed::run_case ("struct_count_negative", malformed::case_struct_count_negative);
    failed += malformed::run_case ("execute_info_count_negative", malformed::case_execute_info_count_negative);
    failed += malformed::run_case ("pl_arg_count_huge", malformed::case_pl_arg_count_huge);
    failed += malformed::run_case ("pl_signature_array_count_negative",
				   malformed::case_pl_signature_array_count_negative);
    failed += malformed::run_case ("load_args_repartition_count_huge",
				   malformed::case_load_args_repartition_count_huge);
    failed += malformed::run_case ("buffer_length_negative", malformed::case_buffer_length_negative);
    failed += malformed::run_case ("c_string_longer_than_buffer", malformed::case_c_string_longer_than_buffer);
    failed += malformed::run_case ("caller_error_is_kept", malformed::case_caller_error_is_kept);
    failed += malformed::run_case ("db_value_past_end", malformed::case_db_value_past_end);
    failed += malformed::run_case ("exact_size_is_accepted", malformed::case_exact_size_is_accepted);
    return failed == 0 ? NO_ERROR : ER_FAILED;
#endif /* WINDOWS */
  }
}
