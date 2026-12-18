import java.sql.*;

/* TwoDatabaseCancel <port> <dbA> <dbB>: one client, a session of each database behind one broker, both in SELECT SLEEP(6).
 * After 2 s the statement of dbA is cancelled. Prints each session's token and what became of its statement. */
public class TwoDatabaseCancel {
    /* the cancel token the connect reply gave the driver */
    static String tok(Connection c) throws Exception {
        java.lang.reflect.Field f = null;
        for (Class<?> k = c.getClass(); k != null && f == null; k = k.getSuperclass())
            try {
                f = k.getDeclaredField("u_con");
            } catch (NoSuchFieldException e) {
            }
        f.setAccessible(true);
        Object u = f.get(c);
        return String.valueOf(u.getClass().getField("casProcessId").get(u));
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        Connection A =
                DriverManager.getConnection(
                        "jdbc:cubrid:127.0.0.1:" + a[0] + ":" + a[1] + ":::", "dba", "");
        Connection B =
                DriverManager.getConnection(
                        "jdbc:cubrid:127.0.0.1:" + a[0] + ":" + a[2] + ":::", "dba", "");
        System.out.println("TOKENS " + (tok(A).equals(tok(B)) ? "equal" : "differ"));
        Statement sa = A.createStatement(), sb = B.createStatement();
        String[] res = new String[2];
        long t0 = System.currentTimeMillis();
        Thread ta =
                new Thread(
                        () -> {
                            try {
                                sa.executeQuery("SELECT SLEEP(6)");
                                res[0] = "completed";
                            } catch (SQLException e) {
                                res[0] = "cancelled";
                            }
                            res[0] += (System.currentTimeMillis() - t0 < 4000 ? " early" : " late");
                        });
        Thread tb =
                new Thread(
                        () -> {
                            try {
                                sb.executeQuery("SELECT SLEEP(6)");
                                res[1] = "completed";
                            } catch (SQLException e) {
                                res[1] = "cancelled";
                            }
                            res[1] += (System.currentTimeMillis() - t0 < 4000 ? " early" : " late");
                        });
        ta.start();
        tb.start();
        Thread.sleep(2000);
        try {
            sa.cancel();
            System.out.println("CANCEL sent");
        } catch (SQLException e) {
            System.out.println(
                    "CANCEL ERR " + e.getErrorCode() + " " + e.getMessage().replace('\n', ' '));
        }
        ta.join();
        tb.join();
        System.out.println("A " + res[0]);
        System.out.println("B " + res[1]);
        A.close();
        B.close();
    }
}
