create table log(id integer primary key, msg text, n integer);
with recursive c(n) as (select 1 union all select n + 1 from c where n < 3000)
insert into log(msg, n) select 'message number ' || n, n * n from c;
create index log_n on log(n);
delete from log where id % 3 = 0;
update log set msg = upper(msg) where id % 7 = 0;
vacuum;
select count(*), sum(n), max(length(msg)) from log;
pragma page_count;
pragma integrity_check;
