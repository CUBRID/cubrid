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

import java.io.File;
import java.sql.*;

/* HaIdleClose <go-file> <url>...: one JDBC connection per URL (with altHosts), SELECT n FROM whoami
 * on each, then print "idle" and wait until <go-file> appears, then run the same SELECT on the same
 * connections. Prints "<round> <url-index> <node>" or "<round> <url-index> ERR <code> <message>". */
public class HaIdleClose {
    static String who(Connection c) {
        try (Statement s = c.createStatement();
                ResultSet r = s.executeQuery("SELECT n FROM whoami")) {
            return r.next() ? r.getString(1) : "EMPTY";
        } catch (SQLException e) {
            return "ERR " + e.getErrorCode() + " " + String.valueOf(e.getMessage()).split("\n")[0];
        }
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        File go = new File(a[0]);
        Connection[] c = new Connection[a.length - 1];
        for (int i = 1; i < a.length; i++) {
            c[i - 1] = DriverManager.getConnection(a[i], "dba", "");
            c[i - 1].setAutoCommit(true);
            System.out.println("before " + i + " " + who(c[i - 1]));
        }
        System.out.println("idle");
        System.out.flush();
        for (int t = 0; t < 1200 && !go.exists(); t++) {
            Thread.sleep(100);
        }
        for (int i = 1; i < a.length; i++) {
            System.out.println("after " + i + " " + who(c[i - 1]));
        }
        for (Connection x : c) {
            x.close();
        }
    }
}
