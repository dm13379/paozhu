# Generator repeatability

Build `paozhu_pre` and `paozhu_cli` with SQLite enabled. From the project root run

```sh
python tests/codegen/repeat.py bin/paozhu_pre bin/paozhu_cli
```

Use the corresponding executable paths on Windows. The script runs both tools
twice in a temporary directory under the project root, using the repository’s
controllers, views, reflection inputs, ORM templates and a copy of
`docs/sqlite_lite.db`. It checks SHA-256 digests and modification times, then
truncates a generated header while preserving its timestamp. The next run must
restore the original bytes. The last run deliberately puts a directory in
place of the route table. Expect a generator error and a successful script exit.
The first SQLite run can report that no schema directory exists yet.

## Windows prototype measurements

MSVC 18 Community x64, C++23 mode, /O2. Alternating warm runs measured elapsed
process time with PowerShell `Measure-Command`, including startup and local
filesystem access. For comparison, build the original and revised tools using
the same flags. In separate project copies with the SQLite host set to
`./docs/sqlite_lite.db`, run the commands below once before timing. Use the
same inputs for both builds. For the view and JSON measurements a small
driver invoked the CLI functions directly, without linking database drivers.

| Command | Runs per build | Original median [range], ms | Candidate median [range], ms |
|---|---:|---:|---:|
| paozhu_pre | 7 | 36.67 [35.79–45.67] | 36.27 [35.28–46.74] |
| paozhu_cli orm lite | 7 | 35.35 [34.76–42.19] | 33.48 [32.38–34.82] |
| paozhu_cli view force | 5 | 53.55 [51.33–60.27] | 51.92 [51.51–54.79] |
| paozhu_cli json | 5 | 20.60 [19.15–27.67] | 18.24 [18.07–20.31] |

The ranges overlap. The reason for the change is reliable output. On this
checkout, 136 controller headers, the route table, 83 view outputs and eight
JSON outputs matched byte for byte. The original controller cache missed a
modified header with a preserved timestamp and reported success when the
route table could not be written. Comparing the rendered bytes fixed both
cases when paired with checked output streams. A prototype that queried
file metadata twice before opening each file took 44.22 ms median and was
discarded.

The 11 SQLite outputs differed only in timestamp comments. Both regenerated
models compiled. Repeating generation stopped touching five ORM headers and
eight JSON files. The ORM index keeps the existing order of valid includes
and appends new model paths in sorted order. User-owned model files are
created only when missing. This experiment did not use live MySQL or
PostgreSQL servers or measure peak memory while buffering generated files.
