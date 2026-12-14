# Loopback protocol comparison

The probe starts a foreground server, checks `/plaintext` and `/json` over HTTP,
HTTPS and HTTP/2, checks text and binary messages and close code 1000 on
`/ws`, then interrupts the server and requires a clean exit. Use an isolated
working directory and free ports 18871–18873. **Only pass a dedicated
loopback build.** The normal server binds wildcard addresses. The client
cannot restrict a server's listeners.

## Prepare two disposable source trees

From the repository root, use a fresh directory for each comparison. These
commands work in a POSIX shell and PowerShell.

```sh
mkdir .proof/live
mkdir .proof/live/loop-base
mkdir .proof/live/loop-final
git archive -o .proof/live/base.tar aa32bb45
git archive -o .proof/live/final.tar HEAD
tar -xf .proof/live/base.tar -C .proof/live/loop-base
tar -xf .proof/live/final.tar -C .proof/live/loop-final
cd .proof/live
```

Create `.proof` first if it does not exist. In **both extracted copies** of
`vendor/httpserver/src/server.cpp`, change only the two endpoint constructors
in `setupAcceptor` before compiling.

| Original argument | Replacement |
|---|---|
| `asio::ip::tcp::v4()` | `asio::ip::address_v4::loopback()` |
| `asio::ip::tcp::v6()` | `asio::ip::address_v6::loopback()` |

Use the project's build dependencies, Ninja and SQLite. On Linux or macOS,
use the foreground entry point to receive SIGINT.

```sh
for tree in loop-base loop-final; do
  cmake -S "$tree" -B "$tree/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPAOZHU_DOCKER_MODE=ON -DENABLE_SQLITE=ON &&
    cmake --build "$tree/build" --target paozhu || exit 1
done
```

On Windows, run from x64 Developer PowerShell with `VCPKG_ROOT` set.

```powershell
foreach ($tree in 'loop-base','loop-final') {
    cmake -S $tree -B "$tree/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_SQLITE=ON -DENABLE_VCPKG=ON "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
    if ($LASTEXITCODE) { throw 'Configuration failed' }
    cmake --build "$tree/build" --target paozhu
    if ($LASTEXITCODE) { throw 'Build failed' }
}
```

## Prepare the isolated runtime

Stay in `.proof/live`. Use Python 3.11+ with pip and OpenSSL 3. Keep the
one-day certificate, key and database local to this directory.

```sh
python -m pip install --target python-pkgs "h2>=4,<5" "websockets>=15,<18"
mkdir conf
mkdir docs
mkdir log
mkdir temp
mkdir www
mkdir www/default
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" -keyout conf/localhost.key -out conf/localhost.pem
python -c "import shutil; shutil.copy('conf/localhost.pem','conf/localhost.crt'); shutil.copy('loop-final/conf/dh4096.pem','conf/'); shutil.copy('loop-final/docs/sqlite_lite.db','docs/')"
```

Create `conf/server.conf` with these settings.

```ini
[default]
httpport = 18871
httpsport = 18872
bmcport = 18873
ip6_listen_enable = 0
mainhost = localhost
certificate_chain_file = localhost.pem
private_key_file = localhost.key
chain_crt_file = localhost.crt
tmp_dh_file = dh4096.pem
http2_enable = 1
acme_auto = 0
wwwpath = ./www/default
temppath = ./temp
logpath = ./log

[localhost]
certificate_chain_file = localhost.pem
private_key_file = localhost.key
chain_crt_file = localhost.crt
wwwpath = ./www/default
http2_enable = 1
```

Create `conf/orm.conf` with the isolated SQLite file. Leave outbound client
configuration files absent.

```ini
[lite]
type = main
host = ./docs/sqlite_lite.db
dbname = lite
dbtype = sqlite
minpool = 1
maxpool = 5
type = second
host = ./docs/sqlite_lite.db
dbname = lite
dbtype = sqlite
minpool = 1
maxpool = 5
```

## Compare

Run sequentially. The baseline needs forward slashes for the configuration
path on Windows. The candidate uses the native path to exercise certificate
loading with backslashes.

```powershell
$env:PYTHONPATH = (Resolve-Path python-pkgs).Path
python ../../tests/loopback/probe.py --loopback-build loop-base/bin/paozhu.exe --posix-config > base.json
if ($LASTEXITCODE) { throw 'Baseline failed' }
python ../../tests/loopback/probe.py --loopback-build loop-final/bin/paozhu.exe > final.json
if ($LASTEXITCODE) { throw 'Candidate failed' }
Compare-Object (Get-Content base.json) (Get-Content final.json)
```

```sh
export PYTHONPATH="$PWD/python-pkgs"
python ../../tests/loopback/probe.py --loopback-build loop-base/bin/paozhu --posix-config > base.json &&
python ../../tests/loopback/probe.py --loopback-build loop-final/bin/paozhu > final.json &&
diff -u base.json final.json
```

Expect both runs to exit zero and no JSON differences. Shutdown diagnostics
go to stderr. Keep the server logs for diagnosing failures.
