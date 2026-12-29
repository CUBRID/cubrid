-- The classes an unload is checked on: every kind of value, keys, partitions, a trigger, a serial, a view,
-- another user's class and a stored function.
CREATE TABLE ut1 (a INT AUTO_INCREMENT PRIMARY KEY, b VARCHAR(100), c DATE, d DATETIME, e NUMERIC(10,2), f BIT VARYING(64), g SET(INT), h ENUM('x','y'), j DOUBLE, k CHAR(5), l BIGINT);
INSERT INTO ut1 (b, c, d, e, f, g, h, j, k, l) VALUES ('it''s "q" \\ back', DATE '2020-02-03', DATETIME '2020-02-03 04:05:06.789', 12.34, X'ABCD', {1,2,3}, 'y', 1.5e10, 'ab', 9007199254740993), (NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL), ('multi
line', DATE '1999-12-31', DATETIME '1999-12-31 23:59:59', -0.01, B'101', {}, 'x', -0.0, '', -1);
CREATE TABLE ut2 (a INT, b VARCHAR(20), FOREIGN KEY (a) REFERENCES ut1 (a)); CREATE INDEX ui2 ON ut2 (b DESC); CREATE UNIQUE INDEX ui3 ON ut2 (a, b);
INSERT INTO ut2 VALUES (1, 'one'), (2, NULL), (3, 'three');
CREATE TABLE ut3 (a INT, b VARCHAR(50)) PARTITION BY HASH (a) PARTITIONS 3;
INSERT INTO ut3 SELECT ROWNUM, 'r' || ROWNUM FROM db_class a, db_class b LIMIT 5000;
CREATE TRIGGER utr1 BEFORE UPDATE ON ut2 EXECUTE REJECT; CREATE SERIAL us1 START WITH 100; CREATE VIEW uv1 AS SELECT a, b FROM ut1 WHERE a > 0;
CREATE TABLE u1.ut4 (a INT, b VARCHAR(10)); INSERT INTO u1.ut4 VALUES (1, 'u'); GRANT SELECT ON ut2 TO u1;
CREATE OR REPLACE FUNCTION uf1 (a INT) RETURN INT AS BEGIN RETURN a + 1; END;
