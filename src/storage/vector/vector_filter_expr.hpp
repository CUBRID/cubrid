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
 * vector_filter_expr.hpp - Server-side Partial Vector Index Predicate IR,
 *                          3-Valued SQL Evaluator, and Sound CNF Implication Checker (WP-14)
 */

#ifndef _VECTOR_FILTER_EXPR_HPP_
#define _VECTOR_FILTER_EXPR_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif

#include "oid.h"
#include "storage_common.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct heap_cache_attrinfo;
typedef struct heap_cache_attrinfo HEAP_CACHE_ATTRINFO;
struct recdes;
typedef struct recdes RECDES;

namespace cubthread
{
  class entry;
}

namespace cubvector
{
  struct VectorFilterLiteral
  {
    enum class Kind : uint8_t
    {
      NULL_VAL = 0,
      INT64 = 1,
      DOUBLE = 2,
      STRING = 3,
      BOOL_VAL = 4
    };

    Kind kind = Kind::NULL_VAL;
    int64_t i64 = 0;
    double f64 = 0.0;
    std::string str;
    bool b = false;

    bool is_numeric () const noexcept
    {
      return kind == Kind::INT64 || kind == Kind::DOUBLE;
    }

    double as_double () const noexcept
    {
      return (kind == Kind::INT64) ? static_cast<double> (i64) : f64;
    }
  };

  struct VectorFilterNode
  {
    enum class Kind : uint8_t
    {
      NONE = 0,
      AND = 1,
      OR = 2,
      NOT = 3,
      CMP = 4,
      IS_NULL = 5,
      IS_NOT_NULL = 6,
      IN_LIST = 7,
      NOT_IN_LIST = 8
    };

    enum class CmpOp : uint8_t
    {
      EQ = 0,
      NE = 1,
      LT = 2,
      LE = 3,
      GT = 4,
      GE = 5
    };

    Kind kind = Kind::NONE;
    ATTR_ID attr_id = -1;
    std::string col_name;
    CmpOp cmp_op = CmpOp::EQ;
    VectorFilterLiteral lit;
    std::vector<VectorFilterLiteral> in_lits;
    std::vector<VectorFilterNode> children;
  };

  class VectorFilterExpr
  {
  public:
    VectorFilterExpr () = default;
    ~VectorFilterExpr () = default;

    /* Parses compact JSON representation produced by pt_vector_filter_to_json(). */
    static std::unique_ptr<VectorFilterExpr> parse_json (const std::string &json) noexcept;

    bool valid () const noexcept
    {
      return root_.kind != VectorFilterNode::Kind::NONE;
    }

    const std::vector<ATTR_ID> &referenced_attr_ids () const noexcept
    {
      return attr_ids_;
    }

    bool references_attr (ATTR_ID aid) const noexcept;

    /* Evaluates predicate on already-populated HEAP_CACHE_ATTRINFO (V_TRUE -> true). */
    bool eval_on_attrinfo (HEAP_CACHE_ATTRINFO *attr_info) const noexcept;

    /* Convenience wrapper: reads referenced attrs from RECDES and evaluates predicate. */
    bool eval_on_recdes (cubthread::entry *thread_p, const OID &class_oid,
			 const OID &inst_oid, RECDES *recdes) const noexcept;

    /* Sound CNF implication check: returns true ONLY when query_filter provably implies index_filter. */
    static bool implied_by (const VectorFilterExpr &index_filter,
			    const VectorFilterExpr &query_filter) noexcept;

    /* Returns number of top-level CNF conjuncts (used to prefer more selective partial indexes). */
    size_t conjunct_count () const noexcept;

  private:
    enum class TriBool : uint8_t
    {
      T_FALSE = 0,
      T_TRUE = 1,
      T_UNKNOWN = 2
    };

    static TriBool eval_node (const VectorFilterNode &node, HEAP_CACHE_ATTRINFO *attr_info) noexcept;
    static void collect_attrs (const VectorFilterNode &node, std::vector<ATTR_ID> &out);

    VectorFilterNode root_;
    std::vector<ATTR_ID> attr_ids_;
  };

} /* namespace cubvector */

#endif /* _VECTOR_FILTER_EXPR_HPP_ */
