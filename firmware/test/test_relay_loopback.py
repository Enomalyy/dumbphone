#!/usr/bin/env python3
"""C-client <-> real Python relay_server.py end-to-end loopback test."""

import http.server
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

FW_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO_DIR = os.path.dirname(FW_DIR)
RELAY_DIR = os.path.join(REPO_DIR, "relay")


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class MockWahaHandler(http.server.BaseHTTPRequestHandler):
    sent_payloads = []

    def log_message(self, fmt, *args):
        pass

    def _send_json(self, obj, code=200):
        body = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        p = self.path.split("?", 1)[0]
        if p == "/api/sessions":
            self._send_json([{"name": "relay", "status": "WORKING"}])
        elif p == "/api/relay/chats":
            self._send_json([
                {"id": "15551234@c.us", "name": "Alice", "unreadCount": 1}
            ])
        elif p.startswith("/api/relay/chats/") and p.endswith("/messages"):
            self._send_json([
                {
                    "id": "waha-m1",
                    "from": "15551234@c.us",
                    "fromMe": False,
                    "body": "hello from waha",
                    "timestamp": 1733500000,
                    "ack": 2,
                }
            ])
        elif p == "/api/relay/labels":
            self._send_json([])
        else:
            self._send_json([], code=200)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length else b"{}"
        try:
            payload = json.loads(raw.decode("utf-8"))
        except Exception:
            payload = {}
        MockWahaHandler.sent_payloads.append((self.path, payload))
        if self.path.startswith("/api/sendText"):
            self._send_json({"id": "waha-sent-1", "ack": 1})
        else:
            self._send_json({"ok": True})


def compile_client(out_bin):
    deps = os.path.expanduser("~/dev-deps/usr/lib64")
    cmd = [
        "cc", "-std=gnu11", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        f"-L{deps}", f"-Wl,-rpath,{deps}",
        f"-I{FW_DIR}", f"-I{FW_DIR}/hal",
        os.path.join(FW_DIR, "test", "relay_loopback_client.c"),
        os.path.join(FW_DIR, "model", "transport.c"),
        os.path.join(FW_DIR, "model", "transport_relay.c"),
        os.path.join(FW_DIR, "host", "src", "hal_ws_posix.c"),
        "-o", out_bin,
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print("compile failed:\n" + res.stderr, file=sys.stderr)
        sys.exit(1)


def wait_tcp(port, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def main():
    with tempfile.TemporaryDirectory(prefix="dp-loopback-") as tmp:
        bin_path = os.path.join(tmp, "relay_loopback_client")
        compile_client(bin_path)

        waha_port = free_port()
        relay_port = free_port()
        waha_srv = http.server.ThreadingHTTPServer(("127.0.0.1", waha_port), MockWahaHandler)
        threading.Thread(target=waha_srv.serve_forever, daemon=True).start()

        devices_path = os.path.join(tmp, "devices.json")
        groups_path = os.path.join(tmp, "groups.json")
        tok = "a" * 64
        with open(devices_path, "w") as f:
            json.dump({"dev1": tok}, f)

        env = os.environ.copy()
        env["WAHA_API_KEY"] = "test-key"
        relay_proc = subprocess.Popen(
            [
                sys.executable,
                os.path.join(RELAY_DIR, "relay_server.py"),
                "--host", "127.0.0.1",
                "--port", str(relay_port),
                "--waha-url", f"http://127.0.0.1:{waha_port}",
                "--devices", devices_path,
                "--groups-file", groups_path,
                "--poll-interval", "0.2",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            if not wait_tcp(relay_port, timeout=5.0):
                out, err = relay_proc.communicate(timeout=2)
                print(f"relay_server failed to bind:\n{out}\n{err}", file=sys.stderr)
                return 1

            url = f"ws://127.0.0.1:{relay_port}/events"
            res = subprocess.run(
                ["timeout", "-k", "5", "20", bin_path, url, tok],
                capture_output=True, text=True,
            )
            print(res.stdout, end="")
            if res.stderr:
                print(res.stderr, end="", file=sys.stderr)
            if res.returncode != 0:
                relay_proc.terminate()
                out, err = relay_proc.communicate(timeout=3)
                print(f"--- relay stderr ---\n{err}\n--- relay stdout ---\n{out}", file=sys.stderr)
                return res.returncode

            sent_texts = [p for path, p in MockWahaHandler.sent_payloads if "sendText" in path]
            if not any(p.get("text") == "hi back" for p in sent_texts):
                print(f"FAIL: mock WAHA did not receive 'hi back': {sent_texts}", file=sys.stderr)
                return 1
            print("test_relay_loopback.py: PASS")
            return 0
        finally:
            relay_proc.terminate()
            try:
                relay_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                relay_proc.kill()
            waha_srv.shutdown()


if __name__ == "__main__":
    sys.exit(main())
