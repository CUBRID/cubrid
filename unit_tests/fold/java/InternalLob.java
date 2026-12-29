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

// InternalLob <port> <db> <user> <mode>: what a JDBC client sees of internal BLOB/CLOB values on a
// fold session (test_fold_internal_lob.cpp). Prints "OBS <name> <value>" per observation, then
// DONE.
//   roundtrip : (dba) inserts values of 1 MB into tl as bytes and a string and as streams, commits,
//               and reads them back as bytes, a string and streams; then CLOB_TO_CHAR, LENGTH and
//               BIT_LENGTH of a stored value
//   view      : (a user who may read the view vl only) reads the values of row 9 through the view,
//               then tries the table
import java.io.*;
import java.sql.*;
import java.util.Arrays;

public class InternalLob {
    static final int SIZE = 1 << 20;

    static void obs(String name, String value) {
        System.out.println("OBS " + name + " " + value);
        System.out.flush();
    }

    static String err(SQLException e) {
        return "ERR " + e.getErrorCode();
    }

    static byte[] bytes(int seed) {
        byte[] b = new byte[SIZE];
        for (int i = 0; i < SIZE; i++) {
            b[i] = (byte) (i * 31 + seed);
        }
        return b;
    }

    static String text(char first) {
        StringBuilder s = new StringBuilder(SIZE);
        for (int i = 0; i < SIZE; i++) {
            s.append((char) ('a' + (first - 'a' + i) % 26));
        }
        return s.toString();
    }

    static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) {
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    static String readAll(Reader in) throws IOException {
        StringBuilder out = new StringBuilder();
        char[] buf = new char[65536];
        for (int n; (n = in.read(buf)) > 0; ) {
            out.append(buf, 0, n);
        }
        return out.toString();
    }

    static String same(boolean equal) {
        return equal ? "OK" : "DIFF";
    }

    static void roundtrip(Connection c) throws Exception {
        byte[] b1 = bytes(1), b2 = bytes(2);
        String c1 = text('a'), c2 = text('k');
        c.setAutoCommit(false);
        try {
            PreparedStatement p = c.prepareStatement("insert into tl values (?, ?, ?)");
            p.setInt(1, 1);
            p.setBytes(2, b1);
            p.setString(3, c1);
            p.executeUpdate();
            p.setInt(1, 2);
            p.setBinaryStream(2, new ByteArrayInputStream(b2), SIZE);
            p.setCharacterStream(3, new StringReader(c2), SIZE);
            p.executeUpdate();
            p.close();
            c.commit();
            obs("insert", "OK");
        } catch (SQLException e) {
            obs("insert", err(e));
            return;
        }
        Statement s = c.createStatement();
        try {
            ResultSet r = s.executeQuery("select id, b, c from tl where id in (1, 2) order by id");
            r.next();
            Blob blob = r.getBlob(2);
            Clob clob = r.getClob(3);
            obs("bytes", same(Arrays.equals(blob.getBytes(1, (int) blob.length()), b1)));
            obs("string", same(clob.getSubString(1, (int) clob.length()).equals(c1)));
            r.next();
            obs("stream", same(Arrays.equals(readAll(r.getBlob(2).getBinaryStream()), b2)));
            obs("reader", same(readAll(r.getClob(3).getCharacterStream()).equals(c2)));
            r.close();
        } catch (SQLException e) {
            obs("read", err(e));
        }
        try {
            ResultSet r =
                    s.executeQuery(
                            "select clob_to_char (c), length (c), bit_length (b) from tl where id = 1");
            r.next();
            obs("scalar", same(c1.equals(r.getString(1))));
            obs("length", r.getLong(2) + " " + r.getLong(3));
            r.close();
        } catch (SQLException e) {
            obs("scalar", err(e));
        }
        c.commit();
    }

    static void view(Connection c) throws Exception {
        Statement s = c.createStatement();
        try {
            ResultSet r = s.executeQuery("select b, c from dba.vl where id = 9");
            r.next();
            Blob blob = r.getBlob(1);
            Clob clob = r.getClob(2);
            StringBuilder hex = new StringBuilder();
            for (byte b : blob.getBytes(1, (int) blob.length())) {
                hex.append(String.format("%02x", b));
            }
            obs("blob", hex.toString());
            obs("clob", clob.getSubString(1, (int) clob.length()));
            r.close();
        } catch (SQLException e) {
            obs("view", err(e));
        }
        try {
            s.executeQuery("select b from dba.tl where id = 9").close();
            obs("table", "OK");
        } catch (SQLException e) {
            obs("table", err(e));
        }
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        String url = "jdbc:cubrid:127.0.0.1:" + a[0] + ":" + a[1] + ":::?connectTimeout=30";
        Connection c = DriverManager.getConnection(url, a[2], "");
        if (a[3].equals("roundtrip")) {
            roundtrip(c);
        } else {
            view(c);
        }
        c.close();
        System.out.println("DONE");
    }
}
