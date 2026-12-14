"""Exercise a foreground Paozhu server compiled to bind only to loopback."""

import argparse
from contextlib import closing
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import ssl
import subprocess
import sys
import time

from h2.connection import H2Connection
from h2.events import ConnectionTerminated, DataReceived, ResponseReceived, StreamEnded, StreamReset
from websockets.sync.client import connect


HOST = "127.0.0.1"
HTTP, HTTPS = 18871, 18872
ROUTES = {
    "/plaintext": ("text/plain; charset=UTF-8", b"Hello, World!"),
    "/json": ("application/json; charset=UTF-8", b'{"message":"Hello, World!"}'),
}


def check(path, status, content_type, body):
    if status != 200 or (content_type, body) != ROUTES[path]:
        raise ValueError(f"{path}: {status} {content_type} {body!r}")
    return [path, status, content_type, body.decode()]


def http1(connection):
    results = []
    with closing(connection):
        for path in ROUTES:
            connection.request("GET", path, headers={"Host": "localhost"})
            with connection.getresponse() as response:
                results.append(check(path, response.status, response.getheader("Content-Type"), response.read()))
    return results


def http2(context):
    results = []
    context.set_alpn_protocols(["h2"])
    with socket.create_connection((HOST, HTTPS), timeout=4) as raw:
        with context.wrap_socket(raw, server_hostname="localhost") as sock:
            if sock.selected_alpn_protocol() != "h2":
                raise ValueError("TLS did not negotiate HTTP/2")
            client = H2Connection()
            client.initiate_connection()
            for path in ROUTES:
                stream = client.get_next_available_stream_id()
                client.send_headers(stream, [
                    (":method", "GET"), (":scheme", "https"),
                    (":authority", "localhost"), (":path", path),
                ], end_stream=True)
                sock.sendall(client.data_to_send())
                headers = {}
                body = bytearray()
                done = False
                while not done:
                    data = sock.recv(65536)
                    if not data:
                        raise EOFError(f"{path}: missing END_STREAM")
                    for event in client.receive_data(data):
                        if isinstance(event, (StreamReset, ConnectionTerminated)):
                            raise ValueError(event)
                        if getattr(event, "stream_id", None) != stream:
                            continue
                        if isinstance(event, ResponseReceived):
                            headers = dict(event.headers)
                        elif isinstance(event, DataReceived):
                            body.extend(event.data)
                        elif isinstance(event, StreamEnded):
                            done = True
                    sock.sendall(client.data_to_send())
                results.append(check(path, int(headers[b":status"]), headers[b"content-type"].decode(), body))
            client.close_connection()
            sock.sendall(client.data_to_send())
    return results


def websocket():
    messages = ("Paozhu 文本", bytes(range(256)))
    with connect(f"ws://{HOST}:{HTTP}/ws", open_timeout=4, close_timeout=4,
                 compression=None, proxy=None) as ws:
        for message in messages:
            ws.send(message)
            if ws.recv(timeout=4) != message:
                raise ValueError(f"WebSocket {type(message).__name__} changed in transit")
    if ws.close_code != 1000:
        raise ValueError(f"WebSocket closed with {ws.close_code}")
    return {"text": messages[0], "binary_bytes": len(messages[1]), "close": ws.close_code}


def interrupt(server):
    if os.name != "nt":
        server.send_signal(signal.SIGINT)
        return

    # Attach only a temporary helper to the server's private console.
    subprocess.run([sys.executable, "-c", """
import ctypes
import sys
kernel = ctypes.windll.kernel32
kernel.FreeConsole()
if not kernel.AttachConsole(int(sys.argv[1])):
    raise ctypes.WinError()
if not kernel.SetConsoleCtrlHandler(None, True) or not kernel.GenerateConsoleCtrlEvent(0, 0):
    raise ctypes.WinError()
""", str(server.pid)], creationflags=subprocess.CREATE_NO_WINDOW, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--loopback-build", type=Path, required=True,
                        help="foreground executable built with both loopback bindings (see README)")
    parser.add_argument("--posix-config", action="store_true", help="use forward slashes for old Windows builds")
    args = parser.parse_args()
    config = Path("conf/server.conf").resolve(strict=True)
    context = ssl.create_default_context(cafile="conf/localhost.pem")
    context.set_alpn_protocols(["http/1.1"])
    for port in (HTTP, HTTPS, 18873):
        with socket.socket() as sock:
            sock.bind((HOST, port))

    options = {"start_new_session": True}
    if os.name == "nt":
        info = subprocess.STARTUPINFO()
        info.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        info.wShowWindow = 0
        options = {"creationflags": subprocess.CREATE_NEW_CONSOLE, "startupinfo": info}
    command = [args.loopback_build.resolve(strict=True), config.as_posix() if args.posix_config else str(config)]
    with open(f"loopback-{os.getpid()}.log", "wb") as log:
        print(f"Server log: {log.name}", file=sys.stderr)
        server = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, **options)
    try:
        deadline = time.monotonic() + 8
        while server.poll() is None:
            try:
                with socket.create_connection((HOST, HTTP), timeout=0.2):
                    break
            except OSError:
                if time.monotonic() >= deadline:
                    raise TimeoutError("Server did not start")
                time.sleep(0.05)
        else:
            raise RuntimeError(f"Server exited during startup: {server.returncode}")
        results = {
            "http": http1(http.client.HTTPConnection(HOST, HTTP, timeout=4)),
            "https": http1(http.client.HTTPSConnection("localhost", HTTPS, timeout=4, context=context)),
            "websocket": websocket(),
            "http2": http2(context),
        }
    finally:
        try:
            began = time.monotonic()
            if server.poll() is not None:
                raise RuntimeError(f"Server exited before SIGINT: {server.returncode}")
            interrupt(server)
            code = server.wait(timeout=20)
            print(f"SIGINT exit {code} after {time.monotonic() - began:.3f}s", file=sys.stderr)
            if code:
                raise subprocess.CalledProcessError(code, command)
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
    print(json.dumps(results))


if __name__ == "__main__":
    main()
