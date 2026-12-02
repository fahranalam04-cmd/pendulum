create table t(id integer primary key, k text, v real);
with recursive c(n) as (select 1 union all select n+1 from c where n<200000) insert into t select n, 'k'||(n%997), (n*37%1009)/7.0 from c;
create index t_k on t(k);
select count(*), sum(v) from t;
select k, count(*), avg(v) from t group by k order by 3 desc limit 5;
select count(*) from t a join t b on a.k=b.k where a.id<2000;
update t set v=v*2 where id%3=0;
delete from t where id%7=0;
select count(*), sum(v) from t;
