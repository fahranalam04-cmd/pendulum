Input for the WASI part of `web/test/node_check.mjs` (`--dir`, `--stdin`):
SQLite reads `stdin.txt` from standard input, runs `.read /work/script.sql`
from the pre-opened directory, writes a database file next to it and prints
one error to standard error.

    node web/test/node_check.mjs --native build/pendulum \
      --program $PENDULUM_DATA/realprog/sqlite/sqlite3.wasm --every 1000000 \
      --dir web/test/wasi/dir::/work --stdin web/test/wasi/stdin.txt -- /work/db.sqlite

(Under Git Bash, set `MSYS_NO_PATHCONV=1` so that `/work/db.sqlite` reaches
the program as written.)
