create table t(a integer, b text);
insert into t select value, 'row' || value from generate_series(1,5000);
