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

// MemoryLimit <port> <db> <user> <mode> [values]: what a JDBC client sees of a session's memory
// limits and of the server memory limit (test_fold_memory_limit.cpp). Prints "OBS <name> <value>"
// per observation, then DONE.
//   soft   : SET @v, then 400 distinct statements prepared and run: the reclaims at
//            APPL_SERVER_MAX_SIZE close the connection, which the driver reconnects; then a
//            statement prepared before them, and @v
//   hard   : a transaction inserts a row and runs one statement of <values> IN values, over
//            APPL_SERVER_MAX_SIZE_HARD_LIMIT; then whether the insert stayed, and @v
//   refuse : one statement and a commit
//   switch : (a DBA) inserts, switches to user u676 with login () (which rolls the insert back),
//            then tries a statement and a commit
import java.sql.*;

public class MemoryLimit {
    static void obs(String name, String value) {
        System.out.println("OBS " + name + " " + value);
        System.out.flush();
    }

    static String err(SQLException e) {
        return "ERR " + e.getErrorCode();
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        String url = "jdbc:cubrid:127.0.0.1:" + a[0] + ":" + a[1] + ":::?connectTimeout=30";
        String mode = a[3];
        Connection c;
        try {
            c = DriverManager.getConnection(url, a[2], "");
            obs("connect", "OK");
        } catch (SQLException e) {
            obs("connect", err(e));
            System.out.println("DONE");
            return;
        }
        Statement s = c.createStatement();
        if (mode.equals("refuse")) {
            try {
                s.execute("select 1 from db_root");
                obs("execute", "OK");
            } catch (SQLException e) {
                obs("execute", err(e));
            }
            try {
                c.commit();
                obs("commit", "OK");
            } catch (SQLException e) {
                obs("commit", err(e));
            }
            c.close();
            System.out.println("DONE");
            return;
        }
        c.setAutoCommit(false);
        if (mode.equals("switch")) {
            s.execute("delete from dba.t676 where id = 900003");
            s.execute("insert into dba.t676 values (900003, 'switch')");
            s.execute("call login ('u676', '') on class db_user");
            try {
                s.execute("select 1 from db_root");
                obs("execute", "OK");
            } catch (SQLException e) {
                obs("execute", err(e));
            }
            try {
                c.commit();
                obs("commit", "OK");
            } catch (SQLException e) {
                obs("commit", err(e));
            }
            c.close();
            System.out.println("DONE");
            return;
        }
        s.execute("set @v = 676");
        c.commit();
        if (mode.equals("soft")) {
            PreparedStatement first =
                    c.prepareStatement("select count(*) from dba.t676 where id > ?");
            int errors = 0;
            for (int i = 0; i < 400; i++) {
                try {
                    PreparedStatement p =
                            c.prepareStatement(
                                    "select id, v, "
                                            + i
                                            + " as k"
                                            + i
                                            + " from dba.t676 where id = ? and v <> ?");
                    p.setInt(1, i);
                    p.setString(2, "x");
                    p.executeQuery().close();
                    c.commit();
                } catch (SQLException e) {
                    errors++;
                }
            }
            obs("errors", "" + errors);
            try {
                first.setInt(1, 0);
                ResultSet r = first.executeQuery();
                r.next();
                obs("first", "" + r.getInt(1));
                c.commit();
            } catch (SQLException e) {
                obs("first", err(e));
            }
        } else if (mode.equals("hard")) {
            s.execute("insert into dba.t676 values (900001, 'hard')");
            StringBuilder b = new StringBuilder("select count(*) from dba.t676 where id in (");
            int n = Integer.parseInt(a[4]);
            for (int i = 0; i < n; i++) {
                b.append(i == 0 ? "" : ",").append(i);
            }
            try {
                ResultSet r = s.executeQuery(b.append(')').toString());
                r.next();
                obs("big", "OK");
            } catch (SQLException e) {
                obs("big", err(e));
            }
            try {
                c.rollback();
            } catch (SQLException e) {
                obs("rollback", err(e));
            }
            try {
                ResultSet r = s.executeQuery("select count(*) from dba.t676 where id = 900001");
                r.next();
                obs("inserted", "" + r.getInt(1));
                c.commit();
            } catch (SQLException e) {
                obs("inserted", err(e));
            }
        }
        try {
            ResultSet r = s.executeQuery("select @v");
            r.next();
            obs("var", r.getString(1));
            c.commit();
        } catch (SQLException e) {
            obs("var", err(e));
        }
        c.close();
        System.out.println("DONE");
    }
}
