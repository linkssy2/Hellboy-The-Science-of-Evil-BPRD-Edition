"""Loopback-only RexLiveless API fixture and two-process guest ABI acceptance runner.

This server is deliberately a mock account/session directory, not the production
service or the title's multiplayer protocol. --server-only supports manual title
tests against the same fixture. Only the three fixed fixture accounts can log in.
"""
import argparse
import copy
import json
from pathlib import Path
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

ACCOUNTS = {
    name: {"gamertag": name, "xuid": f"000900000000{0x1001 + index:04X}", "gamerpic": index,
           "gamerscore": 0, "motto": "Local matchmaking fixture"}
    for index, name in enumerate(("FixtureHost", "FixtureJoiner", "FixtureThird"))
}
TOKENS = {"fixture-" + name.lower(): profile for name, profile in ACCOUNTS.items()}


class Fixture:
    def __init__(self, state_file):
        self.lock = threading.RLock()
        self.sessions = {}
        self.events = []
        self.requests = []
        self.fail_sessions = False
        self.state_file = state_file

    def snapshot(self):
        return {"sessions": self.sessions, "events": self.events, "requests": self.requests,
                "fail_sessions": self.fail_sessions}

    def save(self):
        if self.state_file:
            self.state_file.write_text(json.dumps(self.snapshot(), indent=2), encoding="utf-8")


def make_handler(fixture):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            self.dispatch()

        def do_POST(self):
            self.dispatch()

        def do_DELETE(self):
            self.dispatch()

        def dispatch(self):
            try:
                length = int(self.headers.get("Content-Length", "0"))
                if length < 0 or length > 1024 * 1024:
                    return self.reply(413, {"error": "fixture request too large"})
                body = json.loads(self.rfile.read(length)) if length else {}
                path = urlsplit(self.path).path
                token = self.headers.get("Authorization", "").removeprefix("Bearer ")
                profile = TOKENS.get(token)
                with fixture.lock:
                    fixture.requests.append({"method": self.command, "path": self.path,
                                             "account": profile["gamertag"] if profile else None})
                    status, answer = self.route(path, body, profile)
                    fixture.save()
                self.reply(status, answer)
            except (ValueError, TypeError, KeyError) as error:
                self.reply(400, {"error": str(error)})

        def reply(self, status, value):
            encoded = json.dumps(value).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(encoded)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(encoded)

        def route(self, path, body, profile):
            if path == "/fixture/state":
                return 200, copy.deepcopy(fixture.snapshot())
            if path == "/fixture/event":
                fixture.events.append(body)
                return 200, {}
            if path == "/fixture/fail-sessions":
                fixture.fail_sessions = bool(body["enabled"])
                return 200, {}
            if path == "/fixture/qos-wire":
                fixture.sessions[body["id"]]["qos"] = body["data"]
                return 200, {}
            if path == "/api/account/login":
                user = ACCOUNTS.get(body.get("gamertag"))
                if not user or body.get("password") != "fixture-only":
                    return 401, {"error": "Use a fixed local fixture account and fixture-only password"}
                return 200, {"token": "fixture-" + user["gamertag"].lower(), "profile": user}
            if path == "/api/account/create":
                return 405, {"error": "Account creation is disabled in the local fixture"}
            if path in ("/api/gamerpics", "/api/themes", "/api/titles"):
                return 200, {path.rsplit("/", 1)[-1]: [], "version": "fixture"}
            if not profile:
                return 401, {"error": "fixture token required"}
            if path == "/api/sync":
                address = "127.0.0.3" if profile["gamertag"] == "FixtureHost" else "127.0.0.2"
                return 200, {"me": profile, "public_ip": address, "friends": [], "requests": [],
                             "messages": [], "notifications": [], "xts_port": 0, "relay_port": 0}
            if path == "/api/account/logout":
                return 200, {}
            if path.startswith("/api/titles/") and path.endswith("/report"):
                return 200, {"title": {"title_id": path.split("/")[3], **body}}
            if path.startswith("/api/sessions"):
                if fixture.fail_sessions:
                    return 503, {"error": "deliberate local transport/service failure"}
                if path == "/api/sessions":
                    if self.command == "GET":
                        title = parse_qs(urlsplit(self.path).query).get("title_id", [None])[0]
                        return 200, {"sessions": [session for session in fixture.sessions.values()
                                                  if title is None or session["title_id"] == title]}
                    if body.get("title_id") != "4B4E07D3":
                        return 400, {"error": "wrong title"}
                    session = copy.deepcopy(body)
                    key = session["id"]
                    old = fixture.sessions.get(key)
                    if old and old["host"]["xuid"] != profile["xuid"]:
                        return 403, {"error": "session owner mismatch"}
                    # QoS belongs to its separate endpoint and survives member-count updates.
                    if old and "qos" in old:
                        session["qos"] = old["qos"]
                    if len(bytes.fromhex(session["info"])) != 60:
                        return 400, {"error": "session info must be 60 bytes"}
                    session["host"] = profile
                    fixture.sessions[key] = session
                    return 200, {"session": session}
                parts = path.split("/")
                session = fixture.sessions.get(parts[3])
                if session is None:
                    return 404, {"error": "session ended"}
                if self.command == "GET":
                    return 200, {"session": session}
                if session["host"]["xuid"] != profile["xuid"]:
                    return 403, {"error": "session owner mismatch"}
                if len(parts) == 5 and parts[4] == "qos":
                    if set(body) != {"data"}:
                        return 400, {"error": "public-compatible fixture accepts only the opaque data field"}
                    session["qos"] = body["data"]
                    return 200, {}
                if self.command == "DELETE":
                    del fixture.sessions[parts[3]]
                    return 200, {}
            return 404, {"error": "unsupported fixture endpoint: " + path}
    return Handler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server-only", action="store_true")
    parser.add_argument("--port", type=int, default=1396)
    parser.add_argument("--ready-file", type=Path)
    parser.add_argument("--state-file", type=Path)
    parser.add_argument("--client", type=Path)
    parser.add_argument("--directory", type=Path)
    args = parser.parse_args()
    if not args.server_only and not args.client:
        parser.error("--client is required unless --server-only is set")
    if args.port != 1396:
        parser.error("The isolated peer sockets require the loopback server on port 1396")
    directory = (args.directory or Path("out/tests/rexliveless-matchmaking")).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    state_file = args.state_file or directory / "server-state.json"
    fixture = Fixture(state_file)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(fixture))
    endpoint = f"http://127.0.0.1:{server.server_port}"
    ready = {"endpoint": endpoint, "password": "fixture-only", "accounts": ACCOUNTS}
    if args.ready_file:
        args.ready_file.parent.mkdir(parents=True, exist_ok=True)
        args.ready_file.write_text(json.dumps(ready, indent=2), encoding="utf-8")
    print(json.dumps(ready), flush=True)
    if args.server_only:
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            server.server_close()
        return 0
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    clients = []
    streams = []
    try:
        for role in ("host", "joiner"):
            log = (directory / (role + ".log")).open("w", encoding="utf-8")
            streams.append(log)
            clients.append(subprocess.Popen([str(args.client.resolve()), role, endpoint, str(directory / role)],
                                            stdout=log, stderr=subprocess.STDOUT))
            if role == "host":
                deadline = time.monotonic() + 20
                while time.monotonic() < deadline:
                    with fixture.lock:
                        if any(event.get("name") == "host-ready" for event in fixture.events):
                            break
                    if clients[0].poll() is not None:
                        raise RuntimeError("host fixture failed before advertising")
                    time.sleep(0.02)
                else:
                    raise TimeoutError("host did not advertise")
        for process in clients:
            status = process.wait(timeout=45)
            (directory / (process.args[1] + ".exit")).write_text(str(status) + "\n", encoding="utf-8")
            if status:
                raise RuntimeError("guest matchmaking client failed")
        with fixture.lock:
            events = {event.get("name") for event in fixture.events}
            required = {"host-ready", "host-admitted", "host-full-rejected", "host-left", "host-rejoined", "host-ended", "joiner-pass"}
            if not required <= events or fixture.sessions:
                raise RuntimeError("missing phase evidence or leaked server session")
        print("PASS: two independent guest clients; login, advertise, search, join, full rejection, leave, no-match, failure/recovery, host end, XNADDR and real loopback UDP", flush=True)
        return 0
    except (RuntimeError, TimeoutError, subprocess.TimeoutExpired) as error:
        print("FAIL:", error, flush=True)
        return 1
    finally:
        for process in clients:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        for stream in streams:
            stream.close()
        server.shutdown()
        server.server_close()
        fixture.save()
        for role in ("host", "joiner"):
            path = directory / (role + ".log")
            if path.exists():
                print(f"--- {role} ---\n{path.read_text(encoding='utf-8')}", flush=True)


if __name__ == "__main__":
    raise SystemExit(main())
