## X. Development Workflow

### 10.4 Building the Project

```bash
# From the checkout root, add -DENABLE_SQLITE=ON for the [lite] tag (§XII)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel 3

# Run
./bin/paozhu_cli         # CLI tool
./bin/paozhu             # Web server
```

### Ubuntu pull request checks

Start at the checkout root with the dependencies in [ubuntu.yml](../../.github/workflows/ubuntu.yml). The static file probe needs Python 3.10+, OpenSSL and curl with HTTP/2 support. Use Debug so the server stays in the foreground. Stop any manually launched instance before rebuilding.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DENABLE_TESTS=ON
cmake --build build --parallel 3
ctest --test-dir build -LE '^(stress|live)$' --no-tests=error --output-on-failure --output-junit "$PWD/ctest.xml"
python3 tests/static_cache/run.py --server "$PWD/bin/paozhu"
```

The CTest command excludes stress and live tests. The separate probe starts isolated servers and requests `/probe.js` over HTTP/1.1 and HTTP/2 on loopback. It checks identity and gzip content, HEAD, conditional and range responses, source replacement, memory admission and precedence between disk cache and adjacent gzip files.

Trace `[default] static_cache_file_size` from [serverconfig.cpp](../../vendor/httpserver/src/serverconfig.cpp) through [server.cpp](../../vendor/httpserver/src/server.cpp) to `static_mem_load_sibling_runtime` in [static_mem_cache.hpp](../../vendor/httpserver/include/static_mem_cache.hpp).

CI publishes `ctest.xml` as `ubuntu-ctest` and `artifacts/static-cache/` as `static-cache`. Start with `results.json`, then compare `checksums.txt`, `response-headers/` and each case's `server.log`. Linux `rchar` deltas include all process reads and are diagnostic only.

---

<a id="sxii"></a>

## XII. Technology Stack Dependencies

### Core Dependencies
- **C++20** – Programming language standard
- **Asio** – Asynchronous networking library
- **OpenSSL 3.0+** – SSL/TLS encryption

### Built‑in Database Clients
- The framework integrates the MySQL, PostgreSQL and SQLite clients directly – no need to
  install MySQL Connector/C++, libpq or link SQLite by hand.
- Supports **MySQL 8.0.4 and above** (including `caching_sha2_password` authentication plugin).
- Supports **MariaDB 12.1+** (starting from 12.1, it supports the `caching_sha2_password` authentication plugin, compatible with MySQL 8.0’s default authentication).
- **SQLite** is behind the `ENABLE_SQLITE` CMake option (default `OFF`). Turn it on to
  build the `[lite]` tag: CMake then adds `sqlite_conn.cpp` and locates the library —
  `find_package(SQLite3 REQUIRED)` in the vcpkg branch, `find_path`/`find_library` in the
  system branch. `vcpkg.json` / `xmake.lua` already list `sqlite3` as a dependency.
- With `ENABLE_SQLITE=OFF`, `vendor/httpserver/src/sqlite_conn_stub.cpp` still compiles
  (it is always in the source list) but its `#ifndef ENABLE_SQLITE` stubs win, so a
  `dbtype = sqlite` section fails at connect time with
  `SQLite support not compiled. Rebuild with -DENABLE_SQLITE=ON` instead of crashing.
- Supports both **C++20 coroutines** (asynchronous) and **synchronous** operation.

### Optional Dependencies
- **Redis** – Session storage
- **FastCGI** – PHP support
- **zlib** – Compression support

### Internal Modules
- `vendor/httpserver/` – HTTP server core
- `vendor/httpcli/` – CLI code generator
- `vendor/pzexcel/` – Excel processing
- `vendor/pzword/` – Word processing
- `vendor/pzzip/` – ZIP compression
- `vendor/pzimage/` – Image processing
- `vendor/pzcharts/` – SVG charts
- `vendor/webpdf/` – PDF generation
- `vendor/sms/` – SMS service
- `vendor/webpay/` – Payment integration

---
