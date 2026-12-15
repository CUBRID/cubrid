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
 * vector_filter_expr.cpp - Server-side Partial Vector Index Predicate IR,
 *                          3-Valued SQL Evaluator, and Sound CNF Implication Checker (WP-14)
 */

#include "vector_filter_expr.hpp"

#include "dbtype.h"
#include "heap_file.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "thread_entry.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{
  namespace
  {
    /* Minimal self-contained JSON cursor for VectorFilterExpr parsing. */
    struct JsonCursor
    {
      const char *p = nullptr;
      const char *end = nullptr;

      void skip_ws () noexcept
      {
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
	  {
	    ++p;
	  }
      }

      bool consume (char c) noexcept
      {
	skip_ws ();
	if (p < end && *p == c)
	  {
	    ++p;
	    return true;
	  }
	return false;
      }

      bool peek (char c) noexcept
      {
	skip_ws ();
	return (p < end && *p == c);
      }

      bool parse_string (std::string &out)
      {
	skip_ws ();
	if (p >= end || *p != '"')
	  {
	    return false;
	  }
	++p;
	out.clear ();
	while (p < end)
	  {
	    char ch = *p++;
	    if (ch == '"')
	      {
		return true;
	      }
	    if (ch == '\\')
	      {
		if (p >= end)
		  {
		    return false;
		  }
		char esc = *p++;
		switch (esc)
		  {
		  case '"':
		  case '\\':
		  case '/':
		    out.push_back (esc);
		    break;
		  case 'n':
		    out.push_back ('\n');
		    break;
		  case 'r':
		    out.push_back ('\r');
		    break;
		  case 't':
		    out.push_back ('\t');
		    break;
		  default:
		    out.push_back (esc);
		    break;
		  }
	      }
	    else
	      {
		out.push_back (ch);
	      }
	  }
	return false;
      }

      bool parse_int64 (int64_t &out) noexcept
      {
	skip_ws ();
	if (p >= end)
	  {
	    return false;
	  }
	char *ep = nullptr;
	long long v = std::strtoll (p, &ep, 10);
	if (ep == p)
	  {
	    return false;
	  }
	p = ep;
	out = static_cast<int64_t> (v);
	return true;
      }

      bool parse_double (double &out) noexcept
      {
	skip_ws ();
	if (p >= end)
	  {
	    return false;
	  }
	char *ep = nullptr;
	double v = std::strtod (p, &ep);
	if (ep == p)
	  {
	    return false;
	  }
	p = ep;
	out = v;
	return true;
      }

      bool parse_bool (bool &out) noexcept
      {
	skip_ws ();
	if (end - p >= 4 && std::memcmp (p, "true", 4) == 0)
	  {
	    p += 4;
	    out = true;
	    return true;
	  }
	if (end - p >= 5 && std::memcmp (p, "false", 5) == 0)
	  {
	    p += 5;
	    out = false;
	    return true;
	  }
	return false;
      }

      bool skip_value ();

      bool skip_object ()
      {
	if (!consume ('{'))
	  {
	    return false;
	  }
	if (consume ('}'))
	  {
	    return true;
	  }
	while (true)
	  {
	    std::string k;
	    if (!parse_string (k) || !consume (':') || !skip_value ())
	      {
		return false;
	      }
	    if (consume ('}'))
	      {
		return true;
	      }
	    if (!consume (','))
	      {
		return false;
	      }
	  }
      }

      bool skip_array ()
      {
	if (!consume ('['))
	  {
	    return false;
	  }
	if (consume (']'))
	  {
	    return true;
	  }
	while (true)
	  {
	    if (!skip_value ())
	      {
		return false;
	      }
	    if (consume (']'))
	      {
		return true;
	      }
	    if (!consume (','))
	      {
		return false;
	      }
	  }
      }

      bool parse_literal_object (VectorFilterLiteral &lit)
      {
	if (!consume ('{'))
	  {
	    return false;
	  }
	std::string type_tag;
	std::string raw_s;
	int64_t raw_i = 0;
	double raw_d = 0.0;
	bool raw_b = false;
	bool has_s = false, has_i = false, has_d = false, has_b = false;

	if (!consume ('}'))
	  {
	    while (true)
	      {
		std::string key;
		if (!parse_string (key) || !consume (':'))
		  {
		    return false;
		  }
		if (key == "t")
		  {
		    if (!parse_string (type_tag))
		      {
			return false;
		      }
		  }
		else if (key == "v")
		  {
		    skip_ws ();
		    if (peek ('"'))
		      {
			if (!parse_string (raw_s))
			  {
			    return false;
			  }
			has_s = true;
		      }
		    else if (end - p >= 4 && std::memcmp (p, "null", 4) == 0)
		      {
			p += 4;
		      }
		    else if ((end - p >= 4 && std::memcmp (p, "true", 4) == 0)
			     || (end - p >= 5 && std::memcmp (p, "false", 5) == 0))
		      {
			if (!parse_bool (raw_b))
			  {
			    return false;
			  }
			has_b = true;
		      }
		    else
		      {
			const char *save = p;
			if (!parse_double (raw_d))
			  {
			    return false;
			  }
			has_d = true;
			const char *after_d = p;
			p = save;
			int64_t tmp_i = 0;
			if (parse_int64 (tmp_i) && p == after_d)
			  {
			    raw_i = tmp_i;
			    has_i = true;
			  }
			else
			  {
			    p = after_d;
			  }
		      }
		  }
		else
		  {
		    if (!skip_value ())
		      {
			return false;
		      }
		  }
		if (consume ('}'))
		  {
		    break;
		  }
		if (!consume (','))
		  {
		    return false;
		  }
	      }
	  }

	if (type_tag == "i")
	  {
	    lit.kind = VectorFilterLiteral::Kind::INT64;
	    lit.i64 = has_i ? raw_i : static_cast<int64_t> (raw_d);
	    return true;
	  }
	if (type_tag == "d")
	  {
	    lit.kind = VectorFilterLiteral::Kind::DOUBLE;
	    lit.f64 = has_d ? raw_d : static_cast<double> (raw_i);
	    return true;
	  }
	if (type_tag == "s")
	  {
	    lit.kind = VectorFilterLiteral::Kind::STRING;
	    lit.str = has_s ? raw_s : "";
	    return true;
	  }
	if (type_tag == "b")
	  {
	    lit.kind = VectorFilterLiteral::Kind::BOOL_VAL;
	    lit.b = has_b ? raw_b : (raw_i != 0);
	    return true;
	  }
	lit.kind = VectorFilterLiteral::Kind::NULL_VAL;
	return true;
      }

      bool parse_node (VectorFilterNode &node)
      {
	if (!consume ('{'))
	  {
	    return false;
	  }
	std::string op_str;
	std::string type_tag;
	std::string raw_s;
	int64_t raw_i = 0;
	double raw_d = 0.0;
	bool raw_b = false;
	bool has_s = false, has_i = false, has_d = false, has_b = false;

	if (!consume ('}'))
	  {
	    while (true)
	      {
		std::string key;
		if (!parse_string (key) || !consume (':'))
		  {
		    return false;
		  }
		if (key == "op")
		  {
		    if (!parse_string (op_str))
		      {
			return false;
		      }
		  }
		else if (key == "aid")
		  {
		    int64_t aid = -1;
		    if (!parse_int64 (aid))
		      {
			return false;
		      }
		    node.attr_id = static_cast<ATTR_ID> (aid);
		  }
		else if (key == "col")
		  {
		    if (!parse_string (node.col_name))
		      {
			return false;
		      }
		  }
		else if (key == "t")
		  {
		    if (!parse_string (type_tag))
		      {
			return false;
		      }
		  }
		else if (key == "v")
		  {
		    skip_ws ();
		    if (peek ('"'))
		      {
			if (!parse_string (raw_s))
			  {
			    return false;
			  }
			has_s = true;
		      }
		    else if (end - p >= 4 && std::memcmp (p, "null", 4) == 0)
		      {
			p += 4;
		      }
		    else if ((end - p >= 4 && std::memcmp (p, "true", 4) == 0)
			     || (end - p >= 5 && std::memcmp (p, "false", 5) == 0))
		      {
			if (!parse_bool (raw_b))
			  {
			    return false;
			  }
			has_b = true;
		      }
		    else
		      {
			const char *save = p;
			if (!parse_double (raw_d))
			  {
			    return false;
			  }
			has_d = true;
			const char *after_d = p;
			p = save;
			int64_t tmp_i = 0;
			if (parse_int64 (tmp_i) && p == after_d)
			  {
			    raw_i = tmp_i;
			    has_i = true;
			  }
			else
			  {
			    p = after_d;
			  }
		      }
		  }
		else if (key == "ch")
		  {
		    if (!consume ('['))
		      {
			return false;
		      }
		    if (!consume (']'))
		      {
			while (true)
			  {
			    VectorFilterNode child;
			    if (!parse_node (child))
			      {
				return false;
			      }
			    node.children.push_back (std::move (child));
			    if (consume (']'))
			      {
				break;
			      }
			    if (!consume (','))
			      {
				return false;
			      }
			  }
		      }
		  }
		else if (key == "vals")
		  {
		    if (!consume ('['))
		      {
			return false;
		      }
		    if (!consume (']'))
		      {
			while (true)
			  {
			    VectorFilterLiteral lv;
			    if (!parse_literal_object (lv))
			      {
				return false;
			      }
			    node.in_lits.push_back (std::move (lv));
			    if (consume (']'))
			      {
				break;
			      }
			    if (!consume (','))
			      {
				return false;
			      }
			  }
		      }
		  }
		else
		  {
		    if (!skip_value ())
		      {
			return false;
		      }
		  }
		if (consume ('}'))
		  {
		    break;
		  }
		if (!consume (','))
		  {
		    return false;
		  }
	      }
	  }

	if (op_str == "AND")
	  {
	    node.kind = VectorFilterNode::Kind::AND;
	  }
	else if (op_str == "OR")
	  {
	    node.kind = VectorFilterNode::Kind::OR;
	  }
	else if (op_str == "NOT")
	  {
	    node.kind = VectorFilterNode::Kind::NOT;
	  }
	else if (op_str == "IS_NULL")
	  {
	    node.kind = VectorFilterNode::Kind::IS_NULL;
	  }
	else if (op_str == "IS_NOT_NULL")
	  {
	    node.kind = VectorFilterNode::Kind::IS_NOT_NULL;
	  }
	else if (op_str == "IN")
	  {
	    node.kind = VectorFilterNode::Kind::IN_LIST;
	  }
	else if (op_str == "NOT_IN")
	  {
	    node.kind = VectorFilterNode::Kind::NOT_IN_LIST;
	  }
	else if (op_str == "EQ" || op_str == "NE" || op_str == "LT"
		 || op_str == "LE" || op_str == "GT" || op_str == "GE")
	  {
	    node.kind = VectorFilterNode::Kind::CMP;
	    if (op_str == "EQ")
	      {
		node.cmp_op = VectorFilterNode::CmpOp::EQ;
	      }
	    else if (op_str == "NE")
	      {
		node.cmp_op = VectorFilterNode::CmpOp::NE;
	      }
	    else if (op_str == "LT")
	      {
		node.cmp_op = VectorFilterNode::CmpOp::LT;
	      }
	    else if (op_str == "LE")
	      {
		node.cmp_op = VectorFilterNode::CmpOp::LE;
	      }
	    else if (op_str == "GT")
	      {
		node.cmp_op = VectorFilterNode::CmpOp::GT;
	      }
	    else
	      {
		node.cmp_op = VectorFilterNode::CmpOp::GE;
	      }

	    if (type_tag == "i")
	      {
		node.lit.kind = VectorFilterLiteral::Kind::INT64;
		node.lit.i64 = has_i ? raw_i : static_cast<int64_t> (raw_d);
	      }
	    else if (type_tag == "d")
	      {
		node.lit.kind = VectorFilterLiteral::Kind::DOUBLE;
		node.lit.f64 = has_d ? raw_d : static_cast<double> (raw_i);
	      }
	    else if (type_tag == "s")
	      {
		node.lit.kind = VectorFilterLiteral::Kind::STRING;
		node.lit.str = has_s ? raw_s : "";
	      }
	    else if (type_tag == "b")
	      {
		node.lit.kind = VectorFilterLiteral::Kind::BOOL_VAL;
		node.lit.b = has_b ? raw_b : (raw_i != 0);
	      }
	    else
	      {
		node.lit.kind = VectorFilterLiteral::Kind::NULL_VAL;
	      }
	  }
	else
	  {
	    return false;
	  }
	return true;
      }
    };

    bool
    JsonCursor::skip_value ()
    {
      skip_ws ();
      if (p >= end)
	{
	  return false;
	}
      if (*p == '{')
	{
	  return skip_object ();
	}
      if (*p == '[')
	{
	  return skip_array ();
	}
      if (*p == '"')
	{
	  std::string tmp;
	  return parse_string (tmp);
	}
      if (end - p >= 4 && std::memcmp (p, "null", 4) == 0)
	{
	  p += 4;
	  return true;
	}
      bool b = false;
      if (parse_bool (b))
	{
	  return true;
	}
      double d = 0.0;
      return parse_double (d);
    }

    bool
    ci_equal (const std::string &a, const std::string &b) noexcept
    {
      if (a.size () != b.size ())
	{
	  return false;
	}
      for (size_t i = 0; i < a.size (); ++i)
	{
	  if (std::tolower (static_cast<unsigned char> (a[i]))
	      != std::tolower (static_cast<unsigned char> (b[i])))
	    {
	      return false;
	    }
	}
      return true;
    }

    bool
    same_column (const VectorFilterNode &a, const VectorFilterNode &b) noexcept
    {
      if (a.attr_id >= 0 && b.attr_id >= 0)
	{
	  return a.attr_id == b.attr_id;
	}
      if (!a.col_name.empty () && !b.col_name.empty ())
	{
	  return ci_equal (a.col_name, b.col_name);
	}
      return false;
    }

    /* Exact comparison between int64_t and double without 53-bit precision loss.
     * Returns -2 if d is NaN (incomparable). */
    int
    compare_int64_double (int64_t i, double d) noexcept
    {
      if (std::isnan (d))
	{
	  return -2;
	}
      /* -2^63 and +2^63 are exact in IEEE-754 double. */
      if (d < -9223372036854775808.0)
	{
	  return 1;
	}
      if (d >= 9223372036854775808.0)
	{
	  return -1;
	}
      double f = std::floor (d);
      int64_t fi = static_cast<int64_t> (f);
      if (i < fi)
	{
	  return -1;
	}
      if (i > fi)
	{
	  return 1;
	}
      return (d > f) ? -1 : 0;
    }

    int
    compare_literals (const VectorFilterLiteral &a, const VectorFilterLiteral &b, bool &comparable) noexcept
    {
      comparable = false;
      if (a.kind == VectorFilterLiteral::Kind::NULL_VAL || b.kind == VectorFilterLiteral::Kind::NULL_VAL)
	{
	  return 0;
	}
      if (a.kind == VectorFilterLiteral::Kind::INT64 && b.kind == VectorFilterLiteral::Kind::INT64)
	{
	  comparable = true;
	  return (a.i64 < b.i64) ? -1 : (a.i64 > b.i64 ? 1 : 0);
	}
      if (a.kind == VectorFilterLiteral::Kind::INT64 && b.kind == VectorFilterLiteral::Kind::DOUBLE)
	{
	  int c = compare_int64_double (a.i64, b.f64);
	  if (c == -2)
	    {
	      return 0;
	    }
	  comparable = true;
	  return c;
	}
      if (a.kind == VectorFilterLiteral::Kind::DOUBLE && b.kind == VectorFilterLiteral::Kind::INT64)
	{
	  int c = compare_int64_double (b.i64, a.f64);
	  if (c == -2)
	    {
	      return 0;
	    }
	  comparable = true;
	  return -c;
	}
      if (a.is_numeric () && b.is_numeric ())
	{
	  double da = a.as_double ();
	  double db = b.as_double ();
	  if (std::isnan (da) || std::isnan (db))
	    {
	      return 0;
	    }
	  comparable = true;
	  return (da < db) ? -1 : (da > db ? 1 : 0);
	}
      if (a.kind == VectorFilterLiteral::Kind::STRING && b.kind == VectorFilterLiteral::Kind::STRING)
	{
	  comparable = true;
	  int c = a.str.compare (b.str);
	  return (c < 0) ? -1 : (c > 0 ? 1 : 0);
	}
      if (a.kind == VectorFilterLiteral::Kind::BOOL_VAL && b.kind == VectorFilterLiteral::Kind::BOOL_VAL)
	{
	  comparable = true;
	  return (a.b == b.b) ? 0 : (a.b ? 1 : -1);
	}
      return 0;
    }

    bool
    literals_equal (const VectorFilterLiteral &a, const VectorFilterLiteral &b) noexcept
    {
      bool comp = false;
      int c = compare_literals (a, b, comp);
      return comp && c == 0;
    }

    bool
    extract_dbval_as_numeric (const DB_VALUE *v, bool &is_int, int64_t &i64, double &f64) noexcept
    {
      if (v == nullptr || DB_IS_NULL (v))
	{
	  return false;
	}
      switch (DB_VALUE_TYPE (v))
	{
	case DB_TYPE_SHORT:
	  is_int = true;
	  i64 = static_cast<int64_t> (db_get_short (v));
	  f64 = static_cast<double> (i64);
	  return true;
	case DB_TYPE_INTEGER:
	  is_int = true;
	  i64 = static_cast<int64_t> (db_get_int (v));
	  f64 = static_cast<double> (i64);
	  return true;
	case DB_TYPE_BIGINT:
	  is_int = true;
	  i64 = static_cast<int64_t> (db_get_bigint (v));
	  f64 = static_cast<double> (i64);
	  return true;
	case DB_TYPE_FLOAT:
	  is_int = false;
	  f64 = static_cast<double> (db_get_float (v));
	  return true;
	case DB_TYPE_DOUBLE:
	  is_int = false;
	  f64 = db_get_double (v);
	  return true;
	case DB_TYPE_NUMERIC:
	  {
	    DB_VALUE cast_v;
	    db_make_null (&cast_v);
	    if (tp_value_cast (v, &cast_v, &tp_Double_domain, false) == DOMAIN_COMPATIBLE
		&& !DB_IS_NULL (&cast_v))
	      {
		is_int = false;
		f64 = db_get_double (&cast_v);
		pr_clear_value (&cast_v);
		return true;
	      }
	    pr_clear_value (&cast_v);
	    return false;
	  }
	default:
	  return false;
	}
    }

    bool
    extract_dbval_as_string (const DB_VALUE *v, std::string &out) noexcept
    {
      if (v == nullptr || DB_IS_NULL (v))
	{
	  return false;
	}
      DB_TYPE t = DB_VALUE_TYPE (v);
      if (t == DB_TYPE_VARCHAR || t == DB_TYPE_CHAR)
	{
	  const char *s = db_get_string (v);
	  int sz = db_get_string_size (v);
	  if (s == nullptr || sz < 0)
	    {
	      return false;
	    }
	  if (t == DB_TYPE_CHAR)
	    {
	      while (sz > 0 && s[sz - 1] == ' ')
		{
		  --sz;
		}
	    }
	  out.assign (s, static_cast<size_t> (sz));
	  return true;
	}
      return false;
    }

    /* Compare DB_VALUE vs VectorFilterLiteral. Returns -2 if NULL/incomparable. */
    int
    compare_dbval_literal (const DB_VALUE *v, const VectorFilterLiteral &lit) noexcept
    {
      if (v == nullptr || DB_IS_NULL (v) || lit.kind == VectorFilterLiteral::Kind::NULL_VAL)
	{
	  return -2;
	}
      if (lit.is_numeric () || lit.kind == VectorFilterLiteral::Kind::BOOL_VAL)
	{
	  bool is_int = false;
	  int64_t vi = 0;
	  double vd = 0.0;
	  if (!extract_dbval_as_numeric (v, is_int, vi, vd))
	    {
	      return -2;
	    }
	  if (is_int && lit.kind == VectorFilterLiteral::Kind::INT64)
	    {
	      return (vi < lit.i64) ? -1 : (vi > lit.i64 ? 1 : 0);
	    }
	  if (is_int && lit.kind == VectorFilterLiteral::Kind::DOUBLE)
	    {
	      return compare_int64_double (vi, lit.f64);
	    }
	  if (!is_int && lit.kind == VectorFilterLiteral::Kind::INT64)
	    {
	      int c = compare_int64_double (lit.i64, vd);
	      return (c == -2) ? -2 : -c;
	    }
	  double ld = (lit.kind == VectorFilterLiteral::Kind::BOOL_VAL)
		      ? (lit.b ? 1.0 : 0.0) : lit.as_double ();
	  if (std::isnan (vd) || std::isnan (ld))
	    {
	      return -2;
	    }
	  return (vd < ld) ? -1 : (vd > ld ? 1 : 0);
	}
      if (lit.kind == VectorFilterLiteral::Kind::STRING)
	{
	  std::string vs;
	  if (!extract_dbval_as_string (v, vs))
	    {
	      return -2;
	    }
	  int c = vs.compare (lit.str);
	  return (c < 0) ? -1 : (c > 0 ? 1 : 0);
	}
      return -2;
    }

    void
    flatten_and (const VectorFilterNode &node, std::vector<const VectorFilterNode *> &out)
    {
      if (node.kind == VectorFilterNode::Kind::AND)
	{
	  for (const auto &ch : node.children)
	    {
	      flatten_and (ch, out);
	    }
	}
      else if (node.kind != VectorFilterNode::Kind::NONE)
	{
	  out.push_back (&node);
	}
    }

    bool
    node_exact_equal (const VectorFilterNode &a, const VectorFilterNode &b) noexcept
    {
      if (a.kind != b.kind)
	{
	  return false;
	}
      switch (a.kind)
	{
	case VectorFilterNode::Kind::AND:
	case VectorFilterNode::Kind::OR:
	case VectorFilterNode::Kind::NOT:
	  if (a.children.size () != b.children.size ())
	    {
	      return false;
	    }
	  for (size_t i = 0; i < a.children.size (); ++i)
	    {
	      if (!node_exact_equal (a.children[i], b.children[i]))
		{
		  return false;
		}
	    }
	  return true;
	case VectorFilterNode::Kind::IS_NULL:
	case VectorFilterNode::Kind::IS_NOT_NULL:
	  return same_column (a, b);
	case VectorFilterNode::Kind::CMP:
	  return same_column (a, b) && a.cmp_op == b.cmp_op && literals_equal (a.lit, b.lit);
	case VectorFilterNode::Kind::IN_LIST:
	case VectorFilterNode::Kind::NOT_IN_LIST:
	  if (!same_column (a, b))
	    {
	      return false;
	    }
	  for (const auto &la : a.in_lits)
	    {
	      bool found = false;
	      for (const auto &lb : b.in_lits)
		{
		  if (literals_equal (la, lb))
		    {
		      found = true;
		      break;
		    }
		}
	      if (!found)
		{
		  return false;
		}
	    }
	  for (const auto &lb : b.in_lits)
	    {
	      bool found = false;
	      for (const auto &la : a.in_lits)
		{
		  if (literals_equal (la, lb))
		    {
		      found = true;
		      break;
		    }
		}
	      if (!found)
		{
		  return false;
		}
	    }
	  return true;
	default:
	  return false;
	}
    }

    /* Sound single-conjunct implication: does q provably imply idx? */
    bool
    conjunct_implies (const VectorFilterNode &q, const VectorFilterNode &idx) noexcept
    {
      if (node_exact_equal (q, idx))
	{
	  return true;
	}

      /* If idx is OR(a, b, ...), q implies idx if q implies ANY branch. */
      if (idx.kind == VectorFilterNode::Kind::OR)
	{
	  for (const auto &branch : idx.children)
	    {
	      if (conjunct_implies (q, branch))
		{
		  return true;
		}
	    }
	  return false;
	}

      /* If idx is IS_NOT_NULL on col, any non-null comparison or IN on same col implies it. */
      if (idx.kind == VectorFilterNode::Kind::IS_NOT_NULL)
	{
	  if ((q.kind == VectorFilterNode::Kind::CMP || q.kind == VectorFilterNode::Kind::IN_LIST)
	      && same_column (q, idx))
	    {
	      return true;
	    }
	  return false;
	}

      /* If idx is IN_LIST: q can be EQ(c) with c in idx.in_lits, or IN_LIST subset of idx.in_lits. */
      if (idx.kind == VectorFilterNode::Kind::IN_LIST && same_column (q, idx))
	{
	  if (q.kind == VectorFilterNode::Kind::CMP && q.cmp_op == VectorFilterNode::CmpOp::EQ)
	    {
	      for (const auto &il : idx.in_lits)
		{
		  if (literals_equal (q.lit, il))
		    {
		      return true;
		    }
		}
	      return false;
	    }
	  if (q.kind == VectorFilterNode::Kind::IN_LIST && !q.in_lits.empty ())
	    {
	      for (const auto &ql : q.in_lits)
		{
		  bool in_idx = false;
		  for (const auto &il : idx.in_lits)
		    {
		      if (literals_equal (ql, il))
			{
			  in_idx = true;
			  break;
			}
		    }
		  if (!in_idx)
		    {
		      return false;
		    }
		}
	      return true;
	    }
	  return false;
	}

      /* Both are CMP on the same column: check algebraic range implication. */
      if (q.kind == VectorFilterNode::Kind::CMP && idx.kind == VectorFilterNode::Kind::CMP
	  && same_column (q, idx))
	{
	  bool comp = false;
	  int c = compare_literals (q.lit, idx.lit, comp);
	  if (!comp)
	    {
	      return false;
	    }
	  using Op = VectorFilterNode::CmpOp;
	  switch (q.cmp_op)
	    {
	    case Op::EQ:
	      switch (idx.cmp_op)
		{
		case Op::EQ: return c == 0;
		case Op::NE: return c != 0;
		case Op::GT: return c > 0;
		case Op::GE: return c >= 0;
		case Op::LT: return c < 0;
		case Op::LE: return c <= 0;
		}
	      break;
	    case Op::GT:
	      switch (idx.cmp_op)
		{
		case Op::GT: return c >= 0;
		case Op::GE: return c >= 0;
		case Op::NE: return c >= 0;
		default: return false;
		}
	    case Op::GE:
	      switch (idx.cmp_op)
		{
		case Op::GE: return c >= 0;
		case Op::GT: return c > 0;
		case Op::NE: return c > 0;
		default: return false;
		}
	    case Op::LT:
	      switch (idx.cmp_op)
		{
		case Op::LT: return c <= 0;
		case Op::LE: return c <= 0;
		case Op::NE: return c <= 0;
		default: return false;
		}
	    case Op::LE:
	      switch (idx.cmp_op)
		{
		case Op::LE: return c <= 0;
		case Op::LT: return c < 0;
		case Op::NE: return c < 0;
		default: return false;
		}
	    case Op::NE:
	      return (idx.cmp_op == Op::NE && c == 0);
	    }
	}

      return false;
    }

  } /* anonymous namespace */

  std::unique_ptr<VectorFilterExpr>
  VectorFilterExpr::parse_json (const std::string &json) noexcept
  {
    if (json.empty ())
      {
	return nullptr;
      }
    try
      {
	JsonCursor cur;
	cur.p = json.data ();
	cur.end = json.data () + json.size ();
	auto expr = std::make_unique<VectorFilterExpr> ();
	if (!cur.parse_node (expr->root_) || !expr->valid ())
	  {
	    return nullptr;
	  }
	cur.skip_ws ();
	if (cur.p != cur.end)
	  {
	    return nullptr;
	  }
	collect_attrs (expr->root_, expr->attr_ids_);
	std::sort (expr->attr_ids_.begin (), expr->attr_ids_.end ());
	expr->attr_ids_.erase (std::unique (expr->attr_ids_.begin (), expr->attr_ids_.end ()),
			       expr->attr_ids_.end ());
	return expr;
      }
    catch (...)
      {
	return nullptr;
      }
  }

  void
  VectorFilterExpr::collect_attrs (const VectorFilterNode &node, std::vector<ATTR_ID> &out)
  {
    if (node.attr_id >= 0)
      {
	out.push_back (node.attr_id);
      }
    for (const auto &ch : node.children)
      {
	collect_attrs (ch, out);
      }
  }

  bool
  VectorFilterExpr::references_attr (ATTR_ID aid) const noexcept
  {
    return std::binary_search (attr_ids_.begin (), attr_ids_.end (), aid);
  }

  VectorFilterExpr::TriBool
  VectorFilterExpr::eval_node (const VectorFilterNode &node, HEAP_CACHE_ATTRINFO *attr_info) noexcept
  {
    switch (node.kind)
      {
      case VectorFilterNode::Kind::AND:
	{
	  bool saw_unknown = false;
	  for (const auto &ch : node.children)
	    {
	      TriBool r = eval_node (ch, attr_info);
	      if (r == TriBool::T_FALSE)
		{
		  return TriBool::T_FALSE;
		}
	      if (r == TriBool::T_UNKNOWN)
		{
		  saw_unknown = true;
		}
	    }
	  return saw_unknown ? TriBool::T_UNKNOWN : TriBool::T_TRUE;
	}
      case VectorFilterNode::Kind::OR:
	{
	  bool saw_unknown = false;
	  for (const auto &ch : node.children)
	    {
	      TriBool r = eval_node (ch, attr_info);
	      if (r == TriBool::T_TRUE)
		{
		  return TriBool::T_TRUE;
		}
	      if (r == TriBool::T_UNKNOWN)
		{
		  saw_unknown = true;
		}
	    }
	  return saw_unknown ? TriBool::T_UNKNOWN : TriBool::T_FALSE;
	}
      case VectorFilterNode::Kind::NOT:
	{
	  if (node.children.empty ())
	    {
	      return TriBool::T_UNKNOWN;
	    }
	  TriBool r = eval_node (node.children[0], attr_info);
	  if (r == TriBool::T_TRUE)
	    {
	      return TriBool::T_FALSE;
	    }
	  if (r == TriBool::T_FALSE)
	    {
	      return TriBool::T_TRUE;
	    }
	  return TriBool::T_UNKNOWN;
	}
      case VectorFilterNode::Kind::IS_NULL:
	{
	  DB_VALUE *v = heap_attrinfo_access (node.attr_id, attr_info);
	  return (v == nullptr || DB_IS_NULL (v)) ? TriBool::T_TRUE : TriBool::T_FALSE;
	}
      case VectorFilterNode::Kind::IS_NOT_NULL:
	{
	  DB_VALUE *v = heap_attrinfo_access (node.attr_id, attr_info);
	  return (v != nullptr && !DB_IS_NULL (v)) ? TriBool::T_TRUE : TriBool::T_FALSE;
	}
      case VectorFilterNode::Kind::CMP:
	{
	  DB_VALUE *v = heap_attrinfo_access (node.attr_id, attr_info);
	  int c = compare_dbval_literal (v, node.lit);
	  if (c == -2)
	    {
	      return TriBool::T_UNKNOWN;
	    }
	  bool ok = false;
	  switch (node.cmp_op)
	    {
	    case VectorFilterNode::CmpOp::EQ: ok = (c == 0); break;
	    case VectorFilterNode::CmpOp::NE: ok = (c != 0); break;
	    case VectorFilterNode::CmpOp::LT: ok = (c < 0); break;
	    case VectorFilterNode::CmpOp::LE: ok = (c <= 0); break;
	    case VectorFilterNode::CmpOp::GT: ok = (c > 0); break;
	    case VectorFilterNode::CmpOp::GE: ok = (c >= 0); break;
	    }
	  return ok ? TriBool::T_TRUE : TriBool::T_FALSE;
	}
      case VectorFilterNode::Kind::IN_LIST:
      case VectorFilterNode::Kind::NOT_IN_LIST:
	{
	  DB_VALUE *v = heap_attrinfo_access (node.attr_id, attr_info);
	  if (v == nullptr || DB_IS_NULL (v))
	    {
	      return TriBool::T_UNKNOWN;
	    }
	  bool saw_null = false;
	  bool matched = false;
	  for (const auto &lv : node.in_lits)
	    {
	      if (lv.kind == VectorFilterLiteral::Kind::NULL_VAL)
		{
		  saw_null = true;
		  continue;
		}
	      int c = compare_dbval_literal (v, lv);
	      if (c == 0)
		{
		  matched = true;
		  break;
		}
	      if (c == -2)
		{
		  saw_null = true;
		}
	    }
	  TriBool in_res = matched ? TriBool::T_TRUE : (saw_null ? TriBool::T_UNKNOWN : TriBool::T_FALSE);
	  if (node.kind == VectorFilterNode::Kind::IN_LIST)
	    {
	      return in_res;
	    }
	  if (in_res == TriBool::T_TRUE)
	    {
	      return TriBool::T_FALSE;
	    }
	  if (in_res == TriBool::T_FALSE)
	    {
	      return TriBool::T_TRUE;
	    }
	  return TriBool::T_UNKNOWN;
	}
      default:
	return TriBool::T_UNKNOWN;
      }
  }

  bool
  VectorFilterExpr::eval_on_attrinfo (HEAP_CACHE_ATTRINFO *attr_info) const noexcept
  {
    if (!valid () || attr_info == nullptr)
      {
	return false;
      }
    return eval_node (root_, attr_info) == TriBool::T_TRUE;
  }

  bool
  VectorFilterExpr::eval_on_recdes (cubthread::entry *thread_p, const OID &class_oid,
				    const OID &inst_oid, RECDES *recdes) const noexcept
  {
    if (!valid () || thread_p == nullptr || recdes == nullptr || recdes->data == nullptr || recdes->length <= 0)
      {
	return false;
      }
    if (attr_ids_.empty ())
      {
	return false;
      }
    HEAP_CACHE_ATTRINFO attr_info;
    if (heap_attrinfo_start (thread_p, &class_oid, static_cast<int> (attr_ids_.size ()),
			     attr_ids_.data (), &attr_info) != NO_ERROR)
      {
	return false;
      }
    bool res = false;
    if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, recdes, &attr_info) == NO_ERROR)
      {
	res = eval_on_attrinfo (&attr_info);
      }
    heap_attrinfo_end (thread_p, &attr_info);
    return res;
  }

  size_t
  VectorFilterExpr::conjunct_count () const noexcept
  {
    if (!valid ())
      {
	return 0;
      }
    std::vector<const VectorFilterNode *> idx_conjs;
    flatten_and (root_, idx_conjs);
    return idx_conjs.size ();
  }

  bool
  VectorFilterExpr::implied_by (const VectorFilterExpr &index_filter,
				const VectorFilterExpr &query_filter) noexcept
  {
    if (!index_filter.valid () || !query_filter.valid ())
      {
	return false;
      }
    try
      {
	std::vector<const VectorFilterNode *> idx_conjs;
	std::vector<const VectorFilterNode *> q_conjs;
	flatten_and (index_filter.root_, idx_conjs);
	flatten_and (query_filter.root_, q_conjs);

	if (idx_conjs.empty () || q_conjs.empty ())
	  {
	    return false;
	  }

	for (const VectorFilterNode *ic : idx_conjs)
	  {
	    bool implied = false;
	    for (const VectorFilterNode *qc : q_conjs)
	      {
		if (conjunct_implies (*qc, *ic))
		  {
		    implied = true;
		    break;
		  }
	      }
	    if (!implied)
	      {
		return false;
	      }
	  }
	return true;
      }
    catch (...)
      {
	return false;
      }
  }

} /* namespace cubvector */
