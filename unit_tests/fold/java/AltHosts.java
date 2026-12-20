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

import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;

/* AltHosts <port> <db> <alt port or -> : connects with altHosts=127.0.0.1:<alt> and runs SELECT 1.
 * Prints "OK <value>" or "ERR <code> <message>"; the test judges the line. */
public class AltHosts {
    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        String url =
                "jdbc:cubrid:127.0.0.1:"
                        + a[0]
                        + ":"
                        + a[1]
                        + ":::?connectTimeout=10"
                        + (a[2].equals("-") ? "" : "&altHosts=127.0.0.1:" + a[2]);
        try (Connection c = DriverManager.getConnection(url, "dba", "");
                Statement st = c.createStatement();
                ResultSet rs = st.executeQuery("SELECT 1")) {
            rs.next();
            System.out.println("OK " + rs.getString(1));
        } catch (SQLException e) {
            System.out.println(
                    "ERR "
                            + e.getErrorCode()
                            + " "
                            + String.valueOf(e.getMessage()).replace('\n', ' '));
        }
    }
}
