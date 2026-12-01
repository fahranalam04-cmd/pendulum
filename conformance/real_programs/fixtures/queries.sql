.mode list
select sqlite_version();
create table t(id integer primary key, k text, v real);
with recursive c(n) as (select 1 union all select n + 1 from c where n < 20000)
insert into t select n, 'k' || (n % 97), (n * 37 % 1009) / 7.0 from c;
select count(*), sum(id), round(sum(v), 6), min(v), max(v) from t;
create index t_k on t(k);
select k, count(*), round(avg(v), 9) from t group by k order by 3 desc, 1 limit 5;
select id, v, rank() over (partition by k order by v desc) r from t where k = 'k5' order by r, id limit 5;
select group_concat(id, ',') from (select id from t where v > 143.9 order by id limit 12);
select json_extract('{"a":{"b":[10,20,{"c":42}]}}', '$.a.b[2].c'), json_array(1, 'two', 3.5, null), json_group_array(id) from t where id < 6;
select printf('%.15g|%e|%05d|%s', 0.1 + 0.2, 123456.789, 42, hex(x'00ff10')), 7 / 2, 7.0 / 2, 7 % 3, -7 / 2, abs(-9223372036854775807), 1e308 * 10;
select typeof(1), typeof(1.0), typeof('a'), typeof(x'00'), typeof(null), cast('12abc' as integer), 'a' || 1 || 2.5, upper('héllo'), length('héllo'), substr('abcdef', -3, 2);
create virtual table docs using fts5(body);
insert into docs values ('hello wasm world'), ('goodbye native world'), ('wasm runtimes interpret bytecode'), ('nothing to see');
select rowid, body from docs where docs match 'wasm' order by rowid;
select rowid from docs where docs match 'world NOT hello';
begin; update t set v = v * 2 where id % 2 = 0; delete from t where id % 5 = 0; commit;
select count(*), round(sum(v), 4) from t;
select * from pragma_integrity_check;
