"""Configure an isolated Paozhu source archive for native RPC measurements."""

import argparse
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tree", type=Path, help="source archive under build/, e.g. build/base")
    parser.add_argument("cmake_args", nargs=argparse.REMAINDER, help="extra CMake options")
    args = parser.parse_args()
    tree = args.tree.resolve()
    build = ROOT / "build"
    if build not in tree.parents or (tree / ".git").exists():
        parser.error("use an isolated source archive under build/")

    def update(path, data):
        destination = (tree / path).resolve()
        if tree not in destination.parents:
            parser.error(f"{path} resolves outside the archive")
        destination.parent.mkdir(parents=True, exist_ok=True)
        if not destination.exists() or destination.read_bytes() != data:
            destination.write_bytes(data)

    # 仅修改基准副本的 IPv4 监听地址，运行配置同时关闭 IPv6。
    server = Path("vendor/httpserver/src/server.cpp")
    source = (tree / server).read_bytes()
    public = b"asio::ip::tcp::endpoint(asio::ip::tcp::v4(), port)"
    local = b"asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port)"
    if source.count(public) + source.count(local) != 1:
        parser.error("cannot identify the IPv4 listener in setupAcceptor")
    update(server, source.replace(public, local))
    for path in ("CMakeLists.txt", "tests/CMakeLists.txt", "Benchmark/rpc/bench.cpp", "Benchmark/rpc/experiments.cpp",
                 "Benchmark/rpc/profile.hpp", "tests/rpc/regression.cpp"):
        update(path, (ROOT / path).read_bytes())
    update("controller/src/rpc_bench_echo.cpp", (ROOT / "Benchmark/rpc/rpc_bench_echo.cpp").read_bytes())
    subprocess.run(["cmake", "-S", tree, "-B", tree.with_name(tree.name + "-out"),
                    "-DCMAKE_BUILD_TYPE=Release", *args.cmake_args,
                    "-DENABLE_RPC_TOOLS=ON", "-DPAOZHU_DOCKER_MODE=ON"], check=True)


if __name__ == "__main__":
    main()
