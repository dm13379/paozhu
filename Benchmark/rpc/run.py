#!/usr/bin/env python3
"""在隔离目录启动前台 paozhu，运行原生 RPC 压测、回归或单变量实验。

压测按 JSONL 逐组输出。CPU 按单核 100% 换算，采样窗口从预热结束到客户端
报告结果。内存和句柄峰值取自窗口首尾与期间每 20 ms 的采样，可能漏掉短峰。
"""

import argparse
import contextlib
import itertools
import json
import os
from pathlib import Path
import queue
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time


ROOT = Path(__file__).resolve().parents[2]
HOST = "127.0.0.1"
EXE = ".exe" if os.name == "nt" else ""


def certificate(work):
    def openssl(*args):
        proc = subprocess.run(["openssl", *args], cwd=work, capture_output=True)
        if proc.returncode:
            raise RuntimeError(proc.stderr.decode(errors="replace"))

    req = ("req", "-newkey", "rsa:2048", "-noenc")
    openssl(*req, "-x509", "-days", "1", "-subj", "/CN=RPC benchmark CA",
            "-addext", "basicConstraints=critical,CA:TRUE", "-keyout", "ca.key", "-out", "ca.pem")
    openssl(*req, "-new", "-subj", "/CN=localhost", "-keyout", "server.key", "-out", "server.csr")
    (work / "server.ext").write_text(
        "basicConstraints=critical,CA:FALSE\nsubjectAltName=IP:127.0.0.1,DNS:localhost\n"
        "extendedKeyUsage=serverAuth\n", encoding="ascii")
    openssl("x509", "-req", "-days", "1", "-in", "server.csr", "-CA", "ca.pem",
            "-CAkey", "ca.key", "-extfile", "server.ext", "-out", "server.pem")
    shutil.copyfile(ROOT / "conf/dh4096.pem", work / "dh4096.pem")


@contextlib.contextmanager
def process(args, **kwargs):
    with subprocess.Popen(args, **kwargs) as child:
        try:
            yield child
        finally:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(10)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()


@contextlib.contextmanager
def server(binary, work, env, ports):
    with socket.socket() as plain, socket.socket() as secure:
        plain.bind((HOST, ports[0]))
        secure.bind((HOST, ports[1]))
        tcp, tls = plain.getsockname()[1], secure.getsockname()[1]
    conf = work / "server.conf"
    # 配置读取器保留 CR，Windows 也要写 LF，否则证书文件名末尾会多一个字节。
    conf.write_bytes(f"""[default]
httpport = {tcp}
httpsport = {tls}
ip6_listen_enable = 0
mainhost = {HOST}
certificate_chain_file = server.pem
chain_crt_file = server.pem
private_key_file = server.key
tmp_dh_file = dh4096.pem
acme_auto = 0
debug_enable = 0
log_enable = 0
http_watch_open = 0
session_type = 1
threadmin = 5
threadmax = 1024
ioc_thread_num = 8
per_ioc_thread_num = 1
socket_accept_num = 1
temppath = ./temp
logpath = ./log
wwwpath = ./www
upload_max_size = 16777216
""".encode("ascii"))
    ctx = ssl.create_default_context(cafile=env["SSL_CERT_FILE"])
    log = work / "server.log"
    with log.open("wb") as stream, process(
            [binary, conf.as_posix()], cwd=work, env=env,
            stdout=stream, stderr=subprocess.STDOUT) as child:
        try:
            deadline = time.monotonic() + 30
            while True:
                if child.poll() is not None:
                    raise RuntimeError(f"paozhu 启动失败，退出码 {child.returncode}")
                try:
                    for port in (tcp, tls):
                        with socket.create_connection((HOST, port), timeout=2) as raw:
                            # Windows 动态端口繁忙时，监听启动前的环回探测可能连到自己。
                            if raw.getsockname() == raw.getpeername():
                                raise RuntimeError(f"TCP 自连接 {HOST}:{port}，请用 --ports 指定动态端口区间外的监听端口")
                            if port == tls:
                                with ctx.wrap_socket(raw, server_hostname=HOST):
                                    pass
                    break
                except ConnectionRefusedError:
                    if time.monotonic() >= deadline:
                        raise TimeoutError("等待 paozhu 监听超时")
                    time.sleep(0.05)
            yield child, tcp, tls
            if child.poll() is not None:
                raise RuntimeError(f"paozhu 提前退出，退出码 {child.returncode}")
        except Exception:
            print(log.read_bytes()[-4096:].decode(errors="replace"), file=sys.stderr)
            raise


# 各平台统一返回进程累计 CPU 秒数、当前驻留字节数和打开的句柄/文件描述符数。
if os.name == "nt":
    import ctypes as c

    kernel = c.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = c.c_void_p

    class MemoryCounters(c.Structure):
        _fields_ = [("cb", c.c_uint32), ("page_faults", c.c_uint32),
                    ("peak_rss", c.c_size_t), ("rss", c.c_size_t),
                    ("quota_and_pagefile", c.c_size_t * 6)]

    def resources(pid):
        handle = c.c_void_p(kernel.OpenProcess(0x0400 | 0x0010, False, pid))
        if not handle:
            raise c.WinError(c.get_last_error())
        try:
            created, exited, system, user = (c.c_uint64() for _ in range(4))
            handles = c.c_uint32()
            memory = MemoryCounters()
            memory.cb = c.sizeof(memory)
            if not (kernel.GetProcessTimes(handle, c.byref(created), c.byref(exited),
                                           c.byref(system), c.byref(user))
                    and kernel.K32GetProcessMemoryInfo(handle, c.byref(memory), memory.cb)
                    and kernel.GetProcessHandleCount(handle, c.byref(handles))):
                raise c.WinError(c.get_last_error())
            return (system.value + user.value) * 1e-7, memory.rss, handles.value
        finally:
            kernel.CloseHandle(handle)

elif sys.platform == "darwin":
    def resources(pid):
        cpu, rss = subprocess.check_output(
            ["ps", "-p", str(pid), "-o", "time=,rss="], text=True).split()
        seconds = 0.0
        for field in cpu.split(":"):
            seconds = seconds * 60 + float(field)
        fds = subprocess.check_output(
            ["lsof", "-nP", "-p", str(pid), "-Ff"], text=True).splitlines()
        return seconds, int(rss) * 1024, sum(fd.startswith("f") and fd[1:].isdigit() for fd in fds)

else:
    ticks = os.sysconf("SC_CLK_TCK")
    page_size = os.sysconf("SC_PAGE_SIZE")

    def resources(pid):
        proc = Path("/proc") / str(pid)
        stat = (proc / "stat").read_bytes().rsplit(b")", 1)[1].split()
        return ((int(stat[11]) + int(stat[12])) / ticks, int(stat[21]) * page_size,
                len(os.listdir(proc / "fd")))


def benchmark(command, work, env, host, timeout):
    lines = queue.Queue()
    deadline = time.monotonic() + timeout
    with process(command, cwd=work, env=dict(env, RPC_BENCH_SYNC="1"), text=True,
                 encoding="utf-8", errors="replace", stdin=subprocess.PIPE,
                 stdout=subprocess.PIPE) as client:
        def reader():
            for line in client.stdout:
                lines.put(line.strip())
            lines.put(None)

        threading.Thread(target=reader, daemon=True).start()
        pids = {"client": client.pid, "server": host.pid}
        start_cpu, metrics = {}, {"samples": 0}

        def sample():
            metrics["samples"] += 1
            for role, pid in pids.items():
                cpu, rss, handles = resources(pid)
                metrics[role + "_cpu_s"] = round(cpu - start_cpu.setdefault(role, cpu), 7)
                for key, value in (("_peak_rss_bytes", rss), ("_peak_handles", handles)):
                    metrics[role + key] = max(metrics.get(role + key, 0), value)

        # 预热完成后才开始采样。客户端在输出结果后等待确认，此时仍可读取进程计数器。
        while True:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"rpc_bench 超过 {timeout:g} 秒")
            if host.poll() is not None:
                raise RuntimeError(f"paozhu 提前退出，退出码 {host.returncode}")
            try:
                line = lines.get(timeout=0.02)
            except queue.Empty:
                if start_cpu:
                    sample()
                continue
            if line is None:
                raise RuntimeError(f"rpc_bench 缺少结果，退出码 {client.wait(5)}")
            if line == "ready":
                sample()
                started = time.perf_counter()
                print("go", file=client.stdin, flush=True)
            elif start_cpu and line.startswith("{"):
                sample()
                metrics["sample_wall_s"] = time.perf_counter() - started
                for role in pids:
                    metrics[role + "_cpu_pct"] = round(
                        100 * metrics[role + "_cpu_s"] / metrics["sample_wall_s"], 3)
                print("done", file=client.stdin, flush=True)
                status = client.wait(timeout=max(0, deadline - time.monotonic()))
                return dict(json.loads(line), **metrics, exit_code=status)
            else:
                print(line, file=sys.stderr)


def run(args, work, out):
    certificate(work)
    env = dict(os.environ, SSL_CERT_FILE=str(work / "ca.pem"))
    for subdir in ("www", "temp", "log", "client/temp"):
        (work / subdir).mkdir(parents=True)
    if args.regression or args.experiments:
        with server(args.bin / ("paozhu" + EXE), work, env, args.ports) as (_, tcp, tls):
            if args.regression:
                command = [args.bin / ("rpc_regression" + EXE), f"http://{HOST}:{tcp}", f"https://{HOST}:{tls}"]
            else:
                command = [args.bin / ("rpc_experiments" + EXE), str(tcp), "all",
                           str(args.repeat), str(work)]
            return subprocess.run(command, cwd=work / "client", env=env,
                                  stdout=out, timeout=args.timeout).returncode

    versions = [("current", args.bin)]
    if args.baseline:
        versions.insert(0, ("baseline", args.baseline))
    result = 0
    for index in range(args.repeat):
        for protocol, size, concurrency, mode in itertools.product(
                args.transport, args.size, args.concurrency, args.mode):
            # 每个负载用新服务端，隔轮交换前后版本次序，减少系统温度和缓存的影响。
            for version, binary in versions:
                row = dict(version=version, round=index + 1, transport=protocol, bytes=size,
                           concurrency=concurrency, mode=mode, rate=args.rate, count=args.count,
                           warmup=args.warmup)
                try:
                    with server(binary / ("paozhu" + EXE), work, env, args.ports) as (host, tcp, tls):
                        url = f"http://{HOST}:{tcp}" if protocol == "tcp" else f"https://{HOST}:{tls}"
                        command = [binary / ("rpc_bench" + EXE), url + "/rpc_bench_echo", mode,
                                   str(size), str(concurrency), str(args.rate), str(args.count), str(args.warmup)]
                        row.update(benchmark(command, work / "client", env, host,
                                             args.timeout + (args.count + args.warmup) / args.rate))
                except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
                    row.update(failure=str(exc), exit_code=1)
                    print(f"{row}", file=sys.stderr)
                print(json.dumps(row, ensure_ascii=False), file=out, flush=True)
                result = result or row["exit_code"]
        versions.reverse()
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True, help="前台 paozhu 及工具所在目录")
    parser.add_argument("--baseline", type=Path, help="对照版本的可执行文件目录")
    parser.add_argument("--ports", type=int, nargs=2, metavar=("TCP", "TLS"), default=(0, 0),
                        help="默认由系统分配。高建连负载建议指定动态端口区间外的两个空闲端口")
    groups = parser.add_mutually_exclusive_group()
    groups.add_argument("--regression", action="store_true")
    groups.add_argument("--experiments", action="store_true")
    parser.add_argument("--transport", nargs="+", choices=("tcp", "tls"), default=["tcp", "tls"])
    parser.add_argument("--mode", nargs="+", choices=("fresh", "reuse", "pool"), default=["fresh", "reuse", "pool"])
    parser.add_argument("--size", type=int, nargs="+", default=[64, 4096, 16384, 65536])
    parser.add_argument("--concurrency", type=int, nargs="+", default=[1, 8])
    parser.add_argument("--rate", type=int, default=1000, help="每秒计划请求数")
    parser.add_argument("--count", type=int, default=2000, help="每组计量请求数")
    parser.add_argument("--warmup", type=int, default=100, help="每组独立预热请求数")
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--timeout", type=float, default=60, help="单次运行超时秒数，压测额外加上计划发送时长")
    parser.add_argument("--output", type=Path, help="新建结果文件，省略时写入标准输出")
    args = parser.parse_args()
    if min(args.repeat, args.count, args.rate, args.timeout, *args.concurrency) <= 0 or args.warmup < 0:
        parser.error("重复次数、请求数、速率、超时和并发必须为正，预热请求数不能为负")
    args.bin = args.bin.resolve()
    if args.baseline:
        args.baseline = args.baseline.resolve()
    tool = "rpc_regression" if args.regression else "rpc_experiments" if args.experiments else "rpc_bench"
    for folder in filter(None, [args.bin, args.baseline]):
        for program in ("paozhu", tool):
            executable = folder / (program + EXE)
            if not executable.is_file():
                parser.error(f"找不到可执行文件 {executable}")
    runs = ROOT / "build/run"
    runs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=runs) as directory:
        if args.output:
            with args.output.open("x", encoding="utf-8") as out:
                return run(args, Path(directory), out)
        return run(args, Path(directory), sys.stdout)


if __name__ == "__main__":
    sys.exit(main())
