#!/usr/bin/env python3
"""End-to-end integration tests for iot-claw using a mock OpenAI server."""

import hashlib
import json
import os
import select
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CLAW_BIN = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.abspath("./iot-claw")
PROMPT = b"you> "


def network_scope(channel, *fields):
    identity = b"".join(str(len(f.encode())).encode() + b":" + f.encode() for f in fields)
    return channel + ":" + hashlib.sha256(identity).hexdigest()


def classic_scope(port):
    return network_scope("mqtt", "classic", f"mqtt://127.0.0.1:{port}", "iot-claw",
                         "", "iot-claw/request", "iot-claw/response")


def peer_file(scope, session, peer):
    base = hashlib.sha256((scope + ":" + session).encode()).hexdigest()
    return f"net-{base}-{hashlib.sha256(peer.encode()).hexdigest()}.jsonl"


class MockOpenAIServer:
    def __init__(self, tls=False, certfile=None, keyfile=None):
        self.requests = []
        self._script = []
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self.scheme = "https" if tls else "http"
        self.default_spec = {
            "status": 200,
            "body": {"choices": [{"message": {"role": "assistant", "content": "ok"}}]},
        }
        server = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw = self.rfile.read(length) if length else b""
                try:
                    parsed = json.loads(raw.decode("utf-8")) if raw else None
                except Exception:
                    parsed = None
                record = {
                    "method": "POST",
                    "path": self.path,
                    "headers": {k.lower(): v for k, v in self.headers.items()},
                    "raw_body": raw,
                    "json": parsed,
                }
                with server._lock:
                    server.requests.append(record)
                    if server._script:
                        spec = server._script.pop(0)
                    else:
                        spec = server.default_spec
                    server._cond.notify_all()
                if callable(spec):
                    spec = spec(record)
                if spec is None:
                    spec = server.default_spec
                gate = spec.get("gate")
                if gate is not None:
                    gate.wait(timeout=spec.get("gate_timeout", 5))
                delay = spec.get("delay", 0)
                if delay:
                    time.sleep(delay)
                status = spec.get("status", 200)
                sse_chunks = spec.get("sse_chunks")
                if sse_chunks is not None:
                    self.send_response(status)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Transfer-Encoding", "chunked")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    for chunk in sse_chunks:
                        data = chunk.encode("utf-8")
                        self.wfile.write(f"{len(data):x}\r\n".encode("ascii") + data + b"\r\n")
                        self.wfile.flush()
                    if not spec.get("sse_truncate"):
                        self.wfile.write(b"0\r\n\r\n")
                        self.wfile.flush()
                    else:
                        self.close_connection = True
                    return
                sse_raw = spec.get("sse_raw")
                if sse_raw is not None:
                    payload = sse_raw.encode("utf-8")
                    self.send_response(status)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                    self.wfile.flush()
                    hold = spec.get("sse_raw_hold", 0)
                    if hold:
                        time.sleep(hold)
                    self.close_connection = True
                    return
                body = spec.get("body", server.default_spec["body"])
                if isinstance(body, (dict, list)):
                    payload = json.dumps(body).encode("utf-8")
                elif isinstance(body, str):
                    payload = body.encode("utf-8")
                else:
                    payload = bytes(body)
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Connection", "close")
                self.end_headers()
                try:
                    self.wfile.write(payload)
                except BrokenPipeError:
                    pass
                self.close_connection = True

        class Server(ThreadingHTTPServer):
            daemon_threads = True
            allow_reuse_address = True

        self.httpd = Server(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        if tls:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(certfile=certfile, keyfile=keyfile)
            self.httpd.socket = ctx.wrap_socket(self.httpd.socket, server_side=True)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    @property
    def api_base(self):
        return f"{self.scheme}://127.0.0.1:{self.port}/v1"

    def start(self):
        self.thread.start()
        return self

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=2)

    def script(self, specs):
        with self._lock:
            self._script = list(specs)

    def request_count(self):
        with self._lock:
            return len(self.requests)

    def get_requests(self):
        with self._lock:
            return list(self.requests)

    def wait_for_requests(self, count, timeout=3.0):
        deadline = time.monotonic() + timeout
        with self._cond:
            while len(self.requests) < count:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise AssertionError(
                        f"timed out waiting for {count} requests, got {len(self.requests)}"
                    )
                self._cond.wait(remaining)
            return list(self.requests)


def text_response(content):
    return {
        "status": 200,
        "body": {"choices": [{"message": {"role": "assistant", "content": content}}]},
    }


def tool_call_response(name, arguments, call_id="call_1"):
    args = arguments if isinstance(arguments, str) else json.dumps(arguments)
    return {
        "status": 200,
        "body": {
            "choices": [
                {
                    "message": {
                        "role": "assistant",
                        "content": None,
                        "tool_calls": [
                            {
                                "id": call_id,
                                "type": "function",
                                "function": {"name": name, "arguments": args},
                            }
                        ],
                    }
                }
            ]
        },
    }


def find_tool_function(req_json, name):
    for tool in req_json.get("tools", []) or []:
        fn = tool.get("function", {})
        if fn.get("name") == name:
            return fn
    return None


def copy_repo_path(relpath, workspace):
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    src = os.path.join(repo_root, relpath)
    inside_workspace = relpath[len("workspace/"):] if relpath.startswith("workspace/") else relpath
    dst = os.path.join(workspace, inside_workspace)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


class MockWeatherServer:
    def __init__(self, body="Chengdu: Sunny 20C\n"):
        self.requests = []
        self.body = body
        server = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                server.requests.append(self.path)
                payload = server.body.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(payload)
                self.close_connection = True

        class Server(ThreadingHTTPServer):
            daemon_threads = True
            allow_reuse_address = True

        self.httpd = Server(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self):
        self.thread.start()
        return self

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=2)


def deep_merge(base, extra):
    for key, value in (extra or {}).items():
        if isinstance(value, dict) and isinstance(base.get(key), dict):
            deep_merge(base[key], value)
        else:
            base[key] = value
    return base


class ClawSession:
    def __init__(self, workspace, api_base, overrides=None, env=None, session="test", tui_mode=True,
                 stderr=subprocess.STDOUT):
        self.workspace = workspace
        self.session = session
        self._tmpdir = tempfile.mkdtemp(prefix="iot-claw-cfg-")
        cfg = {
            "model": "mock-model",
            "api_base": api_base,
            "api_key": "",
            "workspace": workspace,
            "session": session,
            "max_tool_iterations": 8,
            "max_history_messages": 40,
            "request_timeout_sec": 5,
            "shell": {
                "enabled": True,
                "timeout_sec": 5,
                "max_output_bytes": 65536,
            },
        }
        deep_merge(cfg, overrides)
        self._cfg_path = os.path.join(self._tmpdir, "config.json")
        with open(self._cfg_path, "w", encoding="utf-8") as f:
            json.dump(cfg, f)
        child_env = os.environ.copy()
        child_env["IOT_CLAW_API_KEY"] = "sk-test-key"
        child_env["NO_PROXY"] = "127.0.0.1,localhost"
        child_env["no_proxy"] = "127.0.0.1,localhost"
        if env:
            child_env.update(env)
        cmd = [CLAW_BIN, "-c", self._cfg_path, "-w", workspace]
        if tui_mode:
            cmd.append("tui")
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=stderr,
            env=child_env,
            bufsize=0,
        )
        self._buf = b""

    def send(self, line):
        self.proc.stdin.write((line + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def close_stdin(self):
        try:
            self.proc.stdin.close()
        except Exception:
            pass

    def read_until(self, marker, timeout=3.0):
        if isinstance(marker, str):
            marker = marker.encode("utf-8")
        deadline = time.monotonic() + timeout
        fd = self.proc.stdout.fileno()
        while marker not in self._buf:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(
                    f"timeout waiting for {marker!r}; buffered output: {self._buf.decode(errors='replace')!r}"
                )
            ready, _, _ = select.select([fd], [], [], min(remaining, 0.2))
            if ready:
                chunk = os.read(fd, 4096)
                if not chunk:
                    raise AssertionError(
                        f"process ended while waiting for {marker!r}; output: "
                        f"{self._buf.decode(errors='replace')!r}"
                    )
                self._buf += chunk
            elif self.proc.poll() is not None:
                # Final read to flush any remaining bytes.
                try:
                    chunk = os.read(fd, 4096)
                except OSError:
                    chunk = b""
                if chunk:
                    self._buf += chunk
                    continue
                raise AssertionError(
                    f"process exited while waiting for {marker!r}; output: "
                    f"{self._buf.decode(errors='replace')!r}"
                )
        idx = self._buf.index(marker) + len(marker)
        out = self._buf[:idx]
        self._buf = self._buf[idx:]
        return out.decode(errors="replace")

    def read_prompt(self, timeout=3.0):
        return self.read_until(PROMPT, timeout=timeout)

    def wait_and_read(self, timeout=3.0):
        try:
            code = self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            code = self.proc.wait()
            raise AssertionError(f"process did not exit; output: {self._buf.decode(errors='replace')!r}")
        rest = b""
        fd = self.proc.stdout.fileno()
        while True:
            ready, _, _ = select.select([fd], [], [], 0.05)
            if not ready:
                break
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            rest += chunk
        return code, (self._buf + rest).decode(errors="replace")

    def terminate(self, timeout=3.0):
        try:
            self.proc.send_signal(signal.SIGTERM)
        except ProcessLookupError:
            pass
        return self.wait_and_read(timeout=timeout)

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        for stream in (self.proc.stdin, self.proc.stdout):
            try:
                if stream:
                    stream.close()
            except Exception:
                pass
        shutil.rmtree(self._tmpdir, ignore_errors=True)


def read_jsonl(path):
    if not os.path.exists(path):
        return []
    items = []
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                items.append(json.loads(line))
    return items


class IntegrationTests(unittest.TestCase):
    def setUp(self):
        self.server = MockOpenAIServer().start()
        self.workspace = tempfile.mkdtemp(prefix="iot-claw-ws-")

    def tearDown(self):
        self.server.stop()
        shutil.rmtree(self.workspace, ignore_errors=True)

    def start_session(self, overrides=None, env=None, session="test", api_base=None, tui_mode=True):
        cw = ClawSession(
            self.workspace,
            api_base or self.server.api_base,
            overrides=overrides,
            env=env,
            session=session,
            tui_mode=tui_mode,
        )
        self.addCleanup(cw.close)
        if tui_mode:
            cw.read_prompt()
        return cw

    def test_workspace_exclusive_writer_and_restart(self):
        first = self.start_session()
        second = ClawSession(os.path.join(self.workspace, "."), self.server.api_base, session="different")
        self.addCleanup(second.close)
        code, out = second.wait_and_read(timeout=3)
        self.assertNotEqual(code, 0)
        self.assertIn("already in use", out)
        first.proc.kill()
        first.proc.wait(timeout=3)
        restarted = self.start_session()
        restarted.send("/exit")
        self.assertEqual(restarted.wait_and_read()[0], 0)

    def test_plain_chat_and_commands(self):
        self.server.script([text_response("pong")])
        cw = self.start_session()
        cw.send("hi")
        out = cw.read_prompt()
        self.assertIn("assistant> pong", out)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 1)
        req = reqs[0]
        self.assertEqual(req["path"], "/v1/chat/completions")
        self.assertEqual(req["headers"].get("authorization"), "Bearer sk-test-key")
        msgs = req["json"]["messages"]
        self.assertEqual(msgs[0]["role"], "system")
        self.assertEqual(msgs[-1]["role"], "user")
        self.assertEqual(msgs[-1]["content"], "hi")

        cw.send("/help")
        out = cw.read_prompt()
        self.assertIn("/clear", out)
        self.assertIn("/exit", out)
        self.assertIn("/skills", out)
        self.assertIn("/tools", out)
        cw.send("   ")
        out = cw.read_prompt()
        self.assertNotIn("assistant>", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_sessions_dir_override(self):
        custom_dir = os.path.join(self.workspace, "custom_sessions")
        self.server.script([text_response("custom-ok")])
        cw = self.start_session(
            overrides={"sessions_dir": custom_dir},
            session="customsess",
        )
        cw.send("hi")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> custom-ok", out)
        custom_file = os.path.join(custom_dir, "customsess.jsonl")
        self.assertTrue(os.path.exists(custom_file))
        lines = read_jsonl(custom_file)
        self.assertEqual([m["role"] for m in lines], ["user", "assistant"])
        self.assertFalse(os.path.exists(os.path.join(self.workspace, "sessions", "customsess.jsonl")))
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def _binary_has_lua(self):
        env_val = os.environ.get("ENABLE_LUA")
        if env_val in ("0", "1"):
            return env_val == "1"
        try:
            with open(CLAW_BIN, "rb") as f:
                data = f.read()
            return b"lua_newstate" in data or b"liblua" in data
        except OSError:
            return False

    def test_skills_and_tools_commands(self):
        copy_repo_path("workspace/skills/weather/SKILL.md", self.workspace)
        copy_repo_path("workspace/tools/text_stats.lua", self.workspace)
        cw = self.start_session(session="listcmds")
        cw.send("/skills")
        out = cw.read_prompt()
        self.assertIn("Skills (1):", out)
        self.assertIn("weather", out)
        self.assertIn("Get current weather and forecasts", out)
        cw.send("/tools")
        out = cw.read_prompt()
        has_lua = self._binary_has_lua()
        self.assertIn(f"Tools ({5 if has_lua else 4}):", out)
        self.assertIn("- shell:", out)
        self.assertIn("- read_file:", out)
        self.assertIn("- write_file:", out)
        self.assertIn("- cron:", out)
        if has_lua:
            self.assertIn("- text_stats: Count words and characters", out)
        else:
            self.assertNotIn("- text_stats:", out)
        self.assertEqual(self.server.request_count(), 0)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_memory_persistence_and_clear(self):
        self.server.script([text_response("saved"), text_response("again-ok"), text_response("fresh-ok")])
        cw = self.start_session()
        cw.send("remember-me")
        out = cw.read_prompt()
        self.assertIn("assistant> saved", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        session_file = os.path.join(self.workspace, "sessions", "test.jsonl")
        lines = read_jsonl(session_file)
        self.assertEqual([m["role"] for m in lines], ["user", "assistant"])
        self.assertEqual(lines[0]["content"], "remember-me")
        self.assertEqual(lines[1]["content"], "saved")

        cw = self.start_session()
        cw.send("again")
        out = cw.read_prompt()
        self.assertIn("assistant> again-ok", out)
        req = self.server.get_requests()[-1]
        msgs = req["json"]["messages"]
        contents = [m.get("content") for m in msgs]
        self.assertIn("remember-me", contents)
        self.assertIn("saved", contents)
        self.assertEqual(msgs[-1]["content"], "again")

        cw.send("/clear")
        out = cw.read_prompt()
        self.assertIn("history cleared", out)
        self.assertEqual(os.path.getsize(session_file), 0)

        cw.send("fresh")
        out = cw.read_prompt()
        self.assertIn("assistant> fresh-ok", out)
        req = self.server.get_requests()[-1]
        msgs = req["json"]["messages"]
        self.assertEqual(len(msgs), 2)
        self.assertEqual(msgs[0]["role"], "system")
        self.assertEqual(msgs[1]["role"], "user")
        self.assertEqual(msgs[1]["content"], "fresh")
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_busy_single_task_and_eof_during_task(self):
        gate = threading.Event()
        self.server.script([{"status": 200, "gate": gate,
                             "body": text_response("first-reply")["body"]}])
        cw = self.start_session()
        cw.send("first")
        self.server.wait_for_requests(1)
        cw.send("second")
        out = cw.read_prompt()
        self.assertIn("busy: current task is still running", out)
        gate.set()
        out = cw.read_prompt()
        self.assertIn("assistant> first-reply", out)
        self.assertEqual(self.server.request_count(), 1)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        # EOF during an active request: reply must still be printed and process exits 0.
        gate2 = threading.Event()
        self.server.script([{"status": 200, "gate": gate2,
                             "body": text_response("eof-reply")["body"]}])
        cw2 = self.start_session()
        cw2.send("first")
        self.server.wait_for_requests(2)
        cw2.close_stdin()
        gate2.set()
        code, out = cw2.wait_and_read(timeout=3)
        self.assertEqual(code, 0)
        self.assertIn("assistant> eof-reply", out)

    def test_provider_errors_recover(self):
        self.server.script([
            {"status": 500, "body": {"error": "boom"}},
            text_response("pong"),
            {"status": 200, "body": "not json"},
            text_response("pong2"),
        ])
        cw = self.start_session()
        cw.send("hi")
        out = cw.read_prompt()
        self.assertIn("error>", out)
        self.assertIn("HTTP 500", out)
        session_file = os.path.join(self.workspace, "sessions", "test.jsonl")
        self.assertEqual(read_jsonl(session_file), [])

        cw.send("again")
        out = cw.read_prompt()
        self.assertIn("assistant> pong", out)
        lines = read_jsonl(session_file)
        self.assertEqual([m["role"] for m in lines], ["user", "assistant"])
        self.assertEqual(lines[0]["content"], "again")

        cw.send("bad")
        out = cw.read_prompt()
        self.assertIn("error>", out)
        self.assertIn("invalid JSON", out)
        cw.send("ok")
        out = cw.read_prompt()
        self.assertIn("assistant> pong2", out)

        cw.send("x" * 5000)
        out = cw.read_prompt()
        self.assertIn("error> input line too long", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        # Timeout path in a fresh session.
        self.server.script([
            {"status": 200, "delay": 2.0, "body": text_response("late")["body"]},
            text_response("after-timeout"),
        ])
        cw2 = self.start_session(overrides={"request_timeout_sec": 1}, session="timeout")
        start = time.monotonic()
        cw2.send("slow")
        out = cw2.read_prompt(timeout=3)
        elapsed = time.monotonic() - start
        self.assertIn("error>", out)
        self.assertLess(elapsed, 3.0)
        cw2.send("next")
        out = cw2.read_prompt(timeout=3)
        self.assertIn("assistant> after-timeout", out)
        cw2.send("/exit")
        code, _ = cw2.wait_and_read()
        self.assertEqual(code, 0)

    def test_weather_skill_shell_curl(self):
        copy_repo_path("workspace/skills/weather/SKILL.md", self.workspace)
        weather = MockWeatherServer().start()
        self.addCleanup(weather.stop)
        command = f"curl -s http://127.0.0.1:{weather.port}/weather/Chengdu"
        self.server.script([
            tool_call_response("shell", {"command": command}, call_id="call_w1"),
            text_response("Chengdu is sunny, 20C."),
        ])
        cw = self.start_session()
        cw.send("成都天气怎么样")
        out = cw.read_prompt(timeout=6)
        self.assertIn("assistant> Chengdu is sunny, 20C.", out)

        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 2)
        first = reqs[0]["json"]
        system = first["messages"][0]
        self.assertEqual(system["role"], "system")
        self.assertIn("weather", system["content"])
        self.assertIn("wttr.in", system["content"])
        self.assertIn("shell", system["content"])
        shell_fn = find_tool_function(first, "shell")
        self.assertIsNotNone(shell_fn)
        cmd_param = shell_fn["parameters"]["properties"]["command"]
        self.assertEqual(cmd_param["type"], "string")

        second_msgs = reqs[1]["json"]["messages"]
        tool_msg = second_msgs[-1]
        self.assertEqual(tool_msg["role"], "tool")
        self.assertEqual(tool_msg["tool_call_id"], "call_w1")
        tool_result = json.loads(tool_msg["content"])
        self.assertEqual(tool_result["exit_code"], 0)
        self.assertIn("Chengdu: Sunny 20C", tool_result["stdout"])
        self.assertEqual(weather.requests, ["/weather/Chengdu"])

        session_file = os.path.join(self.workspace, "sessions", "test.jsonl")
        lines = read_jsonl(session_file)
        self.assertEqual([m["role"] for m in lines], ["user", "assistant", "tool", "assistant"])
        self.assertIn("tool_calls", lines[1])
        self.assertEqual(lines[3]["content"], "Chengdu is sunny, 20C.")
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_lua_tool_text_stats(self):
        if not self._binary_has_lua():
            self.skipTest("built with ENABLE_LUA=0")
        copy_repo_path("workspace/tools/text_stats.lua", self.workspace)
        self.server.script([
            tool_call_response("text_stats", {"text": "hello world"}, call_id="call_l1"),
            text_response("done"),
        ])
        cw = self.start_session()
        cw.send("count text")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> done", out)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 2)
        self.assertIsNotNone(find_tool_function(reqs[0]["json"], "text_stats"))
        tool_msg = reqs[1]["json"]["messages"][-1]
        self.assertEqual(tool_msg["role"], "tool")
        self.assertEqual(tool_msg["tool_call_id"], "call_l1")
        stats = json.loads(tool_msg["content"])
        self.assertEqual(stats["words"], 2)
        self.assertEqual(stats["chars"], 11)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_shell_env_isolation_and_tool_errors(self):
        self.server.script([
            tool_call_response("shell", {"command": "env"}, call_id="call_e1"),
            text_response("env-done"),
        ])
        cw = self.start_session(env={"IOT_CLAW_API_KEY": "sk-test-secret-123"}, session="env")
        cw.send("show env")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> env-done", out)
        reqs = self.server.get_requests()
        self.assertEqual(reqs[0]["headers"].get("authorization"), "Bearer sk-test-secret-123")
        env_result = json.loads(reqs[1]["json"]["messages"][-1]["content"])
        self.assertEqual(env_result["exit_code"], 0)
        self.assertNotIn("sk-test-secret-123", env_result["stdout"])
        self.assertNotIn("IOT_CLAW_API_KEY", env_result["stdout"])

        self.server.script([
            tool_call_response("shell", {"command": "exit 3"}, call_id="call_f1"),
            text_response("after-fail"),
        ])
        cw.send("/exit")
        self.assertEqual(cw.wait_and_read()[0], 0)
        cw2 = self.start_session(session="shfail")
        cw2.send("fail command")
        out = cw2.read_prompt(timeout=5)
        self.assertIn("assistant> after-fail", out)
        reqs = self.server.get_requests()
        fail_result = json.loads(reqs[-1]["json"]["messages"][-1]["content"])
        self.assertEqual(fail_result["exit_code"], 3)
        cw2.send("/exit")
        code, _ = cw2.wait_and_read()
        self.assertEqual(code, 0)

    def test_busy_while_tool_running_and_max_iterations(self):
        self.server.script([
            tool_call_response("shell", {"command": "sleep 1; printf tool-done"}, call_id="call_b1"),
            text_response("tool-final"),
        ])
        cw = self.start_session()
        cw.send("first")
        self.server.wait_for_requests(1)
        cw.send("second")
        out = cw.read_prompt(timeout=3)
        self.assertIn("busy: current task is still running", out)
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> tool-final", out)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 2)
        for req in reqs:
            for m in req["json"]["messages"]:
                self.assertNotEqual(m.get("content"), "second")
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        # max_tool_iterations=1: second tool_calls response exceeds limit, staged turn discarded.
        again = tool_call_response("shell", {"command": "printf again"}, call_id="call_m1")
        self.server.script([again, again])
        cw2 = self.start_session(overrides={"max_tool_iterations": 1}, session="maxiter")
        cw2.send("loop")
        out = cw2.read_prompt(timeout=5)
        self.assertIn("error>", out)
        self.assertIn("tool iterations", out)
        self.assertEqual(self.server.request_count() - len(reqs), 2)
        session_file = os.path.join(self.workspace, "sessions", "maxiter.jsonl")
        self.assertEqual(read_jsonl(session_file), [])
        cw2.send("/exit")
        code, _ = cw2.wait_and_read()
        self.assertEqual(code, 0)

    def test_provider_redacts_before_clipping(self):
        self.server.script([{"status": 400, "body": {"error": "x" * 282 + "sk-test-key"}}])
        cw = self.start_session()
        cw.send("hi")
        out = cw.read_prompt()
        self.assertIn("HTTP 400", out)
        self.assertNotIn("sk-t", out)
        self.assertIn("***", out)

    def test_provider_error_redaction(self):
        self.server.script([
            {"status": 500, "body": {"error": "bad key sk-test-key"}},
            text_response("recovered"),
        ])
        cw = self.start_session(session="redact")
        cw.send("hi")
        out = cw.read_prompt(timeout=5)
        self.assertIn("error>", out)
        self.assertIn("HTTP 500", out)
        self.assertNotIn("sk-test-key", out)
        cw.send("next")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> recovered", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_https_tls_ca_verification(self):
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        cert = os.path.join(repo_root, "tests", "tls_cert.pem")
        key = os.path.join(repo_root, "tests", "tls_key.pem")
        https = MockOpenAIServer(tls=True, certfile=cert, keyfile=key).start()
        self.addCleanup(https.stop)
        https.script([text_response("tls-default"), text_response("tls-cfg"), text_response("tls-env")])

        # Without configured CA (config or env), system CA is not loaded by default.
        cw_def = self.start_session(
            session="tlsdef",
            api_base=https.api_base,
        )
        cw_def.send("hi")
        out_def = cw_def.read_prompt(timeout=6)
        self.assertIn("assistant> tls-default", out_def)
        self.assertEqual(https.request_count(), 1)
        cw_def.send("/exit")
        code, _ = cw_def.wait_and_read()
        self.assertEqual(code, 0)

        # Invalid configured CA file must fail closed.
        cw_bad = self.start_session(
            session="tlsbad",
            api_base=https.api_base,
            overrides={"tls_ca_file": os.path.join(self.workspace, "nonexistent-ca.pem")},
        )
        cw_bad.send("hi")
        out_bad = cw_bad.read_prompt(timeout=6)
        self.assertNotIn("assistant> tls-cfg", out_bad)
        self.assertEqual(https.request_count(), 1)
        cw_bad.send("/exit")
        cw_bad.wait_and_read()

        # Explicit tls_ca_file in config verifies and succeeds.
        cw_cfg = self.start_session(
            session="tlscfg",
            api_base=https.api_base,
            overrides={"tls_ca_file": cert},
        )
        cw_cfg.send("hi")
        out_cfg = cw_cfg.read_prompt(timeout=6)
        self.assertIn("assistant> tls-cfg", out_cfg)
        self.assertEqual(https.request_count(), 2)
        cw_cfg.send("/exit")
        code, _ = cw_cfg.wait_and_read()
        self.assertEqual(code, 0)

        # Explicit IOT_CLAW_TLS_CA_FILE env var verifies and succeeds.
        cw = self.start_session(
            session="tlsenv",
            api_base=https.api_base,
            env={"IOT_CLAW_TLS_CA_FILE": cert},
        )
        cw.send("hi")
        out = cw.read_prompt(timeout=6)
        self.assertIn("assistant> tls-env", out)
        self.assertNotIn("unsupported OID", out)
        self.assertNotIn("failed to parse certificate", out)
        self.assertEqual(https.request_count(), 3)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_mqtt_channel_roundtrip(self):
        import socket

        def encode_rem_len(n):
            out = bytearray()
            while True:
                b = n % 128
                n //= 128
                if n > 0:
                    b |= 0x80
                out.append(b)
                if n == 0:
                    break
            return bytes(out)

        def read_exact(sock, n):
            buf = bytearray()
            while len(buf) < n:
                chunk = sock.recv(n - len(buf))
                if not chunk:
                    raise EOFError()
                buf.extend(chunk)
            return bytes(buf)

        def read_packet(sock):
            hdr = read_exact(sock, 1)[0]
            mult = 1
            rem = 0
            while True:
                b = read_exact(sock, 1)[0]
                rem += (b & 0x7F) * mult
                if (b & 0x80) == 0:
                    break
                mult *= 128
            payload = read_exact(sock, rem) if rem > 0 else b""
            return hdr, payload

        def build_publish(topic, data):
            tb = topic.encode("utf-8")
            db = data.encode("utf-8")
            # MQTT 5.0 PUBLISH (QoS 0): topic + property_length(0) + payload
            body = len(tb).to_bytes(2, "big") + tb + bytes([0x00]) + db
            return bytes([0x30]) + encode_rem_len(len(body)) + body

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.listen(1)
        srv.settimeout(6)
        self.addCleanup(srv.close)

        received = []
        ping_count = [0]
        connect_client_id = [""]
        broker_err = []

        def parse_connect_client_id(payload):
            # MQTT 5.0 CONNECT: protocol name, level, flags, keepalive, properties, client id.
            off = 0
            nlen = int.from_bytes(payload[off : off + 2], "big")
            off += 2 + nlen
            off += 1  # protocol level
            off += 1  # connect flags
            off += 2  # keepalive
            prop_len = 0
            mult = 1
            while True:
                b = payload[off]
                off += 1
                prop_len += (b & 0x7F) * mult
                if not (b & 0x80):
                    break
                mult *= 128
            off += prop_len
            cid_len = int.from_bytes(payload[off : off + 2], "big")
            off += 2
            return payload[off : off + cid_len].decode("utf-8")

        def broker_thread():
            try:
                conn, _ = srv.accept()
                conn.settimeout(6)
                with conn:
                    hdr, connect_payload = read_packet(conn)
                    assert (hdr >> 4) == 1  # CONNECT
                    connect_client_id[0] = parse_connect_client_id(connect_payload)
                    # MQTT 5.0 CONNACK with Server Keep Alive (0x13) = 1 second
                    connack_body = bytes([0x00, 0x00, 0x03, 0x13, 0x00, 0x01])
                    conn.sendall(bytes([0x20, len(connack_body)]) + connack_body)

                    hdr, payload = read_packet(conn)
                    assert (hdr >> 4) == 8  # SUBSCRIBE
                    pid = payload[:2]
                    # MQTT 5.0 SUBACK: packet_id + prop_len(0) + reason_code(0)
                    conn.sendall(bytes([0x90, 0x04]) + pid + bytes([0x00, 0x00]))

                    # 1. Plain text prompt -> default resp_topic
                    conn.sendall(build_publish("iot-claw/request", "hello mqtt"))
                    # 2. Receive reply PUBLISHes and verify PINGREQ using server keepalive=1s
                    while True:
                        hdr, payload = read_packet(conn)
                        ptype = hdr >> 4
                        if ptype == 3:  # PUBLISH
                            tlen = int.from_bytes(payload[:2], "big")
                            topic = payload[2 : 2 + tlen].decode("utf-8")
                            qos = (hdr >> 1) & 0x03
                            off = 2 + tlen
                            if qos == 1:
                                pid = payload[off : off + 2]
                                off += 2
                                # MQTT 5.0 PUBACK: packet_id + reason_code(0) + prop_len(0)
                                conn.sendall(bytes([0x40, 0x04]) + pid + bytes([0x00, 0x00]))
                            # Skip MQTT 5.0 PUBLISH properties length (1-byte varint for len < 128)
                            prop_len = payload[off]
                            off += 1 + prop_len
                            msg = payload[off:].decode("utf-8")
                            received.append((topic, msg))
                            if len(received) == 1:
                                conn.sendall(
                                    build_publish(
                                        "iot-claw/request",
                                        json.dumps({"prompt": "json prompt", "reply_topic": "iot-claw/response/custom"}),
                                    )
                                )
                            elif len(received) == 2:
                                conn.sendall(build_publish("iot-claw/request", "/help"))
                            elif len(received) == 3:
                                conn.sendall(build_publish("iot-claw/request", "/skills"))
                            elif len(received) == 4:
                                conn.sendall(build_publish("iot-claw/request", "/tools"))
                            elif len(received) == 5:
                                conn.sendall(build_publish("iot-claw/request", "/clear"))
                            elif len(received) == 6:
                                conn.sendall(build_publish("iot-claw/request", "{hello"))
                            elif len(received) == 7:
                                conn.sendall(build_publish("iot-claw/request", '{"x":1}'))
                        elif ptype == 12:  # PINGREQ
                            ping_count[0] += 1
                            conn.sendall(bytes([0xD0, 0x00]))  # PINGRESP
                        if len(received) >= 8 and ping_count[0] >= 1:
                            break
            except Exception as e:
                broker_err.append(e)

        t = threading.Thread(target=broker_thread, daemon=True)
        t.start()

        self.server.script([
            text_response("mqtt-reply-1"),
            text_response("mqtt-reply-2"),
            text_response("brace-plain"),
            text_response("json-raw"),
        ])
        cw = self.start_session(
            overrides={
                "mqtt": {
                    "enabled": True,
                    "url": f"mqtt://127.0.0.1:{port}",
                    "client_id": "",
                    "req_topic": "iot-claw/request",
                    "resp_topic": "iot-claw/response",
                    "qos": 1,
                    "keepalive": 60,
                    "session": "mqtt-test",
                }
            },
            session="tui-with-mqtt",
            tui_mode=False,
        )
        t.join(timeout=8)
        code, out = cw.terminate()
        self.assertEqual(code, 0)
        self.assertNotIn("you> ", out)
        self.assertEqual(broker_err, [])
        self.assertGreaterEqual(ping_count[0], 1)
        self.assertTrue(connect_client_id[0].startswith("iot-claw-"))
        self.assertGreater(len(connect_client_id[0]), len("iot-claw-"))
        self.assertEqual(received[:2], [("iot-claw/response", "mqtt-reply-1"), ("iot-claw/response/custom", "mqtt-reply-2")])
        self.assertEqual(received[2][0], "iot-claw/response")
        self.assertIn("/help", received[2][1])
        self.assertIn("/stop", received[2][1])
        self.assertIn("/clear", received[2][1])
        self.assertIn("/skills", received[2][1])
        self.assertIn("/tools", received[2][1])
        self.assertNotIn("/exit", received[2][1])
        self.assertEqual(received[3][0], "iot-claw/response")
        self.assertIn("Skills (0): none", received[3][1])
        self.assertEqual(received[4][0], "iot-claw/response")
        self.assertIn("Tools (4):", received[4][1])
        self.assertIn("- shell:", received[4][1])
        self.assertEqual(received[5], ("iot-claw/response", "history cleared"))
        self.assertEqual(received[6], ("iot-claw/response", "brace-plain"))
        self.assertEqual(received[7], ("iot-claw/response", "json-raw"))
        reqs = self.server.get_requests()
        self.assertEqual(reqs[2]["json"]["messages"][-1]["content"], "{hello")
        self.assertEqual(reqs[3]["json"]["messages"][-1]["content"], '{"x":1}')

    def test_wechat_channel_roundtrip(self):
        import hashlib
        wx_sent = []
        wx_headers = []
        wx_sent_event = threading.Event()
        poll_count = [0]

        class WechatHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length > 0 else b"{}"
                body = json.loads(raw.decode("utf-8"))
                if self.path.endswith("/ilink/bot/getupdates"):
                    poll_count[0] += 1
                    if poll_count[0] == 1:
                        resp = {
                            "ret": 0,
                            "errcode": 0,
                            "get_updates_buf": "cursor-v2",
                            "longpolling_timeout_ms": 5000,
                            "msgs": [
                                {
                                    "from_user_id": "wx-user-1",
                                    "context_token": "ctx-tok-abc",
                                    "item_list": [
                                        {"type": 1, "text_item": {"text": "hello wechat"}}
                                    ],
                                }
                            ],
                        }
                    else:
                        time.sleep(0.1)
                        resp = {"ret": 0, "errcode": 0, "get_updates_buf": "cursor-v2", "msgs": []}
                    data = json.dumps(resp).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    wx_headers.append(dict(self.headers))
                    wx_sent.append(body)
                    wx_sent_event.set()
                    data = json.dumps({"ret": 0, "errcode": 0}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), WechatHandler)
        wx_port = wx_srv.server_address[1]
        wx_thread = threading.Thread(target=wx_srv.serve_forever, daemon=True)
        wx_thread.start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        self.server.script([text_response("wechat-reply-ok")])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wechat-test",
                    "account_id": "wx-acct-roundtrip",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-secret-token"},
            session="tui-with-wx",
            tui_mode=False,
        )
        self.assertTrue(wx_sent_event.wait(timeout=6))
        code, out = cw.terminate()
        self.assertEqual(code, 0)
        self.assertNotIn("you> ", out)

        self.assertEqual(len(wx_sent), 1)
        msg = wx_sent[0]["msg"]
        self.assertEqual(msg["to_user_id"], "wx-user-1")
        self.assertEqual(msg["context_token"], "ctx-tok-abc")
        self.assertEqual(msg["message_type"], 2)
        self.assertEqual(msg["item_list"][0]["text_item"]["text"], "wechat-reply-ok")
        hdrs = {k.lower(): v for k, v in wx_headers[0].items()}
        self.assertEqual(hdrs.get("authorization"), "Bearer wx-secret-token")
        self.assertEqual(hdrs.get("ilink-app-id"), "bot")
        self.assertTrue(hdrs.get("x-wechat-uin"))
        # A runtime-only token must not inherit an unverified stored identity.
        acct_hash = hashlib.sha256(b"wx-secret-token").hexdigest()
        stale = hashlib.sha256(b"wx-acct-roundtrip").hexdigest()
        self.assertFalse(os.path.exists(os.path.join(self.workspace, "sessions",
                                                     f"wechat_sync_buf_{stale}.txt")))
        sync_file = os.path.join(self.workspace, "sessions",
                                 f"wechat_sync_buf_{acct_hash}.txt")
        self.assertTrue(os.path.exists(sync_file))
        with open(sync_file, "r", encoding="utf-8") as f:
            self.assertEqual(f.read(), "cursor-v2")
        hist_file = os.path.join(self.workspace, "sessions",
                                 peer_file(network_scope("wechat", "token", "wx-secret-token"), "wechat-test", "wx-user-1"))
        self.assertTrue(os.path.exists(hist_file))
        self.assertEqual(len(read_jsonl(hist_file)), 2)

    def test_wechat_send_retries_on_failure(self):
        sent = []
        attempts = [0]
        done_event = threading.Event()
        poll_count = [0]

        class RetryHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw = self.rfile.read(length) if length > 0 else b"{}"
                body = json.loads(raw.decode("utf-8") or "{}")
                if self.path.endswith("/ilink/bot/getupdates"):
                    poll_count[0] += 1
                    msgs = []
                    if poll_count[0] == 1:
                        msgs = [{
                            "from_user_id": "retry-user",
                            "context_token": "tok-retry",
                            "item_list": [{"type": 1, "text_item": {"text": "hello retry"}}],
                        }]
                    data = json.dumps({"ret": 0, "errcode": 0, "msgs": msgs}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    attempts[0] += 1
                    if attempts[0] == 1:
                        data = b'{"error":"temporary"}'
                        self.send_response(500)
                    else:
                        sent.append(body)
                        data = b'{"ret":0,"errcode":0}'
                        self.send_response(200)
                        done_event.set()
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), RetryHandler)
        wx_port = wx_srv.server_address[1]
        threading.Thread(target=wx_srv.serve_forever, daemon=True).start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        self.server.script([text_response("wechat-retry-ok")])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wechat-retry",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-secret-token"},
            session="ignored-retry",
            tui_mode=False,
        )
        self.assertTrue(done_event.wait(timeout=6))
        self.assertGreaterEqual(attempts[0], 2)
        self.assertEqual(len(sent), 1)
        self.assertEqual(sent[0]["msg"]["to_user_id"], "retry-user")
        self.assertEqual(sent[0]["msg"]["context_token"], "tok-retry")
        self.assertEqual(sent[0]["msg"]["item_list"][0]["text_item"]["text"], "wechat-retry-ok")
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_wechat_idle_commands_do_not_consume_peer_slots_and_peer_lru_evicts(self):
        lock = threading.Lock()
        idle_users = [f"idle-{i}" for i in range(1, 18)]
        task_peers = [f"peer{i}" for i in range(1, 18)] + ["peer1"]
        sent = []
        idle_batch_sent = [False]
        idle_done = threading.Event()
        start_tasks = threading.Event()
        all_tasks_done = threading.Event()
        task_index = [0]
        task_in_flight = [False]

        class PeerLruHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send_json(self, status, obj):
                data = json.dumps(obj).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw = self.rfile.read(length) if length > 0 else b"{}"
                body = json.loads(raw.decode("utf-8") or "{}")
                if self.path.endswith("/ilink/bot/getupdates"):
                    with lock:
                        if not idle_batch_sent[0]:
                            idle_batch_sent[0] = True
                            msgs = [{
                                "from_user_id": u,
                                "context_token": f"tok-{u}",
                                "item_list": [{"type": 1, "text_item": {"text": "/help"}}],
                            } for u in idle_users]
                        elif start_tasks.is_set() and not task_in_flight[0] and task_index[0] < len(task_peers):
                            peer = task_peers[task_index[0]]
                            task_in_flight[0] = True
                            msgs = [{
                                "from_user_id": peer,
                                "context_token": f"tok-{peer}",
                                "item_list": [{"type": 1, "text_item": {"text": f"hi-{peer}"}}],
                            }]
                        else:
                            msgs = []
                    self._send_json(200, {"ret": 0, "errcode": 0, "msgs": msgs})
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    msg = body["msg"]
                    with lock:
                        sent.append(msg)
                        target = msg["to_user_id"]
                        if target.startswith("idle-"):
                            if len([m for m in sent if m["to_user_id"].startswith("idle-")]) == len(idle_users):
                                idle_done.set()
                        else:
                            task_in_flight[0] = False
                            task_index[0] += 1
                            if task_index[0] >= len(task_peers):
                                all_tasks_done.set()
                    self._send_json(200, {"ret": 0, "errcode": 0})
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), PeerLruHandler)
        wx_port = wx_srv.server_address[1]
        threading.Thread(target=wx_srv.serve_forever, daemon=True).start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wechat-lru",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-secret-token"},
            session="ignored-lru",
            tui_mode=False,
        )
        self.assertTrue(idle_done.wait(timeout=6))
        sessions_dir = os.path.join(self.workspace, "sessions")
        files_after_idle = sorted(os.listdir(sessions_dir))
        self.assertEqual(files_after_idle, [])
        start_tasks.set()
        self.assertTrue(all_tasks_done.wait(timeout=15))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

        task_msgs = [m for m in sent if not m["to_user_id"].startswith("idle-")]
        self.assertEqual(len(task_msgs), len(task_peers))
        self.assertTrue(all(m["item_list"][0]["text_item"]["text"] == "ok" for m in task_msgs))
        files_after = sorted(os.listdir(sessions_dir))
        scope = network_scope("wechat", "token", "wx-secret-token")
        for peer in task_peers:
            self.assertIn(peer_file(scope, "wechat-lru", peer), files_after)
        peer1_lines = read_jsonl(os.path.join(sessions_dir, peer_file(scope, "wechat-lru", "peer1")))
        self.assertEqual([m["role"] for m in peer1_lines], ["user", "assistant", "user", "assistant"])

    def test_stop_cancels_active_turn(self):
        # 1. /stop when idle -> "no active task"
        # 2. /stop during slow LLM request -> "stopped", stale reply discarded, next turn succeeds
        # 3. /stop during slow shell tool -> "stopped", stale tool result discarded, next turn succeeds
        self.server.script(
            [
                {"delay": 1.2, **text_response("stale-llm-reply")},
                text_response("fresh-after-llm-stop"),
                tool_call_response("shell", {"command": "sleep 1; printf stale-tool"}, "call_slow"),
                text_response("fresh-after-tool-stop"),
            ]
        )
        cw = self.start_session(session="stoptst")

        cw.send("/stop")
        out = cw.read_prompt()
        self.assertIn("assistant> no active task", out)

        # Cancel during LLM wait
        cw.send("slow llm")
        time.sleep(0.15)
        cw.send("/stop")
        out = cw.read_prompt(timeout=2)
        self.assertIn("assistant> stopped", out)

        cw.send("fresh 1")
        out = cw.read_prompt(timeout=4)
        self.assertIn("assistant> fresh-after-llm-stop", out)
        self.assertNotIn("stale-llm-reply", out)

        # Cancel during shell tool wait
        cw.send("slow tool")
        time.sleep(0.25)
        cw.send("/stop")
        out = cw.read_prompt(timeout=2)
        self.assertIn("assistant> stopped", out)

        cw.send("fresh 2")
        out = cw.read_prompt(timeout=4)
        self.assertIn("assistant> fresh-after-tool-stop", out)

        cw.send("/exit")
        code, tail = cw.wait_and_read()
        self.assertEqual(code, 0)
        self.assertNotIn("stale-llm-reply", tail)

        # Verify cancelled turns were not persisted to JSONL history
        hist_path = os.path.join(self.workspace, "sessions", "stoptst.jsonl")
        with open(hist_path, "r", encoding="utf-8") as f:
            hist = f.read()
        self.assertIn("fresh-after-llm-stop", hist)
        self.assertIn("fresh-after-tool-stop", hist)
        self.assertNotIn("stale-llm-reply", hist)
        self.assertNotIn("slow llm", hist)
        self.assertNotIn("slow tool", hist)

    def test_tui_sse_streaming_and_tool_calls(self):
        self.server.script(
            [
                {
                    "status": 200,
                    "sse_chunks": [
                        'data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_s","type":"function","function":{"name":"text_stats","arguments":"{\\"text\\":"}}]}}]}\n\n',
                        'data: {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\\"one two\\"}"}}]}}]}\n\n',
                        "data: [DONE]\n\n",
                    ],
                },
                {
                    "status": 200,
                    "sse_chunks": [
                        'data: {"choices":[{"delta":{"role":"assistant","content":"Word count: "}}]}\n\n',
                        'data: {"choices":[{"delta":{"content":"2"}}]}\n\n',
                        "data: [DONE]\n\n",
                    ],
                },
            ]
        )
        cw = self.start_session(session="ssetest")
        cw.send("count words")
        out = cw.read_prompt(timeout=6)
        self.assertIn("assistant> Word count: 2\n", out)
        self.assertEqual(self.server.request_count(), 2)
        reqs = self.server.get_requests()
        self.assertTrue(reqs[0]["json"].get("stream") is True)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_daemon_and_tui_mode_selection(self):
        # Default daemon mode with no background channel enabled fails clearly without TUI prompt.
        cw_fail = ClawSession(
            self.workspace,
            self.server.api_base,
            session="daemonfail",
            tui_mode=False,
        )
        self.addCleanup(cw_fail.close)
        code, out = cw_fail.wait_and_read(timeout=3)
        self.assertNotEqual(code, 0)
        self.assertIn("no channel enabled", out)
        self.assertNotIn("you> ", out)

        # TUI mode ignores enabled MQTT/WeChat channels (no connection attempt made).
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(0.5)
        self.addCleanup(listener.close)
        broker_port = listener.getsockname()[1]

        self.server.script([text_response("tui-only")])
        cw_tui = self.start_session(
            overrides={
                "mqtt": {
                    "enabled": True,
                    "url": f"mqtt://127.0.0.1:{broker_port}",
                    "session": "should-not-start",
                },
                "wechat": {
                    "enabled": True,
                    "base_url": "http://127.0.0.1:1",
                    "session": "should-not-start",
                },
            },
            session="tui-only-session",
            tui_mode=True,
        )
        cw_tui.send("hi")
        out = cw_tui.read_prompt(timeout=5)
        self.assertIn("assistant> tui-only", out)
        accepted = False
        try:
            conn, _ = listener.accept()
            conn.close()
            accepted = True
        except socket.timeout:
            pass
        self.assertFalse(accepted)
        cw_tui.send("/exit")
        code, _ = cw_tui.wait_and_read()
        self.assertEqual(code, 0)

    def test_sse_truncated_stream_and_content_length_keepalive(self):
        self.server.script([
            {
                "status": 200,
                "sse_chunks": ['data: {"choices":[{"delta":{"content":"partial"}}]}\n\n'],
                "sse_truncate": True,
            },
            text_response("recovered"),
        ])
        cw = self.start_session(session="ssetrunc")
        cw.send("hi")
        out = cw.read_prompt(timeout=5)
        self.assertIn("error>", out)
        session_file = os.path.join(self.workspace, "sessions", "ssetrunc.jsonl")
        self.assertEqual(read_jsonl(session_file), [])
        cw.send("next")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> recovered", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        raw_sse = (
            'data: {"choices":[{"delta":{"content":"cl"}}]}\n\n'
            'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n'
            "data: [DONE]\n\n"
        )
        self.server.script([
            {"status": 200, "sse_raw": raw_sse, "sse_raw_hold": 2.0},
        ])
        cw2 = self.start_session(
            overrides={"request_timeout_sec": 1},
            session="sseraw",
        )
        start = time.monotonic()
        cw2.send("hi")
        out = cw2.read_prompt(timeout=3)
        elapsed = time.monotonic() - start
        self.assertIn("assistant> cl", out)
        self.assertLess(elapsed, 1.2)
        cw2.send("/exit")
        code, _ = cw2.wait_and_read()
        self.assertEqual(code, 0)

    def test_tui_exit_ignores_buffered_input(self):
        cw = ClawSession(self.workspace, self.server.api_base, session="flood", tui_mode=True)
        self.addCleanup(cw.close)
        cw.read_prompt(timeout=3)
        payload = b"/exit\n" + (b"x" * 1000 + b"\n") * 300

        def feed():
            try:
                cw.proc.stdin.write(payload)
                cw.proc.stdin.flush()
            except (BrokenPipeError, OSError):
                pass

        writer = threading.Thread(target=feed)
        writer.start()
        code, _ = cw.wait_and_read(timeout=5)
        writer.join(timeout=2)
        self.assertFalse(writer.is_alive())
        self.assertEqual(code, 0)
        self.assertEqual(self.server.request_count(), 0)

    def test_tool_call_count_limit_and_synchronous_failures(self):
        too_many = [
            {
                "id": f"c{i}",
                "type": "function",
                "function": {"name": "shell", "arguments": '{"command":"printf x"}'},
            }
            for i in range(17)
        ]
        self.server.script([
            {
                "status": 200,
                "body": {"choices": [{"message": {
                    "role": "assistant", "content": None, "tool_calls": too_many,
                }}]},
            },
            text_response("after-cap"),
        ])
        cw = self.start_session(session="toolcap")
        cw.send("hi")
        out = cw.read_prompt(timeout=5)
        self.assertIn("error>", out)
        self.assertIn("too many tool calls", out)
        self.assertEqual(self.server.request_count(), 1)
        session_file = os.path.join(self.workspace, "sessions", "toolcap.jsonl")
        self.assertEqual(read_jsonl(session_file), [])
        cw.send("next")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> after-cap", out)

        unknown = [
            {
                "id": f"u{i}",
                "type": "function",
                "function": {"name": "missing_tool", "arguments": "{}"},
            }
            for i in range(8)
        ]
        before = self.server.request_count()
        self.server.script([
            {
                "status": 200,
                "body": {"choices": [{"message": {
                    "role": "assistant", "content": None, "tool_calls": unknown,
                }}]},
            },
            text_response("after-unknowns"),
        ])
        cw.send("many unknown")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> after-unknowns", out)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), before + 2)
        tool_msgs = reqs[-1]["json"]["messages"][-8:]
        self.assertTrue(all(m.get("role") == "tool" for m in tool_msgs))
        self.assertTrue(all("error" in m.get("content", "") for m in tool_msgs))
        self.assertEqual([m["tool_call_id"] for m in tool_msgs], [f"u{i}" for i in range(8)])
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_tool_call_arguments_size_limit(self):
        huge_args = json.dumps({"command": "x" * (300 * 1024)})
        self.server.script([
            tool_call_response("shell", huge_args, call_id="call_huge"),
            text_response("after-huge"),
        ])
        cw = self.start_session(session="toolhuge")
        cw.send("huge")
        out = cw.read_prompt(timeout=5)
        self.assertIn("error>", out)
        self.assertIn("tool call arguments too large", out)
        self.assertEqual(self.server.request_count(), 1)
        session_file = os.path.join(self.workspace, "sessions", "toolhuge.jsonl")
        self.assertEqual(read_jsonl(session_file), [])
        cw.send("normal")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> after-huge", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_wechat_peer_reply_binding_and_history_isolation(self):
        wx_sent = []
        wx_cond = threading.Condition()
        wx_poll = [0]
        b1_allowed = threading.Event()
        b1_sent = [False]
        b2_allowed = threading.Event()
        b2_sent = [False]

        class PeerHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
                if self.path.endswith("/ilink/bot/getupdates"):
                    wx_poll[0] += 1
                    msgs = []
                    if wx_poll[0] == 1:
                        msgs = [{
                            "from_user_id": "userA",
                            "context_token": "tok-A",
                            "item_list": [{"type": 1, "text_item": {"text": "hello-A"}}],
                        }]
                    elif b1_allowed.is_set() and not b1_sent[0]:
                        b1_sent[0] = True
                        msgs = [{
                            "from_user_id": "userB",
                            "context_token": "tok-B",
                            "item_list": [{"type": 1, "text_item": {"text": "hello-B"}}],
                        }]
                    elif b2_allowed.is_set() and not b2_sent[0]:
                        b2_sent[0] = True
                        msgs = [{
                            "from_user_id": "userB",
                            "context_token": "tok-B",
                            "item_list": [{"type": 1, "text_item": {"text": "hello-B2"}}],
                        }]
                    else:
                        time.sleep(0.05)
                    data = json.dumps({"ret": 0, "errcode": 0, "msgs": msgs}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    with wx_cond:
                        wx_sent.append(body["msg"])
                        wx_cond.notify_all()
                    data = b'{"ret":0,"errcode":0}'
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), PeerHandler)
        wx_port = wx_srv.server_address[1]
        wx_thread = threading.Thread(target=wx_srv.serve_forever, daemon=True)
        wx_thread.start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        def wait_for_sent(pred, timeout=5.0):
            deadline = time.monotonic() + timeout
            with wx_cond:
                while True:
                    for m in wx_sent:
                        if pred(m):
                            return m
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise AssertionError(f"timeout waiting sendmessage; sent={wx_sent}")
                    wx_cond.wait(remaining)

        def text_of(m):
            return m["item_list"][0]["text_item"]["text"]

        gate = threading.Event()
        self.server.script([
            {"status": 200, "gate": gate, "gate_timeout": 5,
             "body": text_response("answer-A")["body"]},
            text_response("answer-B"),
        ])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wechat-peers",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-secret-token"},
            session="ignored",
            tui_mode=False,
        )
        self.server.wait_for_requests(1)
        b1_allowed.set()
        busy = wait_for_sent(lambda m: "busy" in text_of(m))
        self.assertEqual(busy["to_user_id"], "userB")
        self.assertEqual(busy["context_token"], "tok-B")
        self.assertEqual(self.server.request_count(), 1)
        gate.set()
        answer_a = wait_for_sent(lambda m: text_of(m) == "answer-A")
        self.assertEqual(answer_a["to_user_id"], "userA")
        self.assertEqual(answer_a["context_token"], "tok-A")

        b2_allowed.set()
        answer_b = wait_for_sent(lambda m: text_of(m) == "answer-B")
        self.assertEqual(answer_b["to_user_id"], "userB")
        self.assertEqual(answer_b["context_token"], "tok-B")
        self.assertEqual(self.server.request_count(), 2)

        sessions_dir = os.path.join(self.workspace, "sessions")
        hist_a = read_jsonl(os.path.join(sessions_dir, peer_file(network_scope("wechat", "token", "wx-secret-token"), "wechat-peers", "userA")))
        hist_b = read_jsonl(os.path.join(sessions_dir, peer_file(network_scope("wechat", "token", "wx-secret-token"), "wechat-peers", "userB")))
        text_a = json.dumps(hist_a)
        text_b = json.dumps(hist_b)
        self.assertIn("hello-A", text_a)
        self.assertIn("answer-A", text_a)
        self.assertNotIn("hello-B2", text_a)
        self.assertIn("hello-B2", text_b)
        self.assertIn("answer-B", text_b)
        self.assertNotIn("hello-A", text_b)
        self.assertNotIn("busy", text_b)
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_mqtt_busy_reply_topic_binding(self):
        def encode_rem_len(n):
            out = bytearray()
            while True:
                b = n % 128
                n //= 128
                if n:
                    b |= 0x80
                out.append(b)
                if not n:
                    break
            return bytes(out)

        def read_packet(conn):
            hdr = conn.recv(1)
            if not hdr:
                return None, b""
            mult = 1
            length = 0
            while True:
                b = conn.recv(1)
                if not b:
                    return hdr[0], b""
                length += (b[0] & 0x7F) * mult
                if not (b[0] & 0x80):
                    break
                mult *= 128
            data = b""
            while len(data) < length:
                chunk = conn.recv(length - len(data))
                if not chunk:
                    break
                data += chunk
            return hdr[0], data

        def build_publish(topic, data):
            tb = topic.encode("utf-8")
            db = data.encode("utf-8")
            body = len(tb).to_bytes(2, "big") + tb + bytes([0x00]) + db
            return bytes([0x30]) + encode_rem_len(len(body)) + body

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.listen(1)
        srv.settimeout(6)
        self.addCleanup(srv.close)

        received = []
        busy_event = threading.Event()
        done_event = threading.Event()
        broker_err = []

        def broker_thread():
            try:
                conn, _ = srv.accept()
                conn.settimeout(6)
                with conn:
                    read_packet(conn)
                    connack_body = bytes([0x00, 0x00, 0x00])
                    conn.sendall(bytes([0x20, len(connack_body)]) + connack_body)
                    hdr, payload = read_packet(conn)
                    assert (hdr >> 4) == 8
                    pid = payload[:2]
                    conn.sendall(bytes([0x90, 0x04]) + pid + bytes([0x00, 0x00]))
                    conn.sendall(build_publish(
                        "iot-claw/request",
                        json.dumps({"prompt": "secret-A", "reply_topic": "iot-claw/response/A"}),
                    ))
                    conn.sendall(build_publish(
                        "iot-claw/request",
                        json.dumps({"prompt": "secret-B", "reply_topic": "iot-claw/response/B"}),
                    ))
                    while True:
                        hdr, payload = read_packet(conn)
                        if hdr is None:
                            break
                        if (hdr >> 4) != 3:
                            continue
                        tlen = int.from_bytes(payload[:2], "big")
                        topic = payload[2:2 + tlen].decode("utf-8")
                        off = 2 + tlen
                        prop_len = payload[off]
                        off += 1 + prop_len
                        msg = payload[off:].decode("utf-8")
                        received.append((topic, msg))
                        if len(received) == 1:
                            busy_event.set()
                        elif len(received) >= 2:
                            done_event.set()
                            break
            except Exception as exc:
                broker_err.append(exc)

        t = threading.Thread(target=broker_thread, daemon=True)
        t.start()

        gate = threading.Event()
        self.server.script([
            {"status": 200, "gate": gate, "gate_timeout": 5,
             "body": text_response("answer-A")["body"]},
        ])
        cw = self.start_session(
            overrides={
                "mqtt": {
                    "enabled": True,
                    "url": f"mqtt://127.0.0.1:{port}",
                    "req_topic": "iot-claw/request",
                    "resp_topic": "iot-claw/response",
                    "qos": 0,
                    "keepalive": 60,
                    "session": "mqtt-peers",
                }
            },
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(busy_event.wait(timeout=5))
        self.server.wait_for_requests(1)
        self.assertEqual(self.server.request_count(), 1)
        gate.set()
        self.assertTrue(done_event.wait(timeout=5))
        t.join(timeout=2)
        self.assertEqual(broker_err, [])
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

        self.assertEqual(len(received), 2)
        by_topic = {topic: msg for topic, msg in received}
        self.assertEqual(by_topic.get("iot-claw/response/B"), "busy: current task is still running")
        self.assertEqual(by_topic.get("iot-claw/response/A"), "answer-A")
        sessions_dir = os.path.join(self.workspace, "sessions")
        hist = read_jsonl(os.path.join(sessions_dir, peer_file(classic_scope(port), "mqtt-peers", "iot-claw/response/A")))
        text = json.dumps(hist)
        self.assertIn("secret-A", text)
        self.assertIn("answer-A", text)
        self.assertNotIn("secret-B", text)

    def test_mqtt_connack_timeout_recovers(self):
        import socket

        def encode_rem_len(n):
            out = bytearray()
            while True:
                b = n % 128
                n //= 128
                if n > 0:
                    b |= 0x80
                out.append(b)
                if n == 0:
                    break
            return bytes(out)

        def read_exact(sock, n):
            buf = bytearray()
            while len(buf) < n:
                chunk = sock.recv(n - len(buf))
                if not chunk:
                    raise EOFError()
                buf.extend(chunk)
            return bytes(buf)

        def read_packet(sock):
            hdr = read_exact(sock, 1)[0]
            mult = 1
            rem = 0
            while True:
                b = read_exact(sock, 1)[0]
                rem += (b & 0x7F) * mult
                if (b & 0x80) == 0:
                    break
                mult *= 128
            payload = read_exact(sock, rem) if rem > 0 else b""
            return hdr, payload

        def build_publish(topic, data):
            tb = topic.encode("utf-8")
            db = data.encode("utf-8")
            body = len(tb).to_bytes(2, "big") + tb + bytes([0x00]) + db
            return bytes([0x30]) + encode_rem_len(len(body)) + body

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.listen(2)
        srv.settimeout(8)
        self.addCleanup(srv.close)

        received = []
        done_event = threading.Event()
        broker_err = []

        def broker_thread():
            try:
                # 1st connection: accept TCP and read CONNECT, but never send CONNACK.
                c1, _ = srv.accept()
                c1.settimeout(5)
                try:
                    hdr, _ = read_packet(c1)
                    assert (hdr >> 4) == 1
                    # Wait until client times out and reconnects on c2.
                    c2, _ = srv.accept()
                finally:
                    c1.close()

                c2.settimeout(5)
                with c2:
                    hdr, _ = read_packet(c2)
                    assert (hdr >> 4) == 1
                    connack = bytes([0x00, 0x00, 0x00])
                    c2.sendall(bytes([0x20, len(connack)]) + connack)
                    hdr, payload = read_packet(c2)
                    assert (hdr >> 4) == 8
                    c2.sendall(bytes([0x90, 0x04]) + payload[:2] + bytes([0x00, 0x00]))
                    c2.sendall(build_publish("iot-claw/request", "after-timeout"))
                    while True:
                        hdr, payload = read_packet(c2)
                        if (hdr >> 4) == 3:
                            tlen = int.from_bytes(payload[:2], "big")
                            topic = payload[2 : 2 + tlen].decode("utf-8")
                            off = 2 + tlen
                            prop_len = payload[off]
                            msg = payload[off + 1 + prop_len :].decode("utf-8")
                            received.append((topic, msg))
                            done_event.set()
                            break
            except Exception as e:
                broker_err.append(e)

        t = threading.Thread(target=broker_thread, daemon=True)
        t.start()
        self.server.script([text_response("reconnected-ok")])
        cw = self.start_session(
            overrides={
                "mqtt": {
                    "enabled": True,
                    "url": f"mqtt://127.0.0.1:{port}",
                    "req_topic": "iot-claw/request",
                    "resp_topic": "iot-claw/response",
                    "qos": 0,
                    "keepalive": 2,
                    "session": "mqtt-connack",
                }
            },
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(done_event.wait(timeout=8))
        t.join(timeout=2)
        code, _ = cw.terminate()
        self.assertEqual(code, 0)
        self.assertEqual(broker_err, [])
        self.assertEqual(received, [("iot-claw/response", "reconnected-ok")])

    def test_mqtt_cron_reply_targets_peer_topic(self):
        def encode_rem_len(n):
            out = bytearray()
            while True:
                b = n % 128
                n //= 128
                if n:
                    b |= 0x80
                out.append(b)
                if not n:
                    break
            return bytes(out)

        def read_packet(conn):
            hdr = conn.recv(1)
            if not hdr:
                return None, b""
            mult = 1
            length = 0
            while True:
                b = conn.recv(1)
                if not b:
                    return hdr[0], b""
                length += (b[0] & 0x7F) * mult
                if not (b[0] & 0x80):
                    break
                mult *= 128
            data = b""
            while len(data) < length:
                chunk = conn.recv(length - len(data))
                if not chunk:
                    break
                data += chunk
            return hdr[0], data

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.listen(1)
        srv.settimeout(6)
        self.addCleanup(srv.close)

        received = []
        got_reply = threading.Event()
        connected = threading.Event()
        allow_connack = threading.Event()
        broker_err = []

        def broker_thread():
            try:
                conn, _ = srv.accept()
                conn.settimeout(6)
                with conn:
                    read_packet(conn)
                    connected.set()
                    self.assertTrue(allow_connack.wait(timeout=5))
                    conn.sendall(bytes([0x20, 0x03, 0x00, 0x00, 0x00]))
                    hdr, payload = read_packet(conn)
                    assert (hdr >> 4) == 8
                    pid = payload[:2]
                    conn.sendall(bytes([0x90, 0x04]) + pid + bytes([0x00, 0x00]))
                    while True:
                        hdr, payload = read_packet(conn)
                        if hdr is None:
                            break
                        if (hdr >> 4) != 3:
                            continue
                        tlen = int.from_bytes(payload[:2], "big")
                        topic = payload[2 : 2 + tlen].decode("utf-8")
                        off = 2 + tlen
                        prop_len = payload[off]
                        off += 1 + prop_len
                        msg = payload[off:].decode("utf-8")
                        received.append((topic, msg))
                        got_reply.set()
                        break
            except Exception as exc:
                broker_err.append(exc)

        t = threading.Thread(target=broker_thread, daemon=True)
        t.start()

        cron_dir = os.path.join(self.workspace, "cron")
        os.makedirs(cron_dir, exist_ok=True)
        with open(os.path.join(cron_dir, "jobs.json"), "w", encoding="utf-8") as f:
            json.dump([
                {"id": "tui", "channel": "tui", "prompt": "tui reminder", "next_run": 1},
                {"id": "old", "channel": classic_scope(port + 1), "prompt": "foreign",
                 "peer": "topic/cron-target", "next_run": 1},
                {"id": "legacy", "channel": "mqtt", "prompt": "legacy", "next_run": 1}, {
                "id": "job_1",
                "name": "mqtt_cron",
                "prompt": "cron mqtt prompt",
                "channel": classic_scope(port),
                "peer": "iot-claw/response/cron-target",
                "every_sec": 0,
                "next_run": 1,
            }], f)

        self.server.script([text_response("cron-mqtt-answer")])
        cw = self.start_session(
            overrides={
                "mqtt": {
                    "enabled": True,
                    "url": f"mqtt://127.0.0.1:{port}",
                    "req_topic": "iot-claw/request",
                    "resp_topic": "iot-claw/response",
                    "qos": 0,
                    "keepalive": 60,
                    "session": "mqtt-cron",
                }
            },
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(connected.wait(timeout=3))
        time.sleep(1.4)  # At least one scheduler tick without a CONNACK.
        self.assertEqual(self.server.request_count(), 0)
        with open(os.path.join(cron_dir, "jobs.json")) as f:
            self.assertEqual({j["id"] for j in json.load(f)}, {"old", "legacy", "job_1", "tui"})
        allow_connack.set()
        self.assertTrue(got_reply.wait(timeout=8))
        with open(os.path.join(cron_dir, "jobs.json")) as f:
            self.assertEqual({j["id"] for j in json.load(f)}, {"old", "legacy", "tui"})
        t.join(timeout=2)
        self.assertEqual(broker_err, [])
        self.assertGreaterEqual(len(received), 1)
        self.assertEqual(received[0][0], "iot-claw/response/cron-target")
        self.assertEqual(received[0][1], "cron-mqtt-answer")
        reqs = self.server.get_requests()
        self.assertGreaterEqual(len(reqs), 1)
        self.assertEqual(reqs[0]["json"]["messages"][-1]["content"], "cron mqtt prompt")
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_wechat_rejects_overlong_user_and_token(self):
        wx_sent = []
        wx_sent_event = threading.Event()
        poll_count = [0]

        class WechatHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length > 0 else b"{}"
                body = json.loads(raw.decode("utf-8"))
                if self.path.endswith("/ilink/bot/getupdates"):
                    poll_count[0] += 1
                    if poll_count[0] == 1:
                        resp = {
                            "ret": 0,
                            "errcode": 0,
                            "get_updates_buf": "c1",
                            "msgs": [
                                {
                                    "from_user_id": "u" * 260,
                                    "context_token": "tok-ok",
                                    "item_list": [{"type": 1, "text_item": {"text": "bad user"}}],
                                },
                                {
                                    "from_user_id": "valid-user",
                                    "context_token": "t" * 520,
                                    "item_list": [{"type": 1, "text_item": {"text": "bad token"}}],
                                },
                                {
                                    "from_user_id": "good-user",
                                    "context_token": "good-token",
                                    "item_list": [{"type": 1, "text_item": {"text": "good msg"}}],
                                },
                            ],
                        }
                    else:
                        time.sleep(0.1)
                        resp = {"ret": 0, "errcode": 0, "get_updates_buf": "c1", "msgs": []}
                    data = json.dumps(resp).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    wx_sent.append(body)
                    wx_sent_event.set()
                    data = json.dumps({"ret": 0, "errcode": 0}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), WechatHandler)
        wx_port = wx_srv.server_address[1]
        wx_thread = threading.Thread(target=wx_srv.serve_forever, daemon=True)
        wx_thread.start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        self.server.script([text_response("only-good-reply")])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wx-overlong",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-tok"},
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(wx_sent_event.wait(timeout=6))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)
        self.assertEqual(self.server.request_count(), 1)
        self.assertEqual(len(wx_sent), 1)
        self.assertEqual(wx_sent[0]["msg"]["to_user_id"], "good-user")
        self.assertEqual(wx_sent[0]["msg"]["item_list"][0]["text_item"]["text"], "only-good-reply")

    def test_wechat_cross_peer_stop_cannot_cancel_other_peer(self):
        wx_sent = []
        sent_lock = threading.Lock()
        done_event = threading.Event()
        poll_count = [0]

        class WechatCrossStopHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
                if self.path.endswith("/ilink/bot/getupdates"):
                    poll_count[0] += 1
                    if poll_count[0] == 1:
                        # Peer A starts a slow task; Peer B immediately tries /stop in the same batch.
                        resp = {
                            "ret": 0,
                            "errcode": 0,
                            "get_updates_buf": "c1",
                            "msgs": [
                                {
                                    "from_user_id": "peerA",
                                    "context_token": "tokA",
                                    "item_list": [{"type": 1, "text_item": {"text": "slow task"}}],
                                },
                                {
                                    "from_user_id": "peerB",
                                    "context_token": "tokB",
                                    "item_list": [{"type": 1, "text_item": {"text": "/stop"}}],
                                },
                            ],
                        }
                    else:
                        time.sleep(0.1)
                        resp = {"ret": 0, "errcode": 0, "get_updates_buf": "c1", "msgs": []}
                    data = json.dumps(resp).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    with sent_lock:
                        wx_sent.append(body["msg"])
                        if len(wx_sent) >= 2:
                            done_event.set()
                    data = json.dumps({"ret": 0, "errcode": 0}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), WechatCrossStopHandler)
        wx_port = wx_srv.server_address[1]
        threading.Thread(target=wx_srv.serve_forever, daemon=True).start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        self.server.script([{"delay": 0.4, **text_response("peerA-finished")}])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wx-xstop",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-tok"},
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(done_event.wait(timeout=6))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

        by_user = {m["to_user_id"]: m["item_list"][0]["text_item"]["text"] for m in wx_sent}
        self.assertIn("busy", by_user.get("peerB", ""))
        self.assertEqual(by_user.get("peerA"), "peerA-finished")

    def test_wechat_login_qr_flow(self):
        poll_count = [0]
        seen = {"post_auth": None, "get_auth": None, "qr_query": None}

        class WechatLoginHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send_json(self, obj):
                data = json.dumps(obj).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                _ = self.rfile.read(length)
                if self.path == "/ilink/bot/get_bot_qrcode?bot_type=3":
                    seen["post_auth"] = self.headers.get("Authorization")
                    self._send_json({
                        "qrcode": "qr+token/1",
                        "qrcode_img_content": "https://weixin.qq.com/qr/mock123",
                    })
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_GET(self):
                if self.path.startswith("/ilink/bot/get_qrcode_status?"):
                    seen["get_auth"] = self.headers.get("Authorization")
                    seen["qr_query"] = self.path
                    poll_count[0] += 1
                    if poll_count[0] == 1:
                        self._send_json({"status": "wait"})
                    elif poll_count[0] == 2:
                        self._send_json({"status": "scaned"})
                    else:
                        self._send_json({
                            "status": "confirmed",
                            "bot_token": "wx-fresh-bot-token",
                            "baseurl": "https://ilinkai.weixin.qq.com",
                            "ilink_bot_id": "bot-42",
                            "ilink_user_id": "user-99",
                        })
                else:
                    self.send_response(404)
                    self.end_headers()

        srv = ThreadingHTTPServer(("127.0.0.1", 0), WechatLoginHandler)
        port = srv.server_address[1]
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.shutdown)
        self.addCleanup(srv.server_close)

        cfg_path = os.path.join(self.workspace, "wx-login.json")
        with open(cfg_path, "w", encoding="utf-8") as f:
            json.dump({
                "model": "keep-model",
                "wechat": {
                    "enabled": False,
                    "base_url": f"http://127.0.0.1:{port}",
                    "session": "wx-keep",
                },
            }, f)

        # Must work without IOT_CLAW_API_KEY set.
        env = {k: v for k, v in os.environ.items() if k != "IOT_CLAW_API_KEY"}
        res = subprocess.run(
            [CLAW_BIN, "wechat_login", "-c", cfg_path],
            capture_output=True,
            text=True,
            env=env,
            timeout=10,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIsNone(seen["post_auth"])
        self.assertIsNone(seen["get_auth"])
        self.assertIn("qrcode=qr%2Btoken%2F1", seen["qr_query"])
        self.assertIn("https://weixin.qq.com/qr/mock123", res.stdout)
        self.assertIn("QR code scanned", res.stdout)
        self.assertIn("wx-fresh-bot-token", res.stdout)
        self.assertIn("IOT_CLAW_WECHAT_TOKEN='wx-fresh-bot-token'", res.stdout)
        self.assertIn("bot-42", res.stdout)
        self.assertIn(f"Saved wechat.token and wechat.base_url to {cfg_path}", res.stdout)
        with open(cfg_path, "r", encoding="utf-8") as f:
            saved = json.load(f)
        self.assertEqual(saved["model"], "keep-model")
        self.assertEqual(saved["wechat"]["enabled"], False)
        self.assertEqual(saved["wechat"]["session"], "wx-keep")
        self.assertEqual(saved["wechat"]["token"], "wx-fresh-bot-token")
        self.assertEqual(saved["wechat"]["base_url"], "https://ilinkai.weixin.qq.com")
        self.assertEqual(saved["wechat"]["account_id"], "bot-42")

    def test_llm_history_compaction_and_prefix_stability(self):
        # max_history_messages = 8:
        # Turns 1..4 fill 8 messages -> Turn 5 triggers 1 compaction LLM call (summarizing turns 1..3),
        # leaving [summary_u, summary_a, turn4_u, turn4_a] (4 msgs).
        # Turn 6 appends without compaction and shares the EXACT same prefix as Turn 5 (KV-cache friendly).
        self.server.script([
            text_response("r1"),
            text_response("r2"),
            text_response("r3"),
            text_response("r4"),
            text_response("Key fact: user lives in Chengdu."),  # compaction summary for turns 1..3
            text_response("r5"),
            text_response("r6"),
        ])
        cw = self.start_session(overrides={"max_history_messages": 8}, session="compact-llm")
        for i in range(1, 7):
            cw.send(f"q{i}")
            out = cw.read_prompt()
            self.assertIn(f"assistant> r{i}", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 7)
        # reqs[4] is the compaction request (no tools, summarizes q1..q3)
        compact_req = reqs[4]["json"]
        self.assertNotIn("tools", compact_req)
        self.assertIn("q1", compact_req["messages"][1]["content"])
        self.assertIn("r3", compact_req["messages"][1]["content"])
        self.assertNotIn("q4", compact_req["messages"][1]["content"])

        # reqs[5] (turn 5) and reqs[6] (turn 6) must share the exact same compacted prefix:
        # [system, summary_u, summary_a, q4, r4]
        m5 = reqs[5]["json"]["messages"]
        m6 = reqs[6]["json"]["messages"]
        self.assertEqual(len(m5), 6)  # system + 2 summary + q4/r4 + q5
        self.assertEqual(len(m6), 8)  # system + 2 summary + q4/r4 + q5/r5 + q6
        self.assertIn("Key fact: user lives in Chengdu.", m5[1]["content"])
        self.assertEqual(m5[:5], m6[:5])

    def test_manual_compact_command(self):
        self.server.script([
            text_response("r1"),
            text_response("r2"),
            text_response("Manual summary: user asked q1 and q2."),
            text_response("r3"),
        ])
        cw = self.start_session(session="manual-compact")
        # On empty history -> nothing to compact (no LLM call)
        cw.send("/compact")
        out = cw.read_prompt()
        self.assertIn("assistant> nothing to compact", out)
        self.assertEqual(self.server.request_count(), 0)

        cw.send("q1")
        self.assertIn("assistant> r1", cw.read_prompt())
        cw.send("q2")
        self.assertIn("assistant> r2", cw.read_prompt())

        cw.send("/compact")
        out = cw.read_prompt()
        self.assertIn("assistant> history compacted", out)

        cw.send("q3")
        self.assertIn("assistant> r3", cw.read_prompt())
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 4)
        # reqs[3] (turn 3) should see [system, summary_u, summary_a, q3]
        m3 = reqs[3]["json"]["messages"]
        self.assertEqual(len(m3), 4)
        self.assertIn("Manual summary: user asked q1 and q2.", m3[1]["content"])
        self.assertEqual(m3[3]["content"], "q3")

    def test_workspace_prompt_files_and_memory_reload(self):
        with open(os.path.join(self.workspace, "AGENT.md"), "w", encoding="utf-8") as f:
            f.write("You are CustomDeviceBot from AGENT.md.\n")
        with open(os.path.join(self.workspace, "SOUL.md"), "w", encoding="utf-8") as f:
            f.write("Stay calm and concise.\n")
        with open(os.path.join(self.workspace, "USER.md"), "w", encoding="utf-8") as f:
            f.write("User prefers Chinese.\n")
        mem_dir = os.path.join(self.workspace, "memory")
        os.makedirs(mem_dir, exist_ok=True)
        mem_path = os.path.join(mem_dir, "MEMORY.md")
        with open(mem_path, "w", encoding="utf-8") as f:
            f.write("Device lives in Chengdu.\n")

        self.server.script([text_response("ack1"), text_response("ack2"), text_response("ack3")])
        cw = self.start_session(session="promptfiles")
        cw.send("hello")
        out = cw.read_prompt()
        self.assertIn("assistant> ack1", out)

        # Update memory/MEMORY.md while running; next turn must reload it.
        with open(mem_path, "w", encoding="utf-8") as f:
            f.write("Device lives in Chengdu.\nWiFi SSID is LabNet.\n")
        cw.send("again")
        out = cw.read_prompt()
        self.assertIn("assistant> ack2", out)

        # Exceed 2 KiB cap; latest lines must be retained and old prefix trimmed.
        with open(mem_path, "w", encoding="utf-8") as f:
            f.write("OLD_PREFIX_SHOULD_BE_DROPPED\n" + ("padding-line-0123456789\n" * 120) + "LATEST_MEMORY_KEEP\n")
        cw.send("third")
        out = cw.read_prompt()
        self.assertIn("assistant> ack3", out)

        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 3)
        sys1 = reqs[0]["json"]["messages"][0]
        self.assertEqual(sys1["role"], "system")
        c1 = sys1["content"]
        self.assertIn("CustomDeviceBot from AGENT.md", c1)
        self.assertIn("## SOUL.md\n\nStay calm and concise.", c1)
        self.assertIn("## USER.md\n\nUser prefers Chinese.", c1)
        self.assertIn("# Memory\n\nDevice lives in Chengdu.", c1)
        self.assertLess(c1.index("AGENT.md"), c1.index("## SOUL.md"))
        self.assertLess(c1.index("## SOUL.md"), c1.index("## USER.md"))
        self.assertLess(c1.index("## USER.md"), c1.index("# Memory"))
        self.assertNotIn("WiFi SSID is LabNet", c1)

        sys2 = reqs[1]["json"]["messages"][0]
        self.assertIn("WiFi SSID is LabNet.", sys2["content"])

        sys3 = reqs[2]["json"]["messages"][0]
        c3 = sys3["content"]
        self.assertIn("LATEST_MEMORY_KEEP", c3)
        self.assertNotIn("OLD_PREFIX_SHOULD_BE_DROPPED", c3)
        mem_section = c3.split("# Memory\n\n", 1)[1]
        self.assertLessEqual(len(mem_section.encode("utf-8")), 2048)

    def test_fifo_system_prompt_does_not_block(self):
        fifo_path = os.path.join(self.workspace, "prompt.fifo")
        os.mkfifo(fifo_path)
        self.server.script([text_response("fifo-prompt-ok")])
        cw = self.start_session(
            overrides={"system_prompt_path": fifo_path},
            session="fifoprompt",
        )
        cw.send("hello")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> fifo-prompt-ok", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_wechat_typing_indicator(self):
        lock = threading.Lock()
        getconfig_calls = []
        typing_events = []
        sent_replies = []
        all_done = threading.Event()
        turn_idx = [0]
        reply_ready = threading.Event()

        class WechatTypingHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send_json(self, obj):
                data = json.dumps(obj).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
                if self.path.endswith("/ilink/bot/getupdates"):
                    with lock:
                        idx = turn_idx[0]
                        if idx == 0:
                            turn_idx[0] = 1
                            msgs = [{
                                "from_user_id": "u-typing",
                                "context_token": "ctx-1",
                                "item_list": [{"type": 1, "text_item": {"text": "first"}}],
                            }]
                        elif idx == 1 and reply_ready.is_set():
                            turn_idx[0] = 2
                            msgs = [{
                                "from_user_id": "u-typing",
                                "context_token": "ctx-2",
                                "item_list": [{"type": 1, "text_item": {"text": "second"}}],
                            }]
                        else:
                            msgs = []
                    if not msgs:
                        time.sleep(0.05)
                    self._send_json({"ret": 0, "errcode": 0, "get_updates_buf": "c1", "msgs": msgs})
                elif self.path.endswith("/ilink/bot/getconfig"):
                    with lock:
                        getconfig_calls.append(body)
                    self._send_json({"ret": 0, "typing_ticket": "tkt-abc"})
                elif self.path.endswith("/ilink/bot/sendtyping"):
                    with lock:
                        typing_events.append((body.get("ilink_user_id"), body.get("typing_ticket"), body.get("status")))
                        # Separate HTTP connections can arrive in either order.
                        if len(sent_replies) >= 2 and sum(e[2] == 2 for e in typing_events) >= 2:
                            all_done.set()
                    self._send_json({"ret": 0})
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    with lock:
                        sent_replies.append(body["msg"]["item_list"][0]["text_item"]["text"])
                        if len(sent_replies) == 1:
                            reply_ready.set()
                        elif sum(e[2] == 2 for e in typing_events) >= 2:
                            all_done.set()
                    self._send_json({"ret": 0, "errcode": 0})
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), WechatTypingHandler)
        wx_port = wx_srv.server_address[1]
        threading.Thread(target=wx_srv.serve_forever, daemon=True).start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        self.server.script([
            {"delay": 0.2, **text_response("ans-1")},
            {"delay": 0.2, **text_response("ans-2")},
        ])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wx-typing",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-tok"},
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(all_done.wait(timeout=8))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

        # Ticket fetched once via getconfig, then reused from cache for turn 2.
        self.assertEqual(len(getconfig_calls), 1)
        self.assertEqual(getconfig_calls[0]["ilink_user_id"], "u-typing")
        self.assertEqual(sent_replies, ["ans-1", "ans-2"])
        statuses = [e[2] for e in typing_events]
        self.assertIn(1, statuses)
        self.assertGreaterEqual(statuses.count(2), 2)
        self.assertTrue(all(e[0] == "u-typing" and e[1] == "tkt-abc" for e in typing_events))

    def test_wecom_channel_roundtrip(self):
        import base64
        import hashlib
        import struct

        subscribe_seen = []
        respond_frames = []
        server_err = []
        all_done = threading.Event()

        def ws_recv_exact(conn, n):
            buf = b""
            while len(buf) < n:
                chunk = conn.recv(n - len(buf))
                if not chunk:
                    raise EOFError("ws closed")
                buf += chunk
            return buf

        def ws_read_text(conn):
            hdr = ws_recv_exact(conn, 2)
            masked = (hdr[1] & 0x80) != 0
            plen = hdr[1] & 0x7F
            if plen == 126:
                plen = struct.unpack("!H", ws_recv_exact(conn, 2))[0]
            elif plen == 127:
                plen = struct.unpack("!Q", ws_recv_exact(conn, 8))[0]
            mask = ws_recv_exact(conn, 4) if masked else b""
            data = bytearray(ws_recv_exact(conn, plen))
            if masked:
                for i in range(plen):
                    data[i] ^= mask[i % 4]
            return data.decode("utf-8")

        def ws_send_text(conn, obj):
            raw = json.dumps(obj).encode("utf-8")
            hdr = bytearray([0x81])
            if len(raw) < 126:
                hdr.append(len(raw))
            elif len(raw) < 65536:
                hdr.append(126)
                hdr.extend(struct.pack("!H", len(raw)))
            else:
                hdr.append(127)
                hdr.extend(struct.pack("!Q", len(raw)))
            conn.sendall(bytes(hdr) + raw)

        lsock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        lsock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        lsock.bind(("127.0.0.1", 0))
        lsock.listen(4)
        ws_port = lsock.getsockname()[1]
        self.addCleanup(lsock.close)

        def ws_server():
            try:
                lsock.settimeout(8)
                conn, _ = lsock.accept()
                with conn:
                    conn.settimeout(8)
                    req_hdr = b""
                    while b"\r\n\r\n" not in req_hdr:
                        req_hdr += conn.recv(4096)
                    key = ""
                    for line in req_hdr.decode("utf-8", errors="ignore").split("\r\n"):
                        if line.lower().startswith("sec-websocket-key:"):
                            key = line.split(":", 1)[1].strip()
                    accept = base64.b64encode(
                        hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
                    ).decode()
                    conn.sendall(
                        f"HTTP/1.1 101 Switching Protocols\r\n"
                        f"Upgrade: websocket\r\n"
                        f"Connection: Upgrade\r\n"
                        f"Sec-WebSocket-Accept: {accept}\r\n\r\n".encode()
                    )

                    # 1. Receive aibot_subscribe and send ACK
                    sub = json.loads(ws_read_text(conn))
                    subscribe_seen.append(sub)
                    ws_send_text(conn, {
                        "headers": {"req_id": sub["headers"]["req_id"]},
                        "errcode": 0,
                        "errmsg": "ok",
                    })

                    # 2. Send text callback + duplicate msgid
                    msg1 = {
                        "cmd": "aibot_msg_callback",
                        "headers": {"req_id": "req-1"},
                        "body": {
                            "msgid": "mid-1",
                            "aibotid": "bot-wecom",
                            "chatid": "chat-A",
                            "chattype": "single",
                            "from": {"userid": "alice"},
                            "msgtype": "text",
                            "text": {"content": "hello wecom"},
                        },
                    }
                    ws_send_text(conn, msg1)
                    ws_send_text(conn, msg1)  # duplicate msgid must be ignored

                    # Wait for finish=True on req-1
                    while True:
                        frame = json.loads(ws_read_text(conn))
                        respond_frames.append(frame)
                        ws_send_text(conn, {
                            "headers": {"req_id": frame["headers"]["req_id"]},
                            "errcode": 0,
                            "errmsg": "ok",
                        })
                        if (frame.get("cmd") == "aibot_respond_msg" and
                                frame["headers"]["req_id"] == "req-1" and
                                frame["body"]["stream"]["finish"]):
                            break

                    # 3. Send /help immediate command
                    ws_send_text(conn, {
                        "cmd": "aibot_msg_callback",
                        "headers": {"req_id": "req-help"},
                        "body": {
                            "msgid": "mid-help",
                            "aibotid": "bot-wecom",
                            "from": {"userid": "alice"},
                            "msgtype": "text",
                            "text": {"content": "/help"},
                        },
                    })
                    help_frame = json.loads(ws_read_text(conn))
                    respond_frames.append(help_frame)
                    ws_send_text(conn, {
                        "headers": {"req_id": help_frame["headers"]["req_id"]},
                        "errcode": 0,
                        "errmsg": "ok",
                    })

                    # 4. Send voice message from another peer
                    ws_send_text(conn, {
                        "cmd": "aibot_msg_callback",
                        "headers": {"req_id": "req-voice"},
                        "body": {
                            "msgid": "mid-voice",
                            "aibotid": "bot-wecom",
                            "from": {"userid": "bob"},
                            "msgtype": "voice",
                            "voice": {"content": "voice prompt"},
                        },
                    })
                    while True:
                        frame = json.loads(ws_read_text(conn))
                        respond_frames.append(frame)
                        ws_send_text(conn, {
                            "headers": {"req_id": frame["headers"]["req_id"]},
                            "errcode": 0,
                            "errmsg": "ok",
                        })
                        if (frame.get("cmd") == "aibot_respond_msg" and
                                frame["headers"]["req_id"] == "req-voice" and
                                frame["body"]["stream"]["finish"]):
                            break

                    # 5. Multi-round turn (preamble + tool_call + final reply):
                    #    intermediate preamble must stay finish=False so WeCom
                    #    keeps the typing/streaming indicator alive across rounds.
                    ws_send_text(conn, {
                        "cmd": "aibot_msg_callback",
                        "headers": {"req_id": "req-multi"},
                        "body": {
                            "msgid": "mid-multi",
                            "aibotid": "bot-wecom",
                            "from": {"userid": "alice"},
                            "msgtype": "text",
                            "text": {"content": "check date"},
                        },
                    })
                    while True:
                        frame = json.loads(ws_read_text(conn))
                        respond_frames.append(frame)
                        ws_send_text(conn, {
                            "headers": {"req_id": frame["headers"]["req_id"]},
                            "errcode": 0,
                            "errmsg": "ok",
                        })
                        if (frame.get("cmd") == "aibot_respond_msg" and
                                frame["headers"]["req_id"] == "req-multi" and
                                frame["body"]["stream"]["finish"]):
                            break
                    all_done.set()
            except Exception as e:
                server_err.append(e)
                all_done.set()

        t = threading.Thread(target=ws_server, daemon=True)
        t.start()

        self.server.script([
            {
                "status": 200,
                "sse_chunks": [
                    'data: {"choices":[{"delta":{"role":"assistant","content":"Hello "}}]}\n\n',
                    'data: {"choices":[{"delta":{"content":"WeCom!"}}]}\n\n',
                    "data: [DONE]\n\n",
                ],
            },
            {
                "status": 200,
                "sse_chunks": [
                    'data: {"choices":[{"delta":{"role":"assistant","content":"Voice "}}]}\n\n',
                    'data: {"choices":[{"delta":{"content":"OK"}}]}\n\n',
                    "data: [DONE]\n\n",
                ],
            },
            {
                "status": 200,
                "sse_chunks": [
                    'data: {"choices":[{"delta":{"role":"assistant","content":"Checking..."}}]}\n\n',
                    'data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_m1","type":"function","function":{"name":"shell","arguments":"{\\"cmd\\":\\"echo ok\\"}"}}]}}]}\n\n',
                    "data: [DONE]\n\n",
                ],
            },
            {
                "status": 200,
                "sse_chunks": [
                    'data: {"choices":[{"delta":{"role":"assistant","content":"All done."}}]}\n\n',
                    "data: [DONE]\n\n",
                ],
            },
        ])
        cw = self.start_session(
            overrides={
                "wecom": {
                    "enabled": True,
                    "url": f"ws://127.0.0.1:{ws_port}",
                    "bot_id": "bot-wecom",
                    "session": "wecom-test",
                }
            },
            env={"IOT_CLAW_WECOM_SECRET": "sec-wecom-123"},
            session="ignored",
            tui_mode=False,
        )
        self.assertTrue(all_done.wait(timeout=8))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)
        self.assertEqual(server_err, [])

        self.assertEqual(len(subscribe_seen), 1)
        self.assertEqual(subscribe_seen[0]["cmd"], "aibot_subscribe")
        self.assertEqual(subscribe_seen[0]["body"]["bot_id"], "bot-wecom")
        self.assertEqual(subscribe_seen[0]["body"]["secret"], "sec-wecom-123")

        # req-1 must have an opening frame (finish=False) and final frame (finish=True, "Hello WeCom!")
        r1_frames = [f for f in respond_frames if f["headers"]["req_id"] == "req-1"]
        self.assertGreaterEqual(len(r1_frames), 2)
        self.assertFalse(r1_frames[0]["body"]["stream"]["finish"])
        self.assertTrue(r1_frames[-1]["body"]["stream"]["finish"])
        self.assertEqual(r1_frames[-1]["body"]["stream"]["content"], "Hello WeCom!")

        # /help immediate reply
        rh_frames = [f for f in respond_frames if f["headers"]["req_id"] == "req-help"]
        self.assertEqual(len(rh_frames), 1)
        self.assertTrue(rh_frames[0]["body"]["stream"]["finish"])
        self.assertIn("/help", rh_frames[0]["body"]["stream"]["content"])

        # Voice reply
        rv_frames = [f for f in respond_frames if f["headers"]["req_id"] == "req-voice"]
        self.assertTrue(rv_frames[-1]["body"]["stream"]["finish"])
        self.assertEqual(rv_frames[-1]["body"]["stream"]["content"], "Voice OK")

        # Multi-round tool call reply: preamble flushed with finish=False, single finish=True at end
        rm_frames = [f for f in respond_frames if f["headers"]["req_id"] == "req-multi"]
        self.assertGreaterEqual(len(rm_frames), 3)
        self.assertTrue(all(not f["body"]["stream"]["finish"] for f in rm_frames[:-1]))
        self.assertTrue(any(
            not f["body"]["stream"]["finish"] and f["body"]["stream"].get("content") == "Checking..."
            for f in rm_frames[:-1]
        ))
        self.assertTrue(rm_frames[-1]["body"]["stream"]["finish"])
        self.assertEqual(rm_frames[-1]["body"]["stream"]["content"], "Checking...\n\nAll done.")

        # Duplicate msgid was ignored: 4 LLM calls total (hello + voice + 2 rounds for multi)
        self.assertEqual(len(self.server.get_requests()), 4)

    def test_provider_retry_and_cancel_during_retry_backoff(self):
        self.server.script([
            {"status": 503, "body": {"error": {"message": "temporary unavailable"}}},
            text_response("Recovered after retry"),
            {"status": 503, "body": {"error": {"message": "temporary unavailable 2"}}},
        ])
        cw = self.start_session()

        # 1) 503 -> retry_timer fires -> 200 succeeds cleanly (regression for MG_TIMER_ONCE UAF/double-free)
        cw.send("trigger retry")
        out = cw.read_prompt(timeout=8)
        self.assertIn("Recovered after retry", out)
        self.assertEqual(len(self.server.get_requests()), 2)

        # 2) 503 -> /stop during 500ms retry backoff -> no retry fires and no turn_cb_ctx leak
        cw.send("cancel during backoff")
        deadline = time.time() + 5.0
        while len(self.server.get_requests()) < 3 and time.time() < deadline:
            time.sleep(0.02)
        self.assertEqual(len(self.server.get_requests()), 3)
        time.sleep(0.08)
        cw.send("/stop")
        out2 = cw.read_prompt(timeout=5)
        self.assertIn("stopped", out2)
        time.sleep(0.7)
        self.assertEqual(len(self.server.get_requests()), 3)

        cw.send("/exit")
        code, _ = cw.wait_and_read(timeout=5)
        self.assertEqual(code, 0)

    def test_env_api_key_and_gateway_token_override_and_reload(self):
        import urllib.error
        import urllib.request

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="envgw",
            tui_mode=False,
            overrides={
                "api_key": "config-key",
                "gateway": {
                    "enabled": True,
                    "listen": f"127.0.0.1:{gw_port}",
                    "auth_token": "config-gw-token",
                },
            },
            env={
                "IOT_CLAW_API_KEY": "env-key",
                "IOT_CLAW_GATEWAY_TOKEN": "env-gw-token",
            },
        )
        self.addCleanup(cw.close)
        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None, headers=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            hdrs = {"Content-Type": "application/json"}
            if headers:
                hdrs.update(headers)
            req = urllib.request.Request(base + path, data=data, headers=hdrs, method=method)
            try:
                with urllib.request.urlopen(req, timeout=5) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        st, _ = http_req("POST", "/reload", headers={"Authorization": "Bearer config-gw-token"})
        self.assertEqual(st, 401)
        st, _ = http_req("POST", "/reload", headers={"Authorization": "Bearer env-gw-token"})
        self.assertEqual(st, 200)

        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_ping",
            "payload": {},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp.get("status"), "ok")
        reqs = self.server.get_requests()
        self.assertGreaterEqual(len(reqs), 1)
        self.assertEqual(reqs[-1]["headers"].get("authorization"), "Bearer env-key")

        # Reload again and verify the environment key/token still win over config values.
        st, _ = http_req("POST", "/reload", headers={"Authorization": "Bearer env-gw-token"})
        self.assertEqual(st, 200)
        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_ping",
            "payload": {},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp.get("status"), "ok")
        reqs = self.server.get_requests()
        self.assertEqual(reqs[-1]["headers"].get("authorization"), "Bearer env-key")

        # Persisting model config must not write the environment-provided key to disk.
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {"model": "mock-model-2"},
        })
        self.assertEqual(st, 200)
        with open(cw._cfg_path, "r", encoding="utf-8") as f:
            saved = json.load(f)
        self.assertEqual(saved.get("api_key"), "config-key")
        self.assertEqual(saved["model_list"][0]["api_key"], "config-key")
        self.assertNotIn("env-key", json.dumps(saved))
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "model_ping",
            "payload": {},
        })
        self.assertEqual(st, 200)
        reqs = self.server.get_requests()
        self.assertEqual(reqs[-1]["headers"].get("authorization"), "Bearer env-key")
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_cron_duplicate_json_keys_force_current_scope(self):
        dup_args = json.dumps({
            "action": "add",
            "prompt": "scoped cron",
            "at_sec": 3600,
            "channel": "victim",
            "peer": "alice",
        })
        # Inject duplicate attacker-controlled keys that would be returned first by cJSON.
        dup_args = dup_args[:-1] + ',"channel":"victim2","peer":"bob"}'
        self.server.script([
            tool_call_response("cron", dup_args, call_id="call_dup"),
            text_response("cron-ok"),
        ])
        cw = self.start_session(session="crondup")
        cw.send("schedule")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> cron-ok", out)
        cron_file = os.path.join(self.workspace, "cron", "jobs.json")
        with open(cron_file, "r", encoding="utf-8") as f:
            data = json.load(f)
        job = next(j for j in data if j.get("prompt") == "scoped cron")
        self.assertEqual(job.get("channel"), "tui")
        self.assertNotIn("peer", job)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_cron_malformed_json_preserves_tool_call_id(self):
        self.server.script([
            tool_call_response("cron", "{not-valid-json", call_id="call_bad"),
            text_response("cron-err-handled"),
        ])
        cw = self.start_session(session="cronbad")
        cw.send("schedule broken")
        out = cw.read_prompt(timeout=5)
        self.assertIn("assistant> cron-err-handled", out)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 2)
        tool_msgs = [m for m in reqs[1]["json"]["messages"] if m.get("role") == "tool"]
        self.assertEqual(len(tool_msgs), 1)
        self.assertEqual(tool_msgs[0]["tool_call_id"], "call_bad")
        self.assertIn("invalid tool arguments JSON", tool_msgs[0]["content"])
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_cron_scheduler_missing_channel_blocked_and_valid_jobs(self):
        cron_dir = os.path.join(self.workspace, "cron")
        os.makedirs(cron_dir, exist_ok=True)
        now = int(time.time())
        jobs = [
            None,
            {"id": "bad", "prompt": "no channel", "next_run": now - 1},
            {"id": "overflow", "channel": "tui", "prompt": "wrong", "next_run": 1e100},
            {"id": "short", "channel": "tui", "prompt": "wrong", "next_run": now, "every_sec": 1},
            {"id": "job_1", "name": "missing", "prompt": "missing prompt",
             "channel": "missing", "every_sec": 0, "next_run": now - 5},
            {"id": "job_2", "name": "blocked", "prompt": "blocked prompt",
             "channel": "tui", "every_sec": 0, "next_run": now - 5},
            {"id": "job_3", "name": "valid", "prompt": "valid prompt",
             "channel": "tui", "every_sec": 0, "next_run": now - 5},
        ]
        with open(os.path.join(cron_dir, "jobs.json"), "w", encoding="utf-8") as f:
            json.dump(jobs, f)
        self.server.script([text_response("cron-ran")])
        cw = self.start_session(
            overrides={"security": {"prompt_guard": ["blocked prompt"]}},
            session="cronrun",
        )
        cw.read_until("cron-ran", timeout=6)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 1)
        self.assertEqual(reqs[0]["json"]["messages"][-1]["content"], "valid prompt")
        deadline = time.time() + 2.0
        data = None
        while time.time() < deadline:
            try:
                with open(os.path.join(cron_dir, "jobs.json"), "r", encoding="utf-8") as f:
                    data = json.load(f)
                if data == []:
                    break
            except Exception:
                pass
            time.sleep(0.05)
        self.assertEqual(data, [])
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_wechat_cron_peer_mismatch_does_not_reuse_previous_context(self):
        sent = []
        cond = threading.Condition()
        poll_count = [0]

        class CronPeerHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send_json(self, obj):
                data = json.dumps(obj).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
                if self.path.endswith("/ilink/bot/getupdates"):
                    poll_count[0] += 1
                    msgs = []
                    if poll_count[0] == 1:
                        msgs = [{
                            "from_user_id": "userA",
                            "context_token": "tok-A",
                            "item_list": [{"type": 1, "text_item": {"text": "hello A"}}],
                        }]
                    else:
                        time.sleep(0.05)
                    self._send_json({"ret": 0, "errcode": 0, "msgs": msgs})
                elif self.path.endswith("/ilink/bot/sendmessage"):
                    with cond:
                        sent.append(body["msg"])
                        cond.notify_all()
                    self._send_json({"ret": 0, "errcode": 0})
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), CronPeerHandler)
        wx_port = wx_srv.server_address[1]
        threading.Thread(target=wx_srv.serve_forever, daemon=True).start()
        self.addCleanup(wx_srv.shutdown)
        self.addCleanup(wx_srv.server_close)

        cron_dir = os.path.join(self.workspace, "cron")
        os.makedirs(cron_dir, exist_ok=True)
        with open(os.path.join(cron_dir, "jobs.json"), "w", encoding="utf-8") as f:
            json.dump([
                {"id": "old", "channel": network_scope("wechat", "account", "old-account"),
                 "prompt": "foreign", "peer": "userB", "next_run": 1}, {
                "id": "job_1",
                "name": "proactive",
                "prompt": "cron for B",
                "channel": network_scope("wechat", "token", "wx-secret-token"),
                "peer": "userB",
                "every_sec": 0,
                "next_run": int(time.time()) + 3,
            }], f)

        self.server.script([text_response("answer-A"), text_response("cron-B")])
        cw = self.start_session(
            overrides={
                "wechat": {
                    "enabled": True,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 5,
                    "session": "wechat-cron",
                }
            },
            env={"IOT_CLAW_WECHAT_TOKEN": "wx-secret-token"},
            session="ignored-cron",
            tui_mode=False,
        )

        def wait_sent(pred, timeout=5.0):
            deadline = time.monotonic() + timeout
            with cond:
                while True:
                    if any(pred(m) for m in sent):
                        return
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise AssertionError(f"timeout waiting sendmessage; sent={sent}")
                    cond.wait(remaining)

        wait_sent(lambda m: m["item_list"][0]["text_item"]["text"] == "answer-A")
        self.server.wait_for_requests(2, timeout=7)
        reqs = self.server.get_requests()
        self.assertEqual(reqs[1]["json"]["messages"][-1]["content"], "cron for B")
        time.sleep(0.3)
        with cond:
            self.assertFalse(any(m["item_list"][0]["text_item"]["text"] == "cron-B" for m in sent))
            self.assertTrue(all(m["to_user_id"] == "userA" for m in sent))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_gateway_mqtt_connect_verifies_ip_literal_certificate_identity(self):
        import urllib.error
        import urllib.request

        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        cert = os.path.join(repo_root, "tests", "tls_cert.pem")
        key = os.path.join(repo_root, "tests", "tls_key.pem")

        class TlsBroker:
            def __init__(self, host):
                self.host = host
                self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                self.sock.bind((host, 0))
                self.port = self.sock.getsockname()[1]
                self.sock.listen(1)
                self.sock.settimeout(6)
                self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                self.ctx.load_cert_chain(certfile=cert, keyfile=key)
                self.sent_connack = False
                self.errors = []
                self.thread = threading.Thread(target=self.run, daemon=True)

            def run(self):
                try:
                    raw, _ = self.sock.accept()
                    raw.settimeout(5)
                    with self.ctx.wrap_socket(raw, server_side=True) as conn:
                        conn.settimeout(2)
                        data = conn.recv(4096)
                        if data:
                            conn.sendall(bytes([0x20, 0x03, 0x00, 0x00, 0x00]))
                            self.sent_connack = True
                            try:
                                conn.recv(4096)
                            except Exception:
                                pass
                except Exception as exc:
                    self.errors.append(exc)

            def start(self):
                self.thread.start()
                return self

            def close(self):
                try:
                    self.sock.close()
                except Exception:
                    pass
                self.thread.join(timeout=2)

        good = TlsBroker("127.0.0.1").start()
        bad = TlsBroker("127.0.0.2").start()
        self.addCleanup(good.close)
        self.addCleanup(bad.close)

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gwtls",
            tui_mode=False,
            overrides={"gateway": {"enabled": True, "listen": f"127.0.0.1:{gw_port}"}},
        )
        self.addCleanup(cw.close)
        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            req = urllib.request.Request(
                base + path, data=data, headers={"Content-Type": "application/json"}, method=method
            )
            try:
                with urllib.request.urlopen(req, timeout=8) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {
                "broker": f"mqtts://127.0.0.1:{good.port}",
                "agent_id": "DEV-TLS1",
                "tls_ca": cert,
            },
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "connected"})
        self.assertTrue(good.sent_connack)

        # Same certificate has IP SAN 127.0.0.1 only; connecting to 127.0.0.2 must fail.
        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {
                "broker": f"mqtts://127.0.0.2:{bad.port}",
                "agent_id": "DEV-TLS2",
                "tls_ca": cert,
            },
        })
        self.assertEqual(st, 502)
        self.assertFalse(bad.sent_connack)
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_cli_help(self):
        res = subprocess.run([CLAW_BIN, "-h"], capture_output=True, text=True, timeout=5)
        self.assertEqual(res.returncode, 0)
        for flag in ("-c", "-w", "tui", "wechat_login", "-v"):
            self.assertIn(flag, res.stdout + res.stderr)
        self.assertNotIn("-s ", res.stdout + res.stderr)

    def test_gateway_unnamed_model_config_targets_first_slot(self):
        import urllib.request

        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        cw = self.start_session(tui_mode=False, env={"IOT_CLAW_API_KEY": ""}, overrides={
            "gateway": {"enabled": True, "listen": f"127.0.0.1:{port}"},
            "model_list": [
                {"model_name": "first", "model": "old", "enabled": False,
                 "api_base": self.server.api_base, "api_key": "test-first"},
                {"model_name": "second", "model": "live", "enabled": True,
                 "api_base": self.server.api_base, "api_key": "test-second"},
            ],
        })
        cw.read_until(b"channels=0")
        url = f"http://127.0.0.1:{port}/api/hermit/command"
        with urllib.request.urlopen(url, data=b'{"action":"model_config","payload":{"model":"new"}}',
                                    timeout=3) as resp:
            self.assertEqual(json.load(resp), {"status": "updated"})
        with urllib.request.urlopen(url, data=b'{"action":"model_list"}', timeout=3) as resp:
            result = json.load(resp)
        with urllib.request.urlopen(url, data=b'{"action":"model_status"}', timeout=3) as resp:
            status = json.load(resp)
        self.assertEqual((status["model_name"], status["model"]), ("first", "new"))
        self.assertEqual(result["active_model"], "second")
        self.assertEqual([m["model"] for m in result["models"]], ["new", "live"])
        with open(cw._cfg_path, encoding="utf-8") as f:
            self.assertEqual([m["model"] for m in json.load(f)["model_list"]], ["new", "live"])

    def test_gateway_health_ready_reload_and_commands(self):
        import urllib.error
        import urllib.request

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        self.server.script([
            text_response("pong"),
            {"status": 401, "body": {"error": {"message": "bad key"}}},
        ])

        # Debug output can fill an unread pipe before the keep-alive shutdown check.
        log = tempfile.TemporaryFile()
        self.addCleanup(log.close)
        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gwtest",
            stderr=log,
            tui_mode=False,
            overrides={
                "gateway": {
                    "enabled": True,
                    "listen": f"127.0.0.1:{gw_port}",
                    "auth_token": "gw-secret-token",
                },
            },
        )
        self.addCleanup(cw.close)

        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None, headers=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            hdrs = {"Content-Type": "application/json"}
            if headers:
                hdrs.update(headers)
            req = urllib.request.Request(base + path, data=data, headers=hdrs, method=method)
            try:
                with urllib.request.urlopen(req, timeout=5) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        # Wait for gateway listener to come up
        deadline = time.time() + 5.0
        status = 0
        resp = None
        while time.time() < deadline:
            try:
                status, resp = http_req("GET", "/health")
                break
            except Exception:
                time.sleep(0.05)
        self.assertEqual(status, 200)
        self.assertEqual(resp, {"status": "ok"})

        # /ready -> 503 because no channel is enabled yet (only gateway)
        status, resp = http_req("GET", "/ready")
        self.assertEqual(status, 503)
        self.assertEqual(resp["status"], "not ready")
        self.assertTrue(resp["checks"]["model"])
        self.assertEqual(resp["checks"]["channels"], {})

        # Warning verbosity must suppress informational messages, unlike info.
        for level in ("warn", "info"):
            status, resp = http_req("POST", "/api/hermit/command", {
                "action": "log_level_switch",
                "payload": {"level": level, "reason": "probe-" + level},
            })
            self.assertEqual(status, 200)
            self.assertEqual(resp, {"status": "switched", "to": level})

        # log_level_switch valid & invalid
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "log_level_switch",
            "payload": {"level": "debug", "duration_seconds": 1, "reason": "test"},
        })
        self.assertEqual(status, 200)
        self.assertEqual(resp, {"status": "switched", "to": "debug"})

        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "log_level_switch",
            "payload": {"level": "invalid"},
        })
        self.assertEqual(status, 400)

        # Reject fractional duration_seconds and control characters in log reason
        status, _ = http_req("POST", "/api/hermit/command", {
            "action": "log_level_switch",
            "payload": {"level": "info", "duration_seconds": 0.5},
        })
        self.assertEqual(status, 400)
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "log_level_switch",
            "payload": {"level": "info", "reason": "ok\nFAKE LOG LINE"},
        })
        self.assertEqual(status, 400)

        # Reject oversized Content-Length before buffering body
        big_sock = socket.create_connection(("127.0.0.1", gw_port), timeout=5)
        with big_sock:
            big_sock.sendall(
                b"POST /api/hermit/command HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\n"
                b"Content-Type: application/json\r\n"
                b"Content-Length: 300000\r\n"
                b"Connection: close\r\n\r\n"
            )
            big_resp = big_sock.recv(1024)
        self.assertIn(b"413", big_resp)

        # model_status
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_status",
        })
        self.assertEqual(status, 200)
        self.assertTrue(resp["has_api_key"])
        self.assertTrue(resp["enabled"])
        self.assertEqual(resp["provider"], "openai")
        self.assertNotEqual(resp["api_key"], "sk-test-secret-123456")

        status, _ = http_req("POST", "/api/hermit/command", {
            "action": "model_status",
            "payload": "bad",
        })
        self.assertEqual(status, 400)

        # model_config rejects invalid api_base and unsupported provider
        status, _ = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {"api_base": "http://"},
        })
        self.assertEqual(status, 400)
        status, _ = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {"provider": "unsupported"},
        })
        self.assertEqual(status, 400)

        # model_config update & persist
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {
                "model_name": "deepseek-chat",
                "model": "deepseek/deepseek-chat",
                "api_base": self.server.api_base,
                "api_key": "sk-new-secret-987654",
                "provider": "openai",
                "enabled": True,
            },
        })
        self.assertEqual(status, 200)
        self.assertEqual(resp, {"status": "updated"})

        # Updating by provider model ID must preserve original model_name
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {
                "model_name": "deepseek/deepseek-chat",
                "api_key": "sk-123456",
            },
        })
        self.assertEqual(status, 200)
        # 9-char key must be fully masked as "***"
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_status",
            "payload": {"model_name": "deepseek-chat"},
        })
        self.assertEqual(status, 200)
        self.assertEqual(resp["model_name"], "deepseek-chat")
        self.assertEqual(resp["api_key"], "***")

        # Restore longer key and verify masking
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {
                "model_name": "deepseek-chat",
                "api_key": "sk-new-secret-987654",
            },
        })
        self.assertEqual(status, 200)

        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_status",
            "payload": {"model_name": "deepseek-chat"},
        })
        self.assertEqual(status, 200)
        self.assertEqual(resp["model"], "deepseek/deepseek-chat")
        self.assertEqual(resp["api_key"], "***7654")
        with open(cw._cfg_path, "r", encoding="utf-8") as f:
            saved_cfg = json.load(f)
        self.assertIn("model_list", saved_cfg)

        # model_list returns all configured models with masked keys and active marker.
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_list",
        })
        self.assertEqual(status, 200)
        self.assertGreaterEqual(resp["count"], 2)
        self.assertEqual(len(resp["models"]), resp["count"])
        self.assertEqual(sum(1 for m in resp["models"] if m.get("active")), 1)
        listed = {m["model_name"]: m for m in resp["models"]}
        self.assertIn("deepseek-chat", listed)
        self.assertEqual(listed["deepseek-chat"]["api_key"], "***7654")
        self.assertEqual(listed["deepseek-chat"]["provider"], "openai")
        self.assertNotIn("sk-new-secret-987654", json.dumps(resp))
        self.assertTrue(any(m["model_name"] == resp["active_model"] for m in resp["models"]))
        status, _ = http_req("POST", "/api/hermit/command", {
            "action": "model_list",
            "payload": "bad",
        })
        self.assertEqual(status, 400)

        # Changing api_base without an explicit api_key must not reuse the stored credential.
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_config",
            "payload": {"model_name": "deepseek-chat", "api_base": "http://127.0.0.1:1/v1"},
        })
        self.assertEqual(status, 400)
        self.assertIn("api_key", resp.get("error", ""))
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_ping",
            "payload": {"api_base": "http://127.0.0.1:1/v1", "model": "deepseek/deepseek-chat"},
        })
        self.assertEqual(status, 400)
        self.assertIn("api_key", resp.get("error", ""))

        # model_ping with Connection: close closes socket cleanly after response
        ping_body = json.dumps({
            "action": "model_ping",
            "payload": {
                "api_base": self.server.api_base,
                "api_key": "sk-ping-secret-key",
                "model": "deepseek/deepseek-chat",
            },
        }).encode("utf-8")
        p_sock = socket.create_connection(("127.0.0.1", gw_port), timeout=5)
        with p_sock:
            p_sock.sendall(
                b"POST /api/hermit/command HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\n"
                b"Content-Type: application/json\r\n"
                + f"Content-Length: {len(ping_body)}\r\n".encode("ascii")
                + b"Connection: close\r\n\r\n"
                + ping_body
            )
            chunks = []
            while True:
                chunk = p_sock.recv(4096)
                if not chunk:
                    break
                chunks.append(chunk)
        p_raw = b"".join(chunks).decode("utf-8")
        self.assertIn("200 OK", p_raw)
        self.assertIn('"status":"ok"', p_raw)

        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_ping",
            "payload": {
                "api_base": self.server.api_base,
                "api_key": "sk-ping-secret-key",
                "model": "deepseek/deepseek-chat",
            },
        })
        self.assertEqual(status, 200)
        self.assertEqual(resp["status"], "failed")
        self.assertNotIn("sk-ping-secret-key", resp.get("error", ""))

        # /reload requires Bearer token when auth_token is configured
        status, _ = http_req("POST", "/reload")
        self.assertEqual(status, 401)
        status, resp = http_req("POST", "/reload", headers={"Authorization": "Bearer gw-secret-token"})
        self.assertEqual(status, 200)
        self.assertEqual(resp, {"status": "reloaded"})

        with open(cw._cfg_path, encoding="utf-8") as f:
            initial = json.load(f)
        initial["security"] = {"tools_user_allow": ["read_file", "shell"]}
        with open(cw._cfg_path, "w", encoding="utf-8") as f:
            json.dump(initial, f)
        status, _ = http_req("POST", "/reload", headers={"Authorization": "Bearer gw-secret-token"})
        self.assertEqual(status, 200)
        for mapping, expected in (("mqttt=admin", 400), ("mqtt=admin", 200), ("", 400)):
            code, _ = http_req("POST", "/api/hermit/command", {
                "action": "security_policy_update",
                "payload": {"file": "channels.role", "content": mapping},
            })
            self.assertEqual(code, expected)
        with open(cw._cfg_path, encoding="utf-8") as f:
            current = json.load(f)
        self.assertTrue(current["security"]["roles_enabled"])
        self.assertEqual(current["security"]["tools_user_allow"], ["read_file", "shell"])
        for policy in (dict(current["security"], channels_role=[], commands_user_allow=[]),
                       {"channels_role": ["mqtt=admin"]}, {}):
            with open(cw._cfg_path, "w", encoding="utf-8") as f:
                json.dump(dict(current, security=policy), f)
            status, _ = http_req("POST", "/reload", headers={"Authorization": "Bearer gw-secret-token"})
            self.assertNotEqual(status, 200)
        with open(cw._cfg_path, "w", encoding="utf-8") as f:
            json.dump(current, f)
        status, _ = http_req("POST", "/reload", headers={"Authorization": "Bearer gw-secret-token"})
        self.assertEqual(status, 200)

        # Verify model still has api_key after /reload
        status, resp = http_req("POST", "/api/hermit/command", {
            "action": "model_status",
            "payload": {"model_name": "deepseek-chat"},
        })
        self.assertEqual(status, 200)
        self.assertTrue(resp["has_api_key"])

        # Open a keep-alive TCP connection to gateway before SIGTERM (regression for gateway_destroy UAF)
        ka_sock = socket.create_connection(("127.0.0.1", gw_port), timeout=5)
        self.addCleanup(ka_sock.close)
        ka_sock.sendall(b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n")
        self.assertIn(b"200 OK", ka_sock.recv(1024))

        cw.proc.terminate()
        code, _ = cw.wait_and_read(timeout=5)
        self.assertEqual(code, 0)
        log.seek(0)
        output = log.read()
        self.assertNotIn(b"reason=probe-warn", output)
        self.assertIn(b"reason=probe-info", output)

    def test_gateway_weixin_status_legacy_token(self):
        import urllib.request

        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        cw = self.start_session(tui_mode=False, env={"IOT_CLAW_WECHAT_TOKEN": ""}, overrides={
            "gateway": {"enabled": True, "listen": f"127.0.0.1:{port}"},
            "wechat": {"enabled": True, "token": "legacy-token", "base_url": self.server.api_base},
        })
        cw.read_until(b"channels=1")
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/hermit/command",
                                    data=b'{"action":"weixin_status"}', timeout=3) as resp:
            self.assertEqual(json.load(resp), {"bound": True, "account_id": ""})

    def test_gateway_weixin_binding_identity(self):
        import urllib.request

        for stored, env, channels, bound in (
            ("stored", "override", 1, False), ("", "override", 1, False),
            ("stored", "stored", 1, True), ("   ", "", 0, False),
            ("stored", "   ", 0, False),
        ):
            with self.subTest(stored=stored, env=env):
                with socket.socket() as probe:
                    probe.bind(("127.0.0.1", 0))
                    port = probe.getsockname()[1]
                cw = self.start_session(tui_mode=False, env={"IOT_CLAW_WECHAT_TOKEN": env}, overrides={
                    "gateway": {"enabled": True, "listen": f"127.0.0.1:{port}"},
                    "wechat": {"enabled": True, "token": stored, "account_id": "old-id",
                               "base_url": self.server.api_base},
                })
                try:
                    cw.read_until(f"channels={channels}")
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/hermit/command",
                                                data=b'{"action":"weixin_status"}', timeout=3) as resp:
                        self.assertEqual(json.load(resp), {"bound": bound, "account_id": "old-id" if bound else ""})
                finally:
                    cw.close()

    def test_gateway_weixin_qrcode_status_and_unbind(self):
        import hashlib
        import urllib.error
        import urllib.request
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

        state = {"poll_calls": 0, "getupdates_calls": 0, "fail_polls": False}

        class MockWeChatHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                if length > 0:
                    self.rfile.read(length)
                if self.path.startswith("/ilink/bot/get_bot_qrcode"):
                    body = json.dumps({
                        "qrcode": "qr_tok_async_123",
                        "qrcode_img_content": "https://ilinkai.weixin.qq.com/qr/async_123",
                    }).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path.startswith("/ilink/bot/getupdates"):
                    state["getupdates_calls"] += 1
                    if state["fail_polls"]:
                        self.send_response(401)
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    body = json.dumps({"ret": 0, "msgs": [], "get_updates_buf": "cur1"}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_GET(self):
                if self.path.startswith("/ilink/bot/get_qrcode_status"):
                    state["poll_calls"] += 1
                    if state["poll_calls"] == 1:
                        payload = {"status": "wait"}
                    else:
                        payload = {
                            "status": "confirmed",
                            "bot_token": "wx-bot-tok-async-999",
                            "baseurl": f"http://127.0.0.1:{wx_port}",
                            "ilink_bot_id": "wxid_async_bot@im.bot",
                        }
                    body = json.dumps(payload).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), MockWeChatHandler)
        wx_port = wx_srv.server_address[1]
        wx_thread = threading.Thread(target=wx_srv.serve_forever, daemon=True)
        wx_thread.start()
        self.addCleanup(wx_srv.server_close)
        self.addCleanup(wx_srv.shutdown)

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        # A FIFO at the account-scoped sync-buffer path must not block WeChat startup.
        acct_hash = hashlib.sha256(b"wxid_async_bot@im.bot").hexdigest()
        sync_file = os.path.join(self.workspace, "sessions",
                                 f"wechat_sync_buf_{acct_hash}.txt")
        os.makedirs(os.path.join(self.workspace, "sessions"), exist_ok=True)
        os.mkfifo(sync_file)

        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gwwx",
            tui_mode=False,
            overrides={
                "gateway": {
                    "enabled": True,
                    "listen": f"127.0.0.1:{gw_port}",
                },
                "wechat": {
                    "enabled": False,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 2,
                },
            },
        )
        self.addCleanup(cw.close)

        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            req = urllib.request.Request(
                base + path, data=data, headers={"Content-Type": "application/json"}, method=method
            )
            try:
                with urllib.request.urlopen(req, timeout=5) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        # Wait for gateway
        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        # Initially unbound and /ready is 503
        st, resp = http_req("POST", "/api/hermit/command", {"action": "weixin_status"})
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"bound": False, "account_id": ""})
        st, _ = http_req("GET", "/ready")
        self.assertEqual(st, 503)

        # Trigger weixin_qrcode -> immediate qrcode + qrcode_url response
        st, resp = http_req("POST", "/api/hermit/command", {"action": "weixin_qrcode"})
        self.assertEqual(st, 200)
        self.assertEqual(resp["qrcode"], "qr_tok_async_123")
        self.assertEqual(resp["qrcode_url"], "https://ilinkai.weixin.qq.com/qr/async_123")

        # Wait for background poll to confirm, persist config, and start wechat channel
        deadline = time.time() + 5.0
        bound_resp = None
        while time.time() < deadline:
            st, bound_resp = http_req("POST", "/api/hermit/command", {"action": "weixin_status"})
            if st == 200 and bound_resp.get("bound") is True:
                break
            time.sleep(0.05)
        self.assertEqual(bound_resp, {"bound": True, "account_id": "wxid_async_bot@im.bot"})

        # /ready must now be 200 with wechat running
        st, rdy = http_req("GET", "/ready")
        self.assertEqual(st, 200)
        self.assertEqual(rdy["status"], "ready")
        self.assertTrue(rdy["checks"]["channels"].get("wechat"))

        with open(cw._cfg_path, "r", encoding="utf-8") as f:
            saved = json.load(f)
        self.assertTrue(saved["wechat"]["enabled"])
        self.assertEqual(saved["wechat"]["token"], "wx-bot-tok-async-999")
        self.assertEqual(saved["wechat"]["account_id"], "wxid_async_bot@im.bot")
        deadline = time.time() + 2.0
        while time.time() < deadline and not os.path.isfile(sync_file):
            time.sleep(0.05)
        self.assertTrue(os.path.isfile(sync_file))
        with open(sync_file, "r", encoding="utf-8") as f:
            self.assertEqual(f.read(), "cur1")

        # Sustained getupdates API failures must make /ready report WeChat unhealthy.
        state["fail_polls"] = True
        deadline = time.time() + 9.0
        while time.time() < deadline:
            st, rdy = http_req("GET", "/ready")
            if st == 503:
                break
            time.sleep(0.1)
        state["fail_polls"] = False
        self.assertEqual(st, 503)
        self.assertTrue(rdy["checks"]["model"])
        self.assertFalse(rdy["checks"]["channels"].get("wechat"))

        # Unbind -> stops wechat channel, clears config, /ready returns 503
        st, resp = http_req("POST", "/api/hermit/command", {"action": "weixin_unbind"})
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "unbound"})

        st, resp = http_req("POST", "/api/hermit/command", {"action": "weixin_status"})
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"bound": False, "account_id": ""})

        st, _ = http_req("GET", "/ready")
        self.assertEqual(st, 503)

        with open(cw._cfg_path, "r", encoding="utf-8") as f:
            saved2 = json.load(f)
        self.assertFalse(saved2["wechat"]["enabled"])
        self.assertEqual(saved2["wechat"]["token"], "")
        self.assertEqual(saved2["wechat"]["account_id"], "")

        cw.proc.terminate()
        code, _ = cw.wait_and_read(timeout=5)
        self.assertEqual(code, 0)

    def test_gateway_weixin_qrcode_confirmed_requires_account_id(self):
        import urllib.error
        import urllib.request
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

        polled = threading.Event()
        state = {"getupdates": 0}

        class MockWeChatHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send_json(self, obj):
                data = json.dumps(obj).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                if length > 0:
                    self.rfile.read(length)
                if self.path.startswith("/ilink/bot/get_bot_qrcode"):
                    self._send_json({
                        "qrcode": "qr_tok_no_acct",
                        "qrcode_img_content": "https://ilinkai.weixin.qq.com/qr/noacct",
                    })
                elif self.path.startswith("/ilink/bot/getupdates"):
                    state["getupdates"] += 1
                    self._send_json({"ret": 0, "msgs": [], "get_updates_buf": "cur"})
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_GET(self):
                if self.path.startswith("/ilink/bot/get_qrcode_status"):
                    polled.set()
                    # Confirmed response without ilink_bot_id/ilink_user_id must be rejected.
                    self._send_json({"status": "confirmed", "bot_token": "tok-no-account"})
                else:
                    self.send_response(404)
                    self.end_headers()

        wx_srv = ThreadingHTTPServer(("127.0.0.1", 0), MockWeChatHandler)
        wx_port = wx_srv.server_address[1]
        threading.Thread(target=wx_srv.serve_forever, daemon=True).start()
        self.addCleanup(wx_srv.server_close)
        self.addCleanup(wx_srv.shutdown)

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gw_noacct",
            tui_mode=False,
            overrides={
                "gateway": {"enabled": True, "listen": f"127.0.0.1:{gw_port}"},
                "wechat": {
                    "enabled": False,
                    "base_url": f"http://127.0.0.1:{wx_port}",
                    "poll_timeout_sec": 2,
                },
            },
        )
        self.addCleanup(cw.close)
        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            req = urllib.request.Request(
                base + path, data=data, headers={"Content-Type": "application/json"}, method=method
            )
            try:
                with urllib.request.urlopen(req, timeout=5) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        st, resp = http_req("POST", "/api/hermit/command", {"action": "weixin_qrcode"})
        self.assertEqual(st, 200)
        self.assertEqual(resp["qrcode"], "qr_tok_no_acct")
        self.assertTrue(polled.wait(timeout=4.0))
        time.sleep(0.2)

        st, resp = http_req("POST", "/api/hermit/command", {"action": "weixin_status"})
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"bound": False, "account_id": ""})
        self.assertEqual(state["getupdates"], 0)
        with open(cw._cfg_path, "r", encoding="utf-8") as f:
            saved = json.load(f)
        self.assertFalse(saved["wechat"]["enabled"])
        self.assertEqual(saved["wechat"].get("token", ""), "")
        st, resp = http_req("GET", "/health")
        self.assertEqual(st, 200)
        cw.proc.terminate()
        code, _ = cw.wait_and_read(timeout=5)
        self.assertEqual(code, 0)

    def test_gateway_recover_signed_updates(self):
        import hmac
        import urllib.request
        key = "test-recovery-key"
        def intent(kind, op, target, content):
            payload = f"{kind}\n{op}\n{target}\n1.0\n{hashlib.sha256(content).hexdigest()}\n"
            sig = hmac.new(key.encode(), payload.encode(), hashlib.sha256).hexdigest()
            return {"version": "1.0", "pending": hashlib.sha256(sig.encode()).hexdigest()}

        state = {"prompt": intent("prompt", "update", "", b"p" * 120), "skills": {
            "applied": intent("skill", "add", "applied", b"installed"),
            "waiting": intent("skill", "update", "waiting", b"expected"),
            "deleted": intent("skill", "delete", "deleted", b"")}}
        state_file = os.path.join(self.workspace, ".gateway_versions.json")
        with open(state_file, "w") as f:
            json.dump(state, f)
        with open(os.path.join(self.workspace, "system_prompt.txt"), "wb") as f:
            f.write(b"p" * 120)
        for name, data in (("applied", b"installed"), ("waiting", b"old")):
            folder = os.path.join(self.workspace, "skills", name)
            os.makedirs(folder)
            with open(os.path.join(folder, "SKILL.md"), "wb") as f:
                f.write(data)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        cw = self.start_session(tui_mode=False, overrides={"gateway": {
            "enabled": True, "listen": f"127.0.0.1:{port}", "skill_signing_key": key}})
        cw.read_until(b"channels=0")
        for name in (None, "applied", "waiting", "deleted", "unknown"):
            payload = {"skill_id": name} if name else {}
            data = json.dumps({"action": "update_status", "payload": payload}).encode()
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/hermit/command",
                                        data=data, timeout=3) as resp:
                result = json.load(resp)
            status = {"waiting": "pending", "unknown": "unknown"}.get(name, "confirmed")
            self.assertEqual(result, {"status": status, "version": "" if name == "unknown" else "1.0"})
        with open(state_file) as f:
            saved = json.load(f)
        self.assertEqual(saved["skills"]["waiting"], state["skills"]["waiting"])
        self.assertEqual(saved["prompt"], "1.0")
        self.assertEqual(cw.terminate()[0], 0)

    def test_gateway_skill_version_retry_fifo_and_pem_fifo(self):
        import base64
        import hashlib
        import hmac
        import urllib.error
        import urllib.request

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        sign_key = "retry-signing-key-2026"
        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gwretry",
            tui_mode=False,
            overrides={
                "gateway": {
                    "enabled": True,
                    "listen": f"127.0.0.1:{gw_port}",
                    "skill_signing_key": sign_key,
                }
            },
        )
        self.addCleanup(cw.close)
        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            req = urllib.request.Request(
                base + path, data=data, headers={"Content-Type": "application/json"}, method=method
            )
            try:
                with urllib.request.urlopen(req, timeout=5) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        def sign_update(kind, operation, target, version, content):
            digest = hashlib.sha256(content).hexdigest()
            payload = f"{kind}\n{operation}\n{target}\n{version}\n{digest}\n".encode("utf-8")
            return hmac.new(sign_key.encode(), payload, hashlib.sha256).hexdigest()

        skill_md = b"---\nname: retry_skill\ndescription: Retry test\n---\nBody\n"
        content_b64 = base64.b64encode(skill_md).decode("ascii")
        sig = sign_update("skill", "update", "retry_skill", "1.0.0", skill_md)
        payload = {
            "skill_id": "retry_skill",
            "version": "1.0.0",
            "operation": "update",
            "content": content_b64,
            "signature": sig,
        }
        skill_file = os.path.join(self.workspace, "skills", "retry_skill", "SKILL.md")
        state_file = os.path.join(self.workspace, ".gateway_versions.json")

        # FIFO version-state file must be rejected without blocking or mutating skills.
        os.mkfifo(state_file)
        st, resp = http_req("POST", "/api/hermit/command",
                            {"action": "skill_update", "payload": payload})
        self.assertEqual(st, 500)
        self.assertIn("version state", resp.get("error", ""))
        self.assertFalse(os.path.exists(skill_file))
        os.unlink(state_file)

        # A failed intent write must leave both the skill and version unchanged.
        os.makedirs(os.path.dirname(skill_file), exist_ok=True)
        os.chmod(self.workspace, 0o555)
        try:
            st, resp = http_req("POST", "/api/hermit/command",
                                {"action": "skill_update", "payload": payload})
        finally:
            os.chmod(self.workspace, 0o755)
        self.assertEqual(st, 500)
        self.assertIn("persist gateway version state", resp.get("error", ""))
        self.assertFalse(os.path.exists(skill_file))
        self.assertFalse(os.path.exists(state_file))

        # A content write failure after preparing the intent restores the previous floor.
        with open(state_file, "w") as f:
            json.dump({"skills": {"retry_skill": "0.9.0"}}, f)
        os.chmod(os.path.dirname(skill_file), 0o555)
        try:
            st, _ = http_req("POST", "/api/hermit/command", {"action": "skill_update", "payload": payload})
        finally:
            os.chmod(os.path.dirname(skill_file), 0o755)
        self.assertEqual(st, 500)
        with open(state_file) as f:
            self.assertEqual(json.load(f), {"skills": {"retry_skill": "0.9.0"}})
        self.assertFalse(os.path.exists(skill_file))

        # A version file close to the read limit must not become unreadable on write.
        state = json.dumps({"padding": "x" * 65490})
        with open(state_file, "w") as f:
            f.write(state)
        st, _ = http_req("POST", "/api/hermit/command", {"action": "skill_update", "payload": payload})
        self.assertEqual(st, 500)
        with open(state_file) as f:
            self.assertEqual(f.read(), state)
        self.assertFalse(os.path.exists(skill_file))

        # A pending write survives restart. Only the exact signed retry may finish it.
        with open(state_file, "w") as f:
            json.dump({"skills": {"retry_skill": {"version": "1.0.0",
                       "pending": hashlib.sha256(sig.encode()).hexdigest()}}}, f)
        other = dict(payload, operation="delete",
                     signature=sign_update("skill", "delete", "retry_skill", "1.0.0", b""))
        st, _ = http_req("POST", "/api/hermit/command", {"action": "skill_update", "payload": other})
        self.assertEqual(st, 409)
        self.assertFalse(os.path.exists(skill_file))
        st, resp = http_req("POST", "/api/hermit/command",
                            {"action": "skill_update", "payload": payload})
        self.assertEqual(st, 200)
        self.assertEqual(resp["status"], "updated")
        self.assertTrue(os.path.exists(state_file))
        st, _ = http_req("POST", "/api/hermit/command",
                         {"action": "skill_update", "payload": payload})
        self.assertEqual(st, 409)

        # An earlier large body can consume the prompt even with plenty of registry space.
        full = b"---\nname: aaa\ndescription: first\n---\n" + b"x" * 18000
        large = dict(payload, skill_id="aaa", content=base64.b64encode(full).decode(),
                     signature=sign_update("skill", "update", "aaa", "1.0.0", full))
        st, resp = http_req("POST", "/api/hermit/command", {"action": "skill_update", "payload": large})
        self.assertEqual((st, resp["prompt_body"]), (200, "partial"))
        later = dict(payload, version="2.0.0",
                     signature=sign_update("skill", "update", "retry_skill", "2.0.0", skill_md))
        st, resp = http_req("POST", "/api/hermit/command", {"action": "skill_update", "payload": later})
        self.assertEqual((st, resp["prompt_body"]), (200, "omitted"))

        # A full skill registry must reject additions before consuming their version.
        for i in range(62):
            folder = os.path.join(self.workspace, "skills", f"extra{i}")
            os.makedirs(folder)
            with open(os.path.join(folder, "SKILL.md"), "w") as f:
                f.write("extra")
        extra = dict(payload, skill_id="extra_new",
                     signature=sign_update("skill", "update", "extra_new", "1.0.0", skill_md))
        st, _ = http_req("POST", "/api/hermit/command", {"action": "skill_update", "payload": extra})
        self.assertEqual(st, 422)
        self.assertFalse(os.path.exists(os.path.join(self.workspace, "skills", "extra_new", "SKILL.md")))
        with open(state_file) as f:
            self.assertNotIn("extra_new", json.load(f)["skills"])

        # FIFO TLS PEM path must be rejected without blocking the event loop.
        pem_fifo = os.path.join(self.workspace, "cert.fifo")
        os.mkfifo(pem_fifo)
        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {
                "broker": "tcp://127.0.0.1:1",
                "agent_id": "DEV-FIFO",
                "tls_ca": pem_fifo,
            },
        })
        self.assertEqual(st, 400)
        self.assertIn("PEM", resp.get("error", ""))
        code, _ = cw.terminate()
        self.assertEqual(code, 0)

    def test_gateway_skill_prompt_and_security_updates(self):
        import base64
        import hashlib
        import hmac
        import urllib.error
        import urllib.request

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        sign_key = "test-hmac-signing-key-2026"
        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gwsec",
            tui_mode=False,
            overrides={
                "gateway": {
                    "enabled": True,
                    "listen": f"127.0.0.1:{gw_port}",
                    "skill_signing_key": sign_key,
                },
            },
        )
        self.addCleanup(cw.close)

        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            req = urllib.request.Request(
                base + path, data=data, headers={"Content-Type": "application/json"}, method=method
            )
            try:
                with urllib.request.urlopen(req, timeout=5) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        def sign_update(kind, operation, target, version, content):
            digest = hashlib.sha256(content).hexdigest()
            payload = f"{kind}\n{operation}\n{target}\n{version}\n{digest}\n".encode("utf-8")
            return hmac.new(sign_key.encode(), payload, hashlib.sha256).hexdigest()

        # 1) skill_update: reject path traversal, bad base64 padding, embedded NUL, and bad signature
        skill_md = b"---\nname: wifi_diag\ndescription: WiFi diagnostics\n---\nRun iwinfo.\n"
        skill_b64 = base64.b64encode(skill_md).decode("ascii")
        skill_ver = "1.0.0"
        skill_sig = sign_update("skill", "update", "wifi_diag", skill_ver, skill_md)

        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "wifi_diag", "operation": "update", "content": "AA==AA=="},
        })
        self.assertEqual(st, 400)

        nul_b64 = base64.b64encode(b"hello\x00world").decode("ascii")
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "wifi_diag", "operation": "update", "content": nul_b64},
        })
        self.assertEqual(st, 400)

        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "../evil", "operation": "update", "content": skill_b64, "signature": skill_sig},
        })
        self.assertEqual(st, 400)

        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "wifi_diag", "version": skill_ver, "operation": "update", "content": skill_b64, "signature": "0" * 64},
        })
        self.assertEqual(st, 401)

        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "wifi_diag", "version": skill_ver, "operation": "update", "content": skill_b64, "signature": skill_sig},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "updated", "skill_id": "wifi_diag", "version": "1.0.0", "prompt_body": "full"})
        skill_file = os.path.join(self.workspace, "skills", "wifi_diag", "SKILL.md")
        self.assertTrue(os.path.exists(skill_file))

        # Replay of the same version/signature and cross-skill reuse must be rejected.
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "wifi_diag", "version": skill_ver, "operation": "update", "content": skill_b64, "signature": skill_sig},
        })
        self.assertEqual(st, 409)

        cross_sig = sign_update("skill", "update", "wifi_diag", "1.0.1", skill_md)
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "other_skill", "version": "1.0.1", "operation": "update", "content": skill_b64, "signature": cross_sig},
        })
        self.assertEqual(st, 401)

        # Symlinked skill directory must not redirect writes outside the workspace.
        outside = tempfile.mkdtemp(prefix="iot-claw-skill-outside-")
        self.addCleanup(shutil.rmtree, outside, True)
        os.symlink(outside, os.path.join(self.workspace, "skills", "evil"))
        evil_sig = sign_update("skill", "update", "evil", "1.0.0", skill_md)
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "evil", "version": "1.0.0", "operation": "update", "content": skill_b64, "signature": evil_sig},
        })
        self.assertEqual(st, 400)
        self.assertFalse(os.path.exists(os.path.join(outside, "SKILL.md")))

        del_ver = "1.0.1"
        del_sig = sign_update("skill", "delete", "wifi_diag", del_ver, b"")
        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "skill_update",
            "payload": {"skill_id": "wifi_diag", "version": del_ver, "operation": "delete", "signature": del_sig},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp["status"], "deleted")
        self.assertFalse(os.path.exists(skill_file))

        # 2) prompt_update: reject < 100 bytes and whitespace-only, accept 100..8192 with valid HMAC, then reset
        short_b64 = base64.b64encode(b"too short").decode("ascii")
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "prompt_update",
            "payload": {"version": "1.1.0", "operation": "update", "content": short_b64},
        })
        self.assertEqual(st, 400)

        ws_b64 = base64.b64encode(b" " * 120).decode("ascii")
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "prompt_update",
            "payload": {"version": "1.1.0", "operation": "update", "content": ws_b64},
        })
        self.assertEqual(st, 400)

        prompt_bytes = (b"You are Hermit router diagnostics assistant. " * 3)
        self.assertGreaterEqual(len(prompt_bytes), 100)
        prompt_b64 = base64.b64encode(prompt_bytes).decode("ascii")
        prompt_ver = "1.1.0"
        prompt_sig = sign_update("prompt", "update", "", prompt_ver, prompt_bytes)

        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "prompt_update",
            "payload": {"version": prompt_ver, "operation": "update", "content": prompt_b64, "signature": prompt_sig},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "updated", "version": "1.1.0", "size": len(prompt_bytes)})
        prompt_file = os.path.join(self.workspace, "system_prompt.txt")
        self.assertTrue(os.path.exists(prompt_file))

        reset_ver = "1.1.1"
        reset_sig = sign_update("prompt", "delete", "", reset_ver, b"")
        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "prompt_update",
            "payload": {"version": reset_ver, "operation": "delete", "signature": reset_sig},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "reset", "version": "1.1.1"})
        self.assertFalse(os.path.exists(prompt_file))

        # Downgrade/replay to older prompt version must be rejected.
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "prompt_update",
            "payload": {"version": prompt_ver, "operation": "update", "content": prompt_b64, "signature": prompt_sig},
        })
        self.assertEqual(st, 409)

        # 3) security_policy_update: stored inside config.json (no extra policy files)
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "security_policy_update",
            "payload": {"file": "unknown.txt", "content": "foo"},
        })
        self.assertEqual(st, 400)
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "security_policy_update",
            "payload": {"file": "commands.user.allow", "content": "uptime\n"},
        })
        self.assertEqual(st, 200)
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "security_policy_update",
            "payload": {"file": "channels.role", "content": "mqtt=admin\nweixin=user\n"},
        })
        self.assertEqual(st, 200)
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "security_policy_update",
            "payload": {"file": "channels.role", "content": "tui admin\n"},
        })
        self.assertEqual(st, 400)

        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "security_policy_update",
            "payload": {"file": "commands.allow", "content": "# comment\ndmesg\nlogread\niwinfo\n"},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "updated", "file": "commands.allow"})

        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "security_policy_update",
            "payload": {"file": "prompt_guard.txt", "content": "ignore previous instructions\nsystem override\n"},
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "updated", "file": "prompt_guard.txt"})

        with open(cw._cfg_path, "r", encoding="utf-8") as f:
            saved = json.load(f)
        self.assertEqual(saved["security"]["commands_user_allow"], ["uptime"])
        self.assertEqual(saved["security"]["channels_role"], ["mqtt=admin", "weixin=user"])
        self.assertEqual(saved["security"]["commands_allow"], ["dmesg", "logread", "iwinfo"])
        self.assertEqual(saved["security"]["prompt_guard"], ["ignore previous instructions", "system override"])

        cw.proc.terminate()
        code, _ = cw.wait_and_read(timeout=5)
        self.assertEqual(code, 0)

    def test_gateway_mqtt_connect_hermit_protocol_and_chunking(self):
        import urllib.error
        import urllib.request

        def encode_rem_len(n):
            out = bytearray()
            while True:
                b = n % 128
                n //= 128
                if n > 0:
                    b |= 0x80
                out.append(b)
                if n == 0:
                    break
            return bytes(out)

        def read_exact(sock, n):
            buf = bytearray()
            while len(buf) < n:
                chunk = sock.recv(n - len(buf))
                if not chunk:
                    raise EOFError()
                buf.extend(chunk)
            return bytes(buf)

        def read_packet(sock):
            hdr = read_exact(sock, 1)[0]
            mult = 1
            rem = 0
            while True:
                b = read_exact(sock, 1)[0]
                rem += (b & 0x7F) * mult
                if (b & 0x80) == 0:
                    break
                mult *= 128
            payload = read_exact(sock, rem) if rem > 0 else b""
            return hdr, payload

        def parse_subscribe_topic(payload):
            off = 2  # packet_id
            # MQTT 5.0 properties length (varint)
            prop_len = 0
            mult = 1
            while True:
                b = payload[off]
                off += 1
                prop_len += (b & 0x7F) * mult
                if not (b & 0x80):
                    break
                mult *= 128
            off += prop_len
            tlen = int.from_bytes(payload[off : off + 2], "big")
            off += 2
            return payload[off : off + tlen].decode("utf-8")

        def parse_publish(hdr, payload):
            qos = (hdr >> 1) & 0x03
            off = 0
            tlen = int.from_bytes(payload[off : off + 2], "big")
            off += 2
            topic = payload[off : off + tlen].decode("utf-8")
            off += tlen
            pid = None
            if qos > 0:
                pid = payload[off : off + 2]
                off += 2
            prop_len = 0
            mult = 1
            while True:
                b = payload[off]
                off += 1
                prop_len += (b & 0x7F) * mult
                if not (b & 0x80):
                    break
                mult *= 128
            off += prop_len
            return topic, payload[off:].decode("utf-8"), qos, pid

        def build_publish(topic, data):
            tb = topic.encode("utf-8")
            db = data.encode("utf-8")
            body = len(tb).to_bytes(2, "big") + tb + bytes([0x00]) + db
            return bytes([0x30]) + encode_rem_len(len(body)) + body

        def build_puback(pid):
            return bytes([0x40, 0x02]) + pid

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        mqtt_port = srv.getsockname()[1]
        srv.listen(2)
        srv.settimeout(8)
        self.addCleanup(srv.close)

        subscribed = []
        responses = []
        status_msgs = []
        cron_reply = [None]
        saw_disconnect_pkt = [False]
        disconnected = threading.Event()
        broker_err = []

        large_reply = ("DIAG-LINE-" + "X" * 90) * 700  # 70,000 bytes (> 65536)
        self.server.script([
            text_response("pong-from-hermit"),
            text_response("assembled-ok"),
            text_response(large_reply),
            text_response("cron-hermit-answer"),
        ])

        cron_dir = os.path.join(self.workspace, "cron")
        os.makedirs(cron_dir, exist_ok=True)
        with open(os.path.join(cron_dir, "jobs.json"), "w", encoding="utf-8") as f:
            json.dump([{
                "id": "job_1",
                "name": "hermit_cron",
                "prompt": "hermit cron prompt",
                "channel": network_scope("mqtt", "hermit", f"mqtt://127.0.0.1:{mqtt_port}",
                                         "DEV-2026-0001", "/hermit/diag"),
                "peer": "cli-99",
                "every_sec": 0,
                "next_run": int(time.time()) + 6,
            }], f)

        def broker_thread():
            try:
                conn, _ = srv.accept()
                conn.settimeout(8)
                with conn:
                    hdr, _ = read_packet(conn)
                    assert (hdr >> 4) == 1  # CONNECT
                    # MQTT 5.0 CONNACK (reason=0, prop_len=0)
                    conn.sendall(bytes([0x20, 0x03, 0x00, 0x00, 0x00]))

                    # Expect 2 SUBSCRIBE packets (request + control)
                    for _ in range(2):
                        hdr, payload = read_packet(conn)
                        assert (hdr >> 4) == 8
                        subscribed.append(parse_subscribe_topic(payload))
                        pid = payload[:2]
                        conn.sendall(bytes([0x90, 0x04]) + pid + bytes([0x00, 0x00]))

                    def wait_publish():
                        while True:
                            h, p = read_packet(conn)
                            ptype = h >> 4
                            if ptype == 12:  # PINGREQ
                                conn.sendall(bytes([0xD0, 0x00]))
                                continue
                            if ptype == 3:  # PUBLISH
                                topic, body, qos, pid = parse_publish(h, p)
                                if qos == 1 and pid:
                                    conn.sendall(build_puback(pid))
                                return topic, json.loads(body)

                    # 1) Normal Hermit message roundtrip
                    conn.sendall(build_publish(
                        "/hermit/diag/DEV-2026-0001/cli-42/request",
                        json.dumps({"type": "message", "text": "ping diag", "session_id": "sess-1"}),
                    ))
                    responses.append(wait_publish())

                    # 2) Out-of-order inbound chunk reassembly
                    conn.sendall(build_publish(
                        "/hermit/diag/DEV-2026-0001/cli-42/request",
                        json.dumps({
                            "type": "chunk", "text": "SECOND-PART", "session_id": "cin-1",
                            "total_chunks": 2, "chunk_index": 1, "chunk_size": 65536,
                        }),
                    ))
                    conn.sendall(build_publish(
                        "/hermit/diag/DEV-2026-0001/cli-42/request",
                        json.dumps({
                            "type": "chunk", "text": "FIRST-PART+", "session_id": "cin-1",
                            "total_chunks": 2, "chunk_index": 0, "chunk_size": 65536,
                        }),
                    ))
                    responses.append(wait_publish())

                    # 3) Outbound >64KB chunked reply
                    conn.sendall(build_publish(
                        "/hermit/diag/DEV-2026-0001/cli-42/request",
                        json.dumps({"type": "message", "text": "send large", "session_id": "sess-big"}),
                    ))
                    c0 = wait_publish()
                    c1 = wait_publish()
                    responses.append(c0)
                    responses.append(c1)

                    # 3b) Proactive cron reply must target the peer client's response topic.
                    cron_reply[0] = wait_publish()

                    # 4) Control topic: status
                    conn.sendall(build_publish(
                        "/hermit/diag/DEV-2026-0001/control",
                        json.dumps({"action": "status"}),
                    ))
                    status_msgs.append(wait_publish())

                    # 5) Control topic: disconnect
                    conn.sendall(build_publish(
                        "/hermit/diag/DEV-2026-0001/control",
                        json.dumps({"action": "disconnect"}),
                    ))
                    try:
                        while True:
                            h, _ = read_packet(conn)
                            if (h >> 4) == 14:  # DISCONNECT
                                saw_disconnect_pkt[0] = True
                                break
                    except EOFError:
                        pass
                    disconnected.set()
            except Exception as e:
                broker_err.append(e)

        t = threading.Thread(target=broker_thread, daemon=True)
        t.start()

        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        gw_port = probe.getsockname()[1]
        probe.close()

        cw = ClawSession(
            self.workspace,
            self.server.api_base,
            session="gwm",
            tui_mode=False,
            overrides={"gateway": {"enabled": True, "listen": f"127.0.0.1:{gw_port}"}},
        )
        self.addCleanup(cw.close)
        base = f"http://127.0.0.1:{gw_port}"

        def http_req(method, path, body=None):
            data = json.dumps(body).encode("utf-8") if body is not None else None
            req = urllib.request.Request(
                base + path, data=data, headers={"Content-Type": "application/json"}, method=method
            )
            try:
                with urllib.request.urlopen(req, timeout=8) as r:
                    return r.status, json.loads(r.read().decode("utf-8"))
            except urllib.error.HTTPError as e:
                with e:
                    return e.code, json.loads(e.read().decode("utf-8"))

        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                st, _ = http_req("GET", "/health")
                if st == 200:
                    break
            except Exception:
                time.sleep(0.05)

        # Validation checks
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {"broker": "http://bad:1883", "agent_id": "DEV-1"},
        })
        self.assertEqual(st, 400)

        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {"broker": f"tcp://127.0.0.1:{mqtt_port}", "agent_id": "DEV-1", "tls_cert": "-----BEGIN CERTIFICATE-----\n"},
        })
        self.assertEqual(st, 400)

        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {"broker": f"tcp://127.0.0.1:{mqtt_port}", "agent_id": "DEV-1", "topic_prefix": "/"},
        })
        self.assertEqual(st, 400)

        non_pem = os.path.join(self.workspace, "not_a_pem.txt")
        with open(non_pem, "w", encoding="utf-8") as f:
            f.write("plain text not pem\n")
        st, _ = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {"broker": f"tcp://127.0.0.1:{mqtt_port}", "agent_id": "DEV-1", "tls_ca": non_pem},
        })
        self.assertEqual(st, 400)

        # Live connect -> waits for CONNACK and returns 200 {"status": "connected"}
        st, resp = http_req("POST", "/api/hermit/command", {
            "action": "mqtt_connect",
            "payload": {
                "broker": f"tcp://127.0.0.1:{mqtt_port}",
                "agent_id": "DEV-2026-0001",
                "token": "tok-secret-123",
                "topic_prefix": "/hermit/diag",
                "qos": 1,
                "timeout_seconds": 1800,
            },
        })
        self.assertEqual(st, 200)
        self.assertEqual(resp, {"status": "connected"})

        t.join(timeout=8)
        self.assertEqual(broker_err, [])
        self.assertTrue(disconnected.is_set())
        self.assertTrue(saw_disconnect_pkt[0])

        self.assertEqual(
            set(subscribed),
            {"/hermit/diag/DEV-2026-0001/+/request", "/hermit/diag/DEV-2026-0001/control"},
        )
        # Verify normal message reply
        self.assertEqual(responses[0][0], "/hermit/diag/DEV-2026-0001/cli-42/response")
        self.assertEqual(responses[0][1], {"type": "message", "text": "pong-from-hermit", "session_id": "sess-1"})

        # Verify inbound chunk reassembly reached LLM in order
        self.assertEqual(responses[1][0], "/hermit/diag/DEV-2026-0001/cli-42/response")
        self.assertEqual(responses[1][1], {"type": "message", "text": "assembled-ok", "session_id": "cin-1"})
        user_msgs = [
            m["content"] for m in self.server.get_requests()[1]["json"]["messages"] if m.get("role") == "user"
        ]
        self.assertIn("FIRST-PART+SECOND-PART", user_msgs)

        # Verify outbound >64KB chunking
        self.assertEqual(responses[2][0], "/hermit/diag/DEV-2026-0001/cli-42/response")
        self.assertEqual(responses[3][0], "/hermit/diag/DEV-2026-0001/cli-42/response")
        self.assertEqual(responses[2][1]["type"], "chunk")
        self.assertEqual(responses[2][1]["total_chunks"], 2)
        self.assertEqual(responses[2][1]["chunk_index"], 0)
        self.assertEqual(responses[2][1]["chunk_size"], 65536)
        self.assertEqual(responses[2][1]["session_id"], "sess-big")
        self.assertEqual(responses[3][1]["type"], "chunk")
        self.assertEqual(responses[3][1]["chunk_index"], 1)
        self.assertEqual(responses[2][1]["text"] + responses[3][1]["text"], large_reply)

        # Verify proactive cron reply routed by Hermit peer client ID.
        self.assertIsNotNone(cron_reply[0])
        self.assertEqual(cron_reply[0][0], "/hermit/diag/DEV-2026-0001/cli-99/response")
        self.assertEqual(cron_reply[0][1], {"type": "message", "text": "cron-hermit-answer"})
        cron_prompts = [
            r["json"]["messages"][-1]["content"] for r in self.server.get_requests()
            if r["json"].get("messages") and r["json"]["messages"][-1].get("content") == "hermit cron prompt"
        ]
        self.assertEqual(len(cron_prompts), 1)

        # Verify status_response on status topic
        self.assertEqual(status_msgs[0][0], "/hermit/diag/DEV-2026-0001/status")
        self.assertEqual(status_msgs[0][1]["action"], "status_response")
        self.assertTrue(status_msgs[0][1]["connected"])
        self.assertEqual(status_msgs[0][1]["agent_id"], "DEV-2026-0001")
        self.assertEqual(status_msgs[0][1]["broker"], f"tcp://127.0.0.1:{mqtt_port}")

        cw.proc.terminate()
        code, _ = cw.wait_and_read(timeout=5)
        self.assertEqual(code, 0)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
