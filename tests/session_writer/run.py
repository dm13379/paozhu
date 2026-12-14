"""Run from an x64 Visual Studio developer shell. See README.md."""
from argparse import ArgumentParser
from pathlib import Path
import os
import subprocess

parser = ArgumentParser()
parser.add_argument("tree", type=Path)
parser.add_argument("dependencies", type=Path, help="x64-windows install prefix")
parser.add_argument("output", type=Path)
parser.add_argument("--writer", type=Path, help="alternate client_session.cpp")
args = parser.parse_args()
root = args.tree.resolve()
deps = args.dependencies.resolve()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=True)
src = root / "vendor/httpserver/src"
probe = Path(__file__).resolve().with_name("probe.cpp")
writer = args.writer.resolve() if args.writer else src / "client_session.cpp"


def source(name):
    return (src / name).read_text(encoding="utf-8")


def definition(text, signature):
    start = text.index("\n" + signature) + 1
    end = text.index("\n}", start) + 2
    return text[start:end] + "\n"


# The HTTP/2 sender guard counts active senders on the process singleton.
# Compile the actual singleton and its shutdown and routing dependencies in
# isolation so that no generated controllers or startup objects are needed.
server = source("server.cpp")
app = '#include "server.h"\nnamespace http\n{\n'
app += definition(server, "httpserver &get_server_app()")
app += next(line for line in server.splitlines() if line.endswith(" httpserver::peer_pool_slots;")) + "\n"
app += definition(server, "void httpserver::stop_accept_pool()")
app += definition(server, "void httpserver::request_stop()")
(out / "app.cpp").write_text(app + "}\n", encoding="utf-8")

router = source("router.cpp")
route = router[:router.index("namespace http")] + "namespace http\n{\n"
for name in ("_handlers", "_slots"):
    route += next(line for line in source("httppeer.cpp").splitlines() if line.endswith(f" {name};")) + "\n"
for signature in (
    "router &get_router()",
    "int checked_idx(",
    "unsigned int router::host_slot(",
    "unsigned int router::peer_slot(",
    "int router::find_in_slot(unsigned int slot, std::string_view key)",
    "int router::find_in_slot(unsigned int slot, std::string_view key,",
    "int router::find_name_in_slots(",
    "int router::find_sitecontent(",
    "void router::run_timeloop_task(",
):
    route += definition(router, signature)
(out / "route.cpp").write_text(route + "}\n", encoding="utf-8")

includes = [deps / "include", root]
for tree in ("vendor/httpserver", "orm", "models", "controller/include", "libs", "include", "common"):
    includes.append(root / tree)
    includes.extend(path for path in (root / tree).rglob("*") if path.is_dir())
includes.extend((root / "vendor").glob("*/include"))
includes.extend(root / path for path in ("viewsrc/include", "viewsrc", "websockets", "sockets", "mqtt", "vendor/httpcli", "controller"))
flags = "/nologo /std:c++23preview /utf-8 /EHsc /O2 /MD /Gy /Gw /bigobj /DASIO_STANDALONE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_WIN32_WINNT=0x0601 /DNDEBUG"
(out / "flags.rsp").write_text(flags + "".join(f' /I"{path}"' for path in includes), encoding="utf-8")
units = "serverconfig server_localvar func threadpool urlcode datetime request base64 cookie clientdatacache send_ring_queue"
sources = [probe, out / "app.cpp", out / "route.cpp", *(src / f"{name}.cpp" for name in units.split())]
os.chdir(out)
subprocess.run(["cl", "@flags.rsp", "/c", *sources], check=True)
subprocess.run(["cl", "@flags.rsp", "/c", "/Fo:writer.obj", writer], check=True)
objects = [path.stem + ".obj" for path in sources]
subprocess.run(["link", "/nologo", "/OPT:REF", "/OPT:ICF", "/OUT:probe.exe", "writer.obj", *objects,
                f"/LIBPATH:{deps / 'lib'}", "libcrypto.lib", "libssl.lib", "zlib.lib", "Ws2_32.lib", "crypt32.lib"], check=True)
os.environ["PATH"] = str(deps / "bin") + os.pathsep + os.environ["PATH"]
print("writer.obj", Path("writer.obj").stat().st_size, "probe.exe", Path("probe.exe").stat().st_size, flush=True)
subprocess.run([out / "probe.exe"], check=True)
