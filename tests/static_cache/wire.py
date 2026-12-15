"""Fetch the static fixture without decoding its content encoding."""

import os
import subprocess
from pathlib import Path


def request(
    protocol: str,
    port: int,
    header_path: Path,
    *,
    encoding: str = "identity",
    head: bool = False,
    headers: dict[str, str] | None = None,
) -> tuple[int, dict[str, str], bytes]:
    host = "www.hggq.com"
    command = [
        "curl", "--disable", "--silent", "--show-error", "--max-time", "30",
        "--noproxy", "*", "--dump-header", str(header_path),
        "--header", f"Accept-Encoding: {encoding}",
    ]
    if protocol == "2":
        command.extend(["--http2", "--insecure", "--resolve", f"{host}:{port}:127.0.0.1"])
        url = f"https://{host}:{port}/probe.js"
    else:
        command.extend(["--http1.1", "--header", f"Host: {host}"])
        url = f"http://127.0.0.1:{port}/probe.js"
    if head:
        # curl writes the header block to stdout as well as --dump-header for HEAD.
        command.extend(["--head", "--output", os.devnull])
    for key, value in (headers or {}).items():
        command.extend(["--header", f"{key}: {value}"])
    body = subprocess.run([*command, url], stdout=subprocess.PIPE, check=True).stdout

    status_line, *lines = header_path.read_text(encoding="iso-8859-1").splitlines()
    version, status = status_line.split()[:2]
    if version != f"HTTP/{protocol}":
        raise RuntimeError(f"{header_path}: expected HTTP/{protocol}, got {status_line}")
    response = {}
    for line in lines:
        if line:
            name, value = line.split(":", 1)
            response[name.lower()] = value.strip()
    return int(status), response, body
