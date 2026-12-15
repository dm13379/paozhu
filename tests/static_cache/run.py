"""Probe a foreground Paozhu server with an isolated static document root."""

import argparse
import gzip
import hashlib
import json
import tempfile
from pathlib import Path

from server import serve
from wire import request


ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "artifacts/static-cache"
SOURCE = b"const value = 'ab';\n" * 100_000
WARM_REQUESTS = 20


def digest(data):
    return hashlib.sha256(data).hexdigest()


def rchar(pid):
    path = Path(f"/proc/{pid}/io")
    if path.exists():
        return int(dict(line.split(":") for line in path.read_text().splitlines())["rchar"])


def probe(binary, work, case):
    protocol = case["http"]
    limit = case["configured_kib"]
    name = f"http{protocol}-{limit or 'default'}"
    source = work / "www/default/probe.js"
    source.parent.mkdir(parents=True)
    source.write_bytes(SOURCE)
    output = OUT / name
    output.mkdir(exist_ok=True)

    def check(label, expected, status=200, encoding="identity", wire_bytes=None,
              expected_headers=None, **options):
        header_file = OUT / "response-headers" / f"{name}-{label}.txt"
        result = {"request": label, "headers": str(header_file.relative_to(OUT))}
        case["responses"].append(result)
        code, headers, body = request(protocol, port, header_file, encoding=encoding, **options)
        expected_fields = {
            "status": status, "encoding": encoding, "decoded_sha256": digest(expected),
            **(expected_headers or {}),
        }
        actual = {
            "status": code, "encoding": headers.get("content-encoding", "identity"),
            **{key: headers.get(key) for key in expected_headers or {}},
        }
        result.update(expected=expected_fields, actual=actual, wire_sha256=digest(body))
        if wire_bytes is not None:
            expected_fields["wire_sha256"] = digest(wire_bytes)
            actual["wire_sha256"] = result["wire_sha256"]
        decoded = gzip.decompress(body) if actual["encoding"] == "gzip" else body
        actual["decoded_sha256"] = digest(decoded)
        if expected_fields != actual:
            raise AssertionError(f"{name}/{label}: expected {expected_fields}, got {actual}")
        return headers, body

    with serve(binary, work, output, limit) as (http, https, process):
        port = http if protocol == "1.1" else https
        if limit == 16384:
            log = (output / "server.log").read_text(errors="replace")
            case["clamp"] = next((line for line in log.splitlines()
                                  if "static_cache_file_size" in line and "8192" in line), None)
            if not case["clamp"]:
                raise AssertionError(f"{name}: missing 8192 KiB clamp diagnostic")

        headers, _ = check("identity", SOURCE)
        check("head", b"", head=True, expected_headers={"content-length": str(len(SOURCE))})
        check("conditional", b"", 304, headers={"If-None-Match": headers["etag"]})
        check("range", SOURCE[10:110], 206, headers={"Range": "bytes=10-109"},
              expected_headers={"content-range": f"bytes 10-109/{len(SOURCE)}"})
        _, original = check("gzip", SOURCE, encoding="gzip")
        disk, = (work / "temp/statichtml").rglob("*.gzip")
        if disk.read_bytes() != original:
            raise AssertionError(f"{name}: L2 differs from first gzip response")

        # A different valid encoding of the same file makes L1 hits visible on the wire.
        alternate = gzip.compress(SOURCE, compresslevel=1, mtime=1)
        if alternate == original:
            raise AssertionError("indistinguishable gzip representations")
        disk.write_bytes(alternate)
        admitted = limit in (2048, 16384)
        case.update(original_sha256=digest(original), alternate_sha256=digest(alternate),
                    expected_warm_source="L1" if admitted else "L2")
        before = rchar(process.pid)
        for i in range(WARM_REQUESTS):
            check(f"warm-{i+1}", SOURCE, encoding="gzip",
                  wire_bytes=original if admitted else alternate)
        if before is not None:
            case["warm_rchar_delta"] = rchar(process.pid) - before

    if limit == 2048:
        sibling = source.with_suffix(".js.gz")
        sibling.write_bytes(gzip.compress(SOURCE, compresslevel=9, mtime=2))
        case["sibling_sha256"] = digest(sibling.read_bytes())
        restart = OUT / f"{name}-restart"
        restart.mkdir(exist_ok=True)
        with serve(binary, work, restart, limit) as (http, https, process):
            port = http if protocol == "1.1" else https
            check("precedence", SOURCE, encoding="gzip", wire_bytes=alternate)
            sibling.unlink()
            replacement = SOURCE + b"// updated\n"
            source.write_bytes(replacement)
            check("replaced", replacement, headers={"If-None-Match": headers["etag"]})
            check("replaced-gzip", replacement, encoding="gzip")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path, help="Debug paozhu executable")
    binary = parser.parse_args().server.resolve(strict=True)
    (OUT / "response-headers").mkdir(parents=True, exist_ok=True)
    cases = []
    try:
        for protocol in ("1.1", "2"):
            for limit in (None, 512, 2048, 16384):
                case = {"http": protocol, "configured_kib": limit, "responses": []}
                cases.append(case)
                with tempfile.TemporaryDirectory(dir=ROOT) as work:
                    probe(binary, Path(work), case)
                case["passed"] = True
                print(f"HTTP/{protocol} limit={limit or 'default'} KiB passed", flush=True)
    except Exception as error:
        case.update(passed=False, error=str(error))
        raise
    finally:
        (OUT / "results.json").write_text(json.dumps(cases, indent=2) + "\n", encoding="utf-8")
        with (OUT / "checksums.txt").open("w", encoding="utf-8") as checksums:
            for case in cases:
                for response in case["responses"]:
                    if "wire_sha256" in response:
                        print(response["wire_sha256"], case["http"], case["configured_kib"],
                              response["request"], file=checksums)


if __name__ == "__main__":
    main()
