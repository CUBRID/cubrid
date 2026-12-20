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

import java.io.*;
import java.net.*;
import java.sql.*;
import java.util.*;

/* What a KEEP_CONNECTION=ON connection finds after its connection ended one way or another.
 * java KeepOn <port> <probe port> <db> <go file> [drop]
 * A connects, sets a session variable, the isolation (REPEATABLE READ) and the lock timeout (3 s) by SQL, prints
 * READY and waits for the go file (the test ends the connection meanwhile), then reads them again. With "drop" A
 * connects through a relay of its own and the relay shuts both sockets at READY, as a network failure.
 * Each observation is "OBS <name> <value>". */
public class KeepOn {
    static String rest; /* the URL after the port */
    static int port, probePort;
    static final List<Socket> relayed = Collections.synchronizedList(new ArrayList<>());

    static void obs(String n, String v) {
        System.out.println("OBS " + n + " " + v);
        System.out.flush();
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
    /* "rr" when a row another connection commits after A's first read stays unseen; the seconds A's UPDATE waits
     * for a row lock another connection holds 6 s (6: not timed out) */
    static String probe(Connection A) throws Exception {
        final Connection C =
                DriverManager.getConnection("jdbc:cubrid:127.0.0.1:" + probePort + rest, "dba", "");
        upd(C, "DELETE FROM kon_i");
        upd(C, "INSERT INTO kon_i VALUES (0)");
        A.setAutoCommit(false);
        String c1 = one(A, "SELECT COUNT(*) FROM kon_i");
        upd(C, "INSERT INTO kon_i VALUES (1)");
        String c2 = one(A, "SELECT COUNT(*) FROM kon_i");
        A.commit();
        C.setAutoCommit(false);
        upd(C, "UPDATE kon_i SET i = i + 1");
        Thread w =
                new Thread(
                        () -> {
                            try {
                                Thread.sleep(6000);
                                C.rollback();
                            } catch (Exception e) {
                            }
                        });
        w.start();
        long t0 = System.currentTimeMillis();
        String r = upd(A, "UPDATE kon_i SET i = i + 1");
        long sec = Math.round((System.currentTimeMillis() - t0) / 1000.0);
        A.rollback();
        A.setAutoCommit(true);
        w.join();
        C.close();
        return (c1.equals(c2) ? "rr" : "rc") + " wait " + sec + "s " + r;
    }

    static void pump(Socket from, Socket to) {
        try {
            InputStream in = from.getInputStream();
            OutputStream out = to.getOutputStream();
            byte[] b = new byte[65536];
            for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
        } catch (IOException e) {
        }
        try {
            from.shutdownInput();
            to.shutdownOutput();
        } catch (IOException e) {
        }
    }

    /* a relay to the broker on a port of its own; returns that port */
    static int relay(int target) throws IOException {
        final ServerSocket ls = new ServerSocket(0, 16, InetAddress.getLoopbackAddress());
        Thread t =
                new Thread(
                        () -> {
                            while (true) {
                                try {
                                    Socket c = ls.accept();
                                    Socket s = new Socket(InetAddress.getLoopbackAddress(), target);
                                    relayed.add(c);
                                    relayed.add(s);
                                    Thread a = new Thread(() -> pump(c, s));
                                    a.setDaemon(true);
                                    a.start();
                                    Thread b = new Thread(() -> pump(s, c));
                                    b.setDaemon(true);
                                    b.start();
                                } catch (IOException e) {
                                    return;
                                }
                            }
                        });
        t.setDaemon(true);
        t.start();
        return ls.getLocalPort();
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        port = Integer.parseInt(a[0]);
        probePort = Integer.parseInt(a[1]);
        File go = new File(a[3]);
        boolean drop = a.length > 4 && a[4].equals("drop");
        int connectPort = drop ? relay(port) : port;
        rest = ":" + a[2] + ":::?connectTimeout=30";
        Connection A =
                DriverManager.getConnection(
                        "jdbc:cubrid:127.0.0.1:" + connectPort + rest, "dba", "");
        upd(A, "CREATE TABLE IF NOT EXISTS kon_i (i INT)");
        obs(
                "set",
                upd(A, "SET @v = 7")
                        + " "
                        + upd(A, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
                        + " "
                        + upd(A, "SET TRANSACTION LOCK TIMEOUT 3"));
        obs("before", one(A, "SELECT @v") + " " + probe(A));
        /* an auto-committed statement last: the connection waits outside a transaction */
        obs("idle", one(A, "SELECT 1"));
        if (drop) {
            synchronized (relayed) {
                for (Socket s : relayed) {
                    try {
                        s.shutdownInput();
                        s.shutdownOutput();
                    } catch (IOException e) {
                    }
                }
            }
        }
        System.out.println("READY");
        System.out.flush();
        for (int t = 0; t < 1200 && !go.exists(); t++) Thread.sleep(100);
        /* the first statement after the end: the driver reconnects (check_cas) or reports the error */
        obs("first", one(A, "SELECT 1"));
        obs("after", one(A, "SELECT @v") + " " + probe(A));
        try {
            A.close();
        } catch (SQLException e) {
        }
        System.out.println("DONE");
        System.out.flush();
    }
}
