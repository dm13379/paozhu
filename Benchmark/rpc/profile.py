"""对 prepare.py 生成的独立源码树做可撤销的阶段剖析插桩。"""
import argparse
import csv
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]


def insert(text, pattern, before="", after="", n=1):
    """匹配整行，锚点变化或出现歧义就停止，避免静默漏计。"""
    def amend(match):
        return "\n".join(part for part in (before, match[0], after) if part)

    text, found = re.subn(r"^[ \t]*" + pattern + r"[ \t]*$", amend, text, flags=re.MULTILINE)
    if found != n:
        raise ValueError(f"{pattern}: expected {n} matches, found {found}")
    return text


def instrument(text, name, edit):
    match = re.search(rf"\b(?:rpc_client|httpserver)::{name}\([^\n]*\)\n{{\n(.*?)\n}}\n(?=\n|\w)", text, re.S)
    if not match:
        raise ValueError(f"Cannot locate {name}")
    return text[:match.start(1)] + "rpc_profile::timer probe;\n" + edit(match[1]) + text[match.end(1):]


def timed(text, pattern, stage, n=1):
    return insert(text, pattern, "probe.reset();", f"probe.step(rpc_profile::{stage});", n)


def connect(text):
    text = insert(text, r".*co_await resolver\.async_resolve.*;", "probe.step(rpc_profile::socket_setup);",
                  "probe.step(rpc_profile::resolve);")
    text = timed(text, r".*co_await .*async_connect\(.*;", "tcp")
    if "async_handshake" in text:
        text = timed(text, r".*co_await .*async_handshake\(.*;", "tls")
    return text


def exchange(text):
    if "encode_request(" in text:
        text = timed(text, r"std::string header;\n +const auto buffers = encode_request\(.*;", "encode")
        text = insert(text, r"std::size_t sent;", "probe.reset();")
        text = insert(text, r"if \(sent != .*", "probe.step(rpc_profile::send);")
        text = insert(text, r"std::size_t n;", "probe.reset();")
        return insert(text, r"consume\(buffer, .*;", "probe.step(rpc_profile::receive); probe.reset();",
                      "probe.step(rpc_profile::parse);")
    text = timed(text, r".*co_await asio::async_write\(.*;", "send")
    text = timed(text, r".*co_await .*async_read_some\(.*;", "receive", 2)
    return timed(text, r"process(?:_append)?\(read_data, n\);", "parse", 2)


def client(text):
    if "rpc_client::async_exchange(" in text:
        return instrument(instrument(text, "async_open", connect), "async_exchange", exchange)
    # bbe40894 分别实现了明文和 TLS 的发送循环。
    text = instrument(text, "async_send", lambda body: insert(
        body, r"send_content\.append\(content\);", after="probe.step(rpc_profile::encode);"))
    for scheme in ("http", "https"):
        text = instrument(text, f"async_init_{scheme}_sock", connect)
    for method in ("async_send_data", "async_ssl_send_data"):
        text = instrument(text, method, exchange)
    return text


def loop(text):
    text = insert(text, "std::string log_item;", after="probe.step(rpc_profile::prepare);")
    # 同连接等待下一条请求不计入处理时间，已开始的帧继续等待正文属于 receive。
    text = insert(text, r"if \(rpc->isbegin\)",
                  "if (rpc->isbegin) probe.step(rpc_profile::receive); else probe.reset();")
    text = insert(text, r"if \(!?rpc->isfinish\)", "probe.step(rpc_profile::parse);")
    text = insert(text, r"co_await get_router\(\)\.co_resolve\(peer\);", "probe.step(rpc_profile::prepare);",
                  "probe.step(rpc_profile::route);")
    text = insert(text, r"rpc->build_header\(\);", after="probe.step(rpc_profile::encode);")
    finish = 'probe.step(rpc_profile::release); rpc_profile::complete("server"); probe.reset();'
    if "data += rpc->offsetnum;" in text:
        text = insert(text, r"data \+= rpc->offsetnum;", "probe.step(rpc_profile::send);")
        return insert(text, r"}\n +if \(rpc->iserror\)", finish)
    return insert(text, r"clear_peer_data\(peer\);\n +const unsigned int used = .*\n +rpc->reset\(\);",
                  "probe.step(rpc_profile::send);", finish)


def bench(text):
    text = insert(text, r"client = std::make_shared<http::rpc_client>\(\);", "rpc_profile::timer setup;")
    text = insert(text, r"client->set_url\(cfg\.url\);", after="setup.step(rpc_profile::prepare);")
    text = insert(text, r"co_await client->async_send\(\);", "rpc_profile::timer probe;",
                  "probe.step(rpc_profile::call);")
    text = timed(text, r"client\.reset\(\);", "release")
    return insert(text, r"const auto finish = clock_type::now\(\);", 'rpc_profile::complete("client");')


def measure(binary, output, reuse):
    """单通道，不计空闲，包含首条请求的建连。每组均由 run.py 启动独立服务端。"""
    count = 200
    results = []
    for mode in (["fresh", "reuse"] if reuse else ["fresh"]):
        for transport, size in (("tcp", 64), ("tls", 64), ("tcp", 65536)):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
                command = [sys.executable, Path(__file__).with_name("run.py"), "--bin", binary,
                           "--transport", transport, "--size", str(size), "--mode", mode,
                           "--concurrency", "1", "--rate", "100", "--count", str(count),
                           "--warmup", "0", "--repeat", "1"]
                env = dict(os.environ, PZ_RPC_PROFILE_DIR=directory, PZ_RPC_PROFILE_COUNT=str(count))
                subprocess.run(command, env=env, check=True)
                for side in ("client", "server"):
                    with (Path(directory) / (side + ".csv")).open(newline="", encoding="utf-8") as src:
                        rows = list(csv.DictReader(src))
                    if not rows or int(rows[0]["requests"]) != count or sum(
                            int(row["ns"]) for row in rows) != int(rows[0]["total_ns"]):
                        raise ValueError(f"Incomplete profile: {mode} {transport} {size} {side}")
                    results.extend(dict(transport=transport, bytes=size, mode=mode, concurrency=1, rate=100, **row)
                                   for row in rows)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("x", encoding="utf-8", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=results[0].keys(), lineterminator="\n")
        writer.writeheader()
        writer.writerows(results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tree", type=Path, nargs="?", help="独立源码树，例如 build/base")
    parser.add_argument("--restore", action="store_true")
    parser.add_argument("--measure", type=Path, help="运行剖析并新建汇总 CSV")
    parser.add_argument("--bin", type=Path, help="插桩版 paozhu 和 rpc_bench 的目录")
    parser.add_argument("--reuse", action="store_true", help="额外运行连接复用组")
    args = parser.parse_args()
    if args.measure and args.bin and not (args.tree or args.restore):
        if args.measure.exists():
            parser.error(f"{args.measure} already exists")
        return measure(args.bin, args.measure, args.reuse)
    if not args.tree or args.measure or args.bin or args.reuse:
        parser.error("Use TREE [--restore] or --measure FILE --bin DIR [--reuse]")
    root = args.tree.resolve()
    if ROOT / "build" not in root.parents or (root / ".git").exists():
        parser.error("Use an isolated source archive under build/")
    header = '#include "Benchmark/rpc/profile.hpp"\n'
    if not (root / "Benchmark/rpc/profile.hpp").is_file():
        parser.error("Missing Benchmark/rpc/profile.hpp")

    changes = []
    for name, edit in (("vendor/httpserver/src/http_rpcclient.cpp", client),
                       ("vendor/httpserver/src/server.cpp", lambda s: instrument(s, "client_rpc_loop", loop)),
                       ("Benchmark/rpc/bench.cpp", bench)):
        file = (root / name).resolve()
        if root not in file.parents:
            parser.error(f"{file} resolves outside the archive")
        backup = file.with_suffix(".cpp.profile-original")
        src = file.read_text(encoding="utf-8-sig")
        if backup.exists() != args.restore or src.startswith(header) != args.restore:
            parser.error(f"Unexpected profile state in {file}")
        changes.append((file, backup, None if args.restore else header + edit(src)))
    for file, backup, patched in changes:
        if args.restore:
            backup.replace(file)
            file.touch()
        else:
            file.rename(backup)
            file.write_text(patched, encoding="utf-8")


if __name__ == "__main__":
    main()
