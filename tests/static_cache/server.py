"""Run the foreground Paozhu server with a private document root and TLS key."""

import shutil
import socket
import subprocess
import time
from contextlib import contextmanager
from pathlib import Path


@contextmanager
def serve(binary: Path, work: Path, output: Path, limit: int | None):
    binary = binary.resolve(strict=True)
    conf = work / "conf"
    conf.mkdir(mode=0o700, exist_ok=True)
    (work / "temp").mkdir(mode=0o700, exist_ok=True)
    (work / "log").mkdir(mode=0o700, exist_ok=True)

    # Release forks a supervisor before reading server.conf. Probe the entry
    # point with an invalid config path so it cannot leave a daemon running.
    probe = subprocess.run(
        [binary, binary / "server.conf"], cwd=work, capture_output=True, timeout=15
    )
    if probe.returncode != 1 or b"server.conf not found from argv[1]" not in probe.stderr:
        raise RuntimeError(f"Expected a Debug main_dev build of {binary}: {probe.stderr.decode(errors='replace')}")

    shutil.copyfile(Path(__file__).resolve().parents[2] / "conf/dh4096.pem", conf / "dh4096.pem")
    subprocess.run(
        [
            "openssl", "req", "-x509", "-newkey", "rsa:2048", "-noenc",
            "-days", "1", "-subj", "/CN=www.hggq.com",
            "-addext", "subjectAltName=DNS:www.hggq.com",
            "-keyout", "server.key", "-out", "server.pem",
        ],
        cwd=conf, check=True,
    )

    with socket.socket() as http, socket.socket() as https:
        http.bind(("", 0))
        https.bind(("", 0))
        http_port = http.getsockname()[1]
        https_port = https.getsockname()[1]

    config = conf / "server.conf"
    settings = f"""[default]
httpport = {http_port}
httpsport = {https_port}
ip6_listen_enable = 0
http2_enable = 1
mainhost = www.hggq.com
certificate_chain_file = server.pem
chain_crt_file = server.pem
private_key_file = server.key
tmp_dh_file = dh4096.pem
acme_auto = 0
serverpath = ./
wwwpath = ./www/default
temppath = ./temp
logpath = ./log
ioc_thread_num = 2
cothreadnum = 2
orm_thread_pool_num = 2
static_file_enable = 1
static_file_compress_cache = 1
send_compress_enable = 1
"""
    if limit is not None:
        settings += f"static_cache_file_size = {limit}\n"
    config.write_text(settings, encoding="utf-8")

    log_path = output / "server.log"
    with log_path.open("wb") as log:
        process = subprocess.Popen(
            [binary, config.resolve()], cwd=work, stdout=log, stderr=subprocess.STDOUT
        )
        try:
            deadline = time.monotonic() + 30
            for port in (http_port, https_port):
                while True:
                    if process.poll() is not None:
                        raise RuntimeError(f"Server exited with {process.returncode}, see {log_path}")
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=1):
                            break
                    except OSError as error:
                        if time.monotonic() >= deadline:
                            raise TimeoutError(f"Port {port} did not open, see {log_path}") from error
                        time.sleep(0.1)
            yield http_port, https_port, process
            if process.poll() is not None:
                raise RuntimeError(f"Server exited with {process.returncode}, see {log_path}")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
