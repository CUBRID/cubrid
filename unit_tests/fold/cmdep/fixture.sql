-- CUBRID Manager tasks (test_fold_cmdep.cpp): every kind of schema object the tasks of libcmdep print or change.
create user g1;
create user g2;
create user u1 password 'p1' groups g1;
create user u2 password 'p2';
create user u3;
create class p1 (x int, y varchar(10)) dont_reuse_oid;
create class p2 (x int, z int);
create class c3 under p1, p2 (w int) inherit x of p2;
create class sh class attribute (cnt int default 0) (s int shared 5, k int);
create class meth (a int) method f(int) int function f_impl, class g() string function g_impl file 'meth.o';
create table tdef (
  i int default 7, d double default 1.5, f float default 2.25, n numeric(10,2) default 3.14,
  n2 numeric default 1, v varchar(20) default 'abc', c char(3) default 'xy',
  dt date default date '2020-01-02', tm time default time '10:11:12',
  ts timestamp default timestamp '2020-01-02 03:04:05', dtt datetime default datetime '2020-01-02 03:04:05.678',
  b bit(8) default X'0F', vb bit varying(16), s set(int) default {1,2}, sq sequence(varchar(5)),
  ms multiset(int, varchar(3)), m monetary default 9.99, bi bigint default 12345678901, sm short default 3,
  ex datetime default sys_datetime, tz timestamptz, ltz datetimeltz, o p1, st string, cl clob, bl blob, e enum('a','b')
);
create table tdef2 (
  ss set(varchar(10)) default {'a', 'b''c'}, sd sequence(date) default {date '2021-03-04'}, sn multiset(numeric(5,1)) default {1.5, -2.0},
  q varchar(20) default 'it''s', neg int default -5, big double default 1e20, sml float default 0.1, nn numeric(12,4) default -0.0012,
  tz timestamptz default timestamptz '2020-01-02 03:04:05 +09:00', dtz datetimetz default datetimetz '2020-01-02 03:04:05.6 +09:00',
  e enum('x','y') default 'y', bv bit varying(16) default X'ABC', j json, cdef char(5) default '', ex2 date default sys_date,
  vstr varchar(30) default 'SYS_DATE'
);
create table tpk (a int primary key, b varchar(10) not null, c int unique, d int, e int, f varchar(30));
create index i_tpk_d on tpk (d);
create reverse index ri_tpk_e on tpk (e);
create index i_tpk_de on tpk (d desc, e);
create table tfk (k int, a int, foreign key fk_tfk (a) references tpk (a) on delete cascade on update restrict);
create table tmc (p int, q int, r int, s int, unique (p, q));
create index i_tmc_qr on tmc (q, r);
create table tall (a int not null, b int, c int, d int, e int not null, f int, g int);
create index i_tall_c on tall (c);
alter table tall add constraint fk_tall_f foreign key (f) references tpk (a);
create reverse unique index ru_tall_d on tall (d);
alter table tall add primary key (a);
create unique index u_tall_b on tall (b desc);
create reverse index ri_tall_g on tall (g);
create index i_tall_ce on tall (c, e);
create view v1 as select a, b from tpk where a > 1;
create table tcnt (n int);
insert into tcnt values (0);
create trigger tr1 before insert on tpk execute reject;
create trigger tr2 after update on tpk (a) if obj.a > 10 execute print 'hi' comment 'c2';
create trigger tr3 status inactive priority 2.5 deferred delete on tpk execute invalidate transaction;
create trigger tr4 after statement insert on tfk execute update tcnt set n = n + 1;
create trigger tr5 before commit execute print 'commit';
grant select, insert on tpk to u1 with grant option;
grant select on tdef to u1;
grant all privileges on tfk to g1;
grant select on v1 to u2;
call login('u1', 'p1') on class db_user;
create table tu1 (q int);
grant select on dba.tpk to u3;
call login('dba', '') on class db_user;
