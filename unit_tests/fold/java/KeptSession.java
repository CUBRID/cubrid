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

import java.sql.*;

/* develop merge (map ticket #653) smoke over the real JDBC driver. Each scenario prints what it observed as
 * "OBS <name> <value>"; the test compares.  AUTO broker (one slot): B's connect makes A yield, A's next statement
 * resumes its kept session on a new connection.
 *   tran     A sets isolation and lock timeout by SQL, yields, reads them again
 *   prm      A sets a client parameter (ansi_quotes=no), yields, uses it again
 *   login U P  A (dba or the given user) switches user with login (), yields, asks who it is
 *   sp       rules of a routine inside a statement: COMMIT in a query, DML in a query, a write to the table the
 *            statement writes, and a standalone CALL
 *   victim   a routine's UPDATE becomes a deadlock victim inside a CALL */
public class KeptSession {
    static String url;

    static Connection connect(String u, String p) throws SQLException {
        return DriverManager.getConnection(url, u, p);
    }

    static void obs(String n, String v) {
        System.out.println("OBS " + n + " " + v);
    }

    static String one(Connection c, String q) {
        try (Statement st = c.createStatement()) {
            if (!st.execute(q)) return "norows";
            try (ResultSet rs = st.getResultSet()) {
                rs.next();
                return String.valueOf(rs.getObject(1));
            }
        } catch (SQLException e) {
            return "ERR " + e.getErrorCode();
        }
    }

    static String upd(Connection c, String q) {
        try (Statement st = c.createStatement()) {
            st.execute(q);
            return "OK";
        } catch (SQLException e) {
            return "ERR " + e.getErrorCode();
        }
    }
    /* the isolation and the lock timeout of A's transaction, by what they do: "rr" when a row another connection
     * commits after A's first read stays unseen, and the seconds A's UPDATE waits for a row lock (5: not timed out) */
    static String probe(Connection A) throws Exception {
        final Connection C =
                DriverManager.getConnection(
                        url.replace(":" + port + ":", ":" + (port + 1) + ":"), "dba", "");
        upd(C, "DELETE FROM m653_i");
        upd(C, "INSERT INTO m653_i VALUES (0)");
        A.setAutoCommit(false);
        String c1 = one(A, "SELECT COUNT(*) FROM m653_i");
        upd(C, "INSERT INTO m653_i VALUES (1)");
        String c2 = one(A, "SELECT COUNT(*) FROM m653_i");
        A.commit();
        C.setAutoCommit(false);
        upd(C, "UPDATE m653_i SET i = i + 1");
        Thread w =
                new Thread(
                        () -> {
                            try {
                                Thread.sleep(5000);
                                C.rollback();
                            } catch (Exception e) {
                            }
                        });
        w.start();
        long t0 = System.currentTimeMillis();
        String r = upd(A, "UPDATE m653_i SET i = i + 1");
        long sec = Math.round((System.currentTimeMillis() - t0) / 1000.0);
        A.rollback();
        A.setAutoCommit(true);
        w.join();
        C.close();
        return (c1.equals(c2) ? "rr" : "rc") + " wait " + sec + "s " + r;
    }

    static int port;
    /* the test holds all seats but two (unit_tests/fold/test_fold_kept_session.cpp): B1 takes one inside a transaction,
    so it is not idle, and B2's connect finds the server full, which yields the idle A */
    static void yield(Connection A) throws Exception {
        try (Connection B1 = connect("dba", "")) {
            B1.setAutoCommit(false);
            one(B1, "SELECT 1");
            try (Connection B2 = connect("dba", "")) {
                one(B2, "SELECT 1");
            }
            B1.rollback();
        }
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        port = Integer.parseInt(a[0]);
        url = "jdbc:cubrid:127.0.0.1:" + a[0] + ":" + a[1] + ":::?connectTimeout=60";
        String mode = a[2];
        if (mode.equals("tran")) {
            Connection A = connect("dba", "");
            upd(A, "DROP TABLE IF EXISTS m653_i");
            upd(A, "CREATE TABLE m653_i (i INT)");
            obs("before", probe(A));
            obs(
                    "set",
                    upd(A, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
                            + " "
                            + upd(A, "SET TRANSACTION LOCK TIMEOUT 3"));
            obs("set_sql", probe(A));
            yield(A);
            obs("resumed", probe(A));
            A.close();
        } else if (mode.equals("prm")) {
            Connection A = connect("dba", "");
            obs("q0", one(A, "SELECT \"m653\" FROM db_root"));
            obs("set", upd(A, "SET SYSTEM PARAMETERS 'ansi_quotes=no'"));
            obs("q1", one(A, "SELECT \"m653\" FROM db_root"));
            yield(A);
            obs("q2", one(A, "SELECT \"m653\" FROM db_root"));
            A.close();
            try (Connection C = connect("dba", "")) {
                obs("q3", one(C, "SELECT \"m653\" FROM db_root"));
            }
        } else if (mode.equals("login")) {
            /* a statement text of its own each time: the plan of SELECT CURRENT_USER holds the name as a constant */
            String tag = a[3] + "_" + a[5] + "_" + (System.nanoTime() % 100000);
            Connection A = connect(a[3], a[4]);
            obs("u0", one(A, "SELECT CURRENT_USER AS u0_" + tag));
            obs("login", one(A, "CALL login ('" + a[5] + "', '" + a[6] + "') ON CLASS db_user"));
            obs("u1", one(A, "SELECT CURRENT_USER AS u1_" + tag));
            yield(A);
            obs("u2", one(A, "SELECT CURRENT_USER AS u2_" + tag));
            obs("u3", one(A, "SELECT CURRENT_USER AS u3_" + tag));
            yield(A);
            obs("u4", one(A, "SELECT CURRENT_USER AS u4_" + tag));
            try {
                A.close();
            } catch (SQLException e) {
            }
        } else if (mode.equals("sp")) {
            Connection A = connect("dba", "");
            upd(A, "DROP TABLE IF EXISTS m653_t");
            upd(A, "DROP TABLE IF EXISTS m653_o");
            upd(A, "CREATE TABLE m653_t (i INT)");
            upd(A, "CREATE TABLE m653_o (i INT)");
            upd(A, "INSERT INTO m653_t VALUES (1)");
            obs(
                    "mk",
                    upd(
                                    A,
                                    "CREATE OR REPLACE FUNCTION m653_commit () RETURN INT AS BEGIN COMMIT; RETURN 1; END;")
                            + " "
                            + upd(
                                    A,
                                    "CREATE OR REPLACE FUNCTION m653_ins_o () RETURN INT AS BEGIN INSERT INTO m653_o VALUES (1); RETURN 1; END;")
                            + " "
                            + upd(
                                    A,
                                    "CREATE OR REPLACE FUNCTION m653_ins_t () RETURN INT AS BEGIN INSERT INTO m653_t VALUES (9); RETURN 1; END;")
                            + " "
                            + upd(
                                    A,
                                    "CREATE OR REPLACE PROCEDURE m653_p () AS BEGIN INSERT INTO m653_o VALUES (2); COMMIT; END;"));
            obs("commit_in_query", one(A, "SELECT m653_commit () FROM db_root"));
            obs("dml_in_query", one(A, "SELECT m653_ins_o () FROM db_root"));
            obs("write_other_in_dml", upd(A, "UPDATE m653_t SET i = m653_ins_o ()"));
            obs("write_same_in_dml", upd(A, "UPDATE m653_t SET i = m653_ins_t ()"));
            obs("call_alone", upd(A, "CALL m653_p ()"));
            obs(
                    "rows",
                    one(A, "SELECT COUNT(*) FROM m653_t")
                            + " "
                            + one(A, "SELECT COUNT(*) FROM m653_o"));
            A.close();
        } else if (mode.equals("victim")) {
            Connection A = connect("dba", ""), B = connect("dba", "");
            upd(A, "DROP TABLE IF EXISTS m653_d");
            upd(A, "CREATE TABLE m653_d (k INT PRIMARY KEY, v INT)");
            upd(A, "INSERT INTO m653_d VALUES (1, 0), (2, 0)");
            upd(
                    A,
                    "CREATE OR REPLACE PROCEDURE m653_u2 () AS BEGIN UPDATE m653_d SET v = v + 1 WHERE k = 2; END;");
            upd(
                    A,
                    "CREATE OR REPLACE PROCEDURE m653_u1 () AS BEGIN UPDATE m653_d SET v = v + 1 WHERE k = 1; END;");
            A.setAutoCommit(false);
            B.setAutoCommit(false);
            final String[] ra = new String[1], rb = new String[1];
            obs("a1", upd(A, "UPDATE m653_d SET v = v + 10 WHERE k = 1"));
            obs("b2", upd(B, "UPDATE m653_d SET v = v + 10 WHERE k = 2"));
            Thread ta =
                    new Thread(
                            () -> {
                                ra[0] = upd(A, "CALL m653_u2 ()");
                            });
            ta.start();
            Thread.sleep(1500);
            Thread tb =
                    new Thread(
                            () -> {
                                rb[0] = upd(B, "CALL m653_u1 ()");
                            });
            tb.start();
            ta.join(60000);
            tb.join(60000);
            obs("a_call", ra[0] + " b_call " + rb[0]);
            String ca, cb;
            try {
                A.commit();
                ca = "OK";
            } catch (SQLException e) {
                ca = "ERR " + e.getErrorCode();
            }
            try {
                B.commit();
                cb = "OK";
            } catch (SQLException e) {
                cb = "ERR " + e.getErrorCode();
            }
            obs("commit", ca + " " + cb);
            A.setAutoCommit(true);
            obs(
                    "rows",
                    one(A, "SELECT v FROM m653_d WHERE k = 1")
                            + " "
                            + one(A, "SELECT v FROM m653_d WHERE k = 2"));
            A.close();
            B.close();
        }
        System.out.println("DONE " + mode);
    }
}
