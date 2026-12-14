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
 * fold_test_cci.hpp - a driver connection (CCI) to a broker of the test's root
 */

#ifndef _FOLD_TEST_CCI_HPP_
#define _FOLD_TEST_CCI_HPP_

#include "fold_test_env.hpp"

#include "cas_cci.h"

#include <memory>

namespace fold_test
{
  // The outcome of one driver call: code 0, or the error the driver reports.
  struct cci_outcome
  {
    int code = 0;
    std::string message;
    std::vector<std::vector<std::string>> rows;	// NULL comes as "NULL"

    explicit operator bool () const
    {
      return code == 0;
    }

    // The first column of the first row, "" when there is none.
    std::string value () const
    {
      return (rows.empty () || rows[0].empty ()) ? "" : rows[0][0];
    }

    std::string text () const
    {
      return std::to_string (code) + " " + message;
    }
  };

  class driver
  {
    public:
      driver () = default;
      driver (const driver &) = delete;
      driver &operator= (const driver &) = delete;

      ~driver ()
      {
	disconnect ();
      }

      // Connects to the broker on `port`; `properties` is the part of the URL after '?'.
      cci_outcome connect (const std::string &db, int port, const std::string &user = "dba",
			   const std::string &password = "", const std::string &properties = "login_timeout=60000")
      {
	disconnect ();
	std::string url = "cci:cubrid:127.0.0.1:" + std::to_string (port) + ":" + db + ":::?" + properties;
	std::string u = user, p = password;
	T_CCI_ERROR error = {};
	m_handle = cci_connect_with_url_ex (url.data (), u.data (), p.data (), &error);
	return outcome (m_handle < 0 ? m_handle : 0, error);
      }

      bool connected () const
      {
	return m_handle >= 0;
      }

      void disconnect ()
      {
	if (m_handle >= 0)
	  {
	    T_CCI_ERROR error = {};
	    cci_disconnect (m_handle, &error);
	    m_handle = -1;
	  }
      }

      cci_outcome autocommit (bool on)
      {
	return outcome (cci_set_autocommit (m_handle, on ? CCI_AUTOCOMMIT_TRUE : CCI_AUTOCOMMIT_FALSE), T_CCI_ERROR ());
      }

      cci_outcome commit ()
      {
	T_CCI_ERROR error = {};
	return outcome (cci_end_tran (m_handle, CCI_TRAN_COMMIT, &error), error);
      }

      cci_outcome rollback ()
      {
	T_CCI_ERROR error = {};
	return outcome (cci_end_tran (m_handle, CCI_TRAN_ROLLBACK, &error), error);
      }

      cci_outcome savepoint (const std::string &name)
      {
	T_CCI_ERROR error = {};
	std::string n = name;
	return outcome (cci_savepoint (m_handle, CCI_SP_SET, n.data (), &error), error);
      }

      // Prepares and executes one statement and fetches every row of its result as strings.
      cci_outcome sql (const std::string &statement, const std::vector<std::string> &binds = {})
      {
	T_CCI_ERROR error = {};
	const int request = cci_prepare (m_handle, statement.c_str (), 0, &error);
	if (request < 0)
	  {
	    return outcome (request, error);
	  }
	for (size_t i = 0; i < binds.size (); i++)
	  {
	    std::string value = binds[i];
	    const int bound = cci_bind_param (request, (int) i + 1, CCI_A_TYPE_STR, value.data (), CCI_U_TYPE_STRING, 0);
	    if (bound < 0)
	      {
		cci_close_req_handle (request);
		return outcome (bound, error);
	      }
	  }
	const int executed = cci_execute (request, 0, 0, &error);
	cci_outcome result = outcome (executed < 0 ? executed : 0, error);
	if (result)
	  {
	    T_CCI_SQLX_CMD command;
	    int columns = 0;
	    if (cci_get_result_info (request, &command, &columns) != nullptr && columns > 0)
	      {
		while (cci_cursor (request, 1, CCI_CURSOR_CURRENT, &error) == 0 && cci_fetch (request, &error) == 0)
		  {
		    std::vector<std::string> row;
		    for (int c = 1; c <= columns; c++)
		      {
			char *value = nullptr;
			int indicator = 0;
			if (cci_get_data (request, c, CCI_A_TYPE_STR, &value, &indicator) < 0 || indicator < 0
			    || value == nullptr)
			  {
			    row.push_back ("NULL");
			  }
			else
			  {
			    row.emplace_back (value, (size_t) indicator);
			  }
		      }
		    result.rows.push_back (row);
		  }
	      }
	  }
	cci_close_req_handle (request);
	return result;
      }

      int handle () const
      {
	return m_handle;
      }

    private:
      int m_handle = -1;

      static cci_outcome outcome (int code, const T_CCI_ERROR &error)
      {
	cci_outcome o;
	if (code < 0)
	  {
	    // CCI_ER_DBMS: the server's error is in the error buffer
	    o.code = error.err_code != 0 ? error.err_code : code;
	    o.message = error.err_msg;
	  }
	return o;
      }
  };

  // n sessions of the broker at port, each inside a transaction (autocommit off, a query run): they hold n of the
  // server's seats and are never idle. A server's sessions are bounded by max_clients over all brokers (#672), so a
  // test that needs a yield runs its server with max_clients=10 and no DBA reserve and holds nine seats.
  class seat_holders
  {
    public:
      seat_holders (const std::string &db, int port, int n)
      {
	for (int i = 0; i < n; i++)
	  {
	    m_held.emplace_back (new driver);
	    driver &d = *m_held.back ();
	    held += d.connect (db, port) && d.autocommit (false) && d.sql ("select 1");
	  }
      }

      int held = 0;

    private:
      std::vector<std::unique_ptr<driver>> m_held;
  };
}

#endif // _FOLD_TEST_CCI_HPP_
