# Guests: the programs the page runs

Each is an ordinary WASI command, built with wasi-sdk 34 by `build.py`, and
runs in Pendulum exactly as it would from the command line
(`pendulum run --deterministic program.wasm`). `guests.json` tells the page
how to start and show each one.

| Guest | Source | What it shows |
|---|---|---|
| `clapper` | `clapper/clapper.c`, written for this page | a small game: input recorded, rewound frame by frame, "who drew this pixel?", a different path taken from the past |
| `quicksort` | `quicksort/quicksort.c` | recursion on the call stack; every swap visible in memory and reversible |
| `sqlite` | SQLite 3.54.1 shell, built from the same amalgamation and flags as the real-program comparison's | real software: a short SQL session, rewound past the `INSERT` |

## How the game talks to the page

- **Input** is one byte of standard input per frame, read with a raw
  `fd_read` in `read_input()`. The page puts a breakpoint on `read_input`,
  pushes the frame's byte (`pushStdin`) and runs to the next stop. Because
  the read is a host call, every byte is in the recording, so a replay,
  natively or in the browser, is exact. A read that finds no byte, or the
  byte `0xFF`, ends the game. Bits: 0 left, 1 right, 2 reel in, 3 reel out,
  6 autopilot (the game steers itself; the page sends it until the visitor
  touches a control).
- **Output** is an 8-bit indexed framebuffer, `screen` (192 x 128), drawn in
  place every frame; the page maps the indices to its own colours. The
  state is the struct `game`. Both are exported as WebAssembly globals that
  hold their addresses (`-Wl,--export=screen`), which the page reads from
  the module's export and global sections; field offsets are in
  `guests.json`, checked against the C struct by `_Static_assert`s.
- **Time** is a fixed 1/60 s per frame. No clock, no host randomness.

## Building

```sh
WASI_SDK_PATH=/path/to/wasi-sdk-34 python web/guests/build.py           # clapper.wasm, quicksort.wasm
WASI_SDK_PATH=/path/to/wasi-sdk-34 python web/guests/build.py --check   # a fresh build must equal the committed files
WASI_SDK_PATH=/path/to/wasi-sdk-34 python web/guests/build.py --sqlite  # also sqlite/sqlite3.wasm (1.8 MB, not committed)
WASI_SDK_PATH=/path/to/wasi-sdk-34 python web/guests/build.py --sqlite-only   # only SQLite (what the Pages workflow runs)
```

SQLite's SHA-256 is pinned in `guests.json`: it is the binary the browser
end-to-end check (`reports/web-e2e.json`) ran against, so the step counts,
hashes and links the page shows describe it. The two small guests are
committed so that the page works from a checkout; `--check` rebuilds them
and compares byte for byte. The Pages workflow runs both (`--check`, and
`--sqlite-only --strict`) and does not deploy if either differs.

`build.py` removes every custom section except `name` and `target_features`.
What it removes says where and with what the toolchain was built, not what
the program does: wasi-sdk's libc carries DWARF whose strings name the
directory it was compiled in (a drive-letter path in the Windows release), and
`producers` holds clang's version string, which the Windows and Linux releases
of wasi-sdk 34 spell differently (`23.1.0-rc3` and `23.1.0-wasi-sdk`, the same
LLVM commit). Until they were removed, every guest built on the Linux Pages
runner differed from the one built on Windows. No instruction reads them, so
step counts and state hashes do not change; the file's SHA-256 does, and a
recording names the SHA-256 of the module it was made from.

SQLite had one more difference, in its code and data. `shell.c` keeps its
`assert()`s, each of which stores `__FILE__`, and a compiler given an
absolute path stores the build machine's directory. The Linux path is 19
bytes longer, which moves every address after it. Rebuilt on Windows with
the Linux path mapped in (`-fmacro-prefix-map`), the binary came out with
exactly the Linux runner's SHA-256 (`77ba2fdb...`). So `build.py` now always
compiles SQLite itself, inside the source directory, with the file names
alone, and `__FILE__` is `shell.c` everywhere. Builds from two directories
of different lengths give the same file. That is not the
`real_programs.json` binary (`849aff24...`, built from an absolute path),
so the page's SQLite steps, output and state hashes come from its own
end-to-end report. The steps (981,121) and output are the same as with
that binary; the state hash is not, because the string sits at another
length in memory.
