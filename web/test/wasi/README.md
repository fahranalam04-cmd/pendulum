Input for the WASI part of `web/test/node_check.mjs` (`--dir`, `--stdin`).

**SQLite** reads `stdin.txt` from standard input, runs `.read
/work/script.sql` from the pre-opened directory `dir`, writes a database
file next to it and prints one error to standard error.

    node web/test/node_check.mjs --native build/pendulum \
      --program $PENDULUM_DATA/realprog/sqlite/sqlite3.wasm --every 1000000 \
      --dir web/test/wasi/dir::/work --stdin web/test/wasi/stdin.txt -- /work/db.sqlite

**probe.wasm** (`probe.c`, committed with its binary) asks the host every
question in the table of docs/DESIGN.md section 10.1 (metadata of the
pre-open, of files and directories it came with and of ones it makes, a
listing in an order no file system uses, a file removed and another made in
its place, the standard streams, errors, clocks, entropy) and prints the
answers. CI runs it on Linux against the browser build:

    node web/test/node_check.mjs --native build/pendulum --program web/test/wasi/probe.wasm \
      --every 20000 --dir web/test/wasi/probe-dir::/work --stdin web/test/wasi/stdin.txt

Both runs compare, natively against the browser build, the output, the
files left and the state hashes of a live run in deterministic mode, and
the state hashes of a recording made on each side (against its own real
host) and replayed on the other. The negative control passes a directory's
size and link count through again (a build with planted bugs):

    node web/test/node_check.mjs --native build-test/pendulum --expect-failures \
      --native-arg --plant --native-arg deterministic-dir-metadata-passthrough \
      --program web/test/wasi/probe.wasm --every 20000 \
      --dir web/test/wasi/probe-dir::/work --stdin web/test/wasi/stdin.txt

(Under Git Bash, set `MSYS_NO_PATHCONV=1` so that `/work/...` reaches the
program as written.) Rebuilding the probe needs wasi-sdk 34; the command is
at the top of `probe.c`.
