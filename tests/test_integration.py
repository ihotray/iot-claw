#!/usr/bin/env python3
"""End-to-end integration tests for iot-claw using a mock OpenAI server."""

import json
import os
import select
import shutil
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
    def __init__(self, workspace, api_base, overrides=None, env=None, session="test"):
        self.workspace = workspace
        self.session = session
        self._tmpdir = tempfile.mkdtemp(prefix="iot-claw-cfg-")
        cfg = {
            "model": "mock-model",
            "api_base": api_base,
            "api_key": "",
            "tls_ca_file": "",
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
        self.proc = subprocess.Popen(
            [CLAW_BIN, "-c", self._cfg_path, "-w", workspace, "-s", session],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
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

    def start_session(self, overrides=None, env=None, session="test", api_base=None):
        cw = ClawSession(
            self.workspace,
            api_base or self.server.api_base,
            overrides=overrides,
            env=env,
            session=session,
        )
        self.addCleanup(cw.close)
        cw.read_prompt()
        return cw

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

    def test_https_tls_and_missing_ca(self):
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        cert = os.path.join(repo_root, "tests", "tls_cert.pem")
        key = os.path.join(repo_root, "tests", "tls_key.pem")
        https = MockOpenAIServer(tls=True, certfile=cert, keyfile=key).start()
        self.addCleanup(https.stop)
        https.script([text_response("tls-pong")])
        cw = self.start_session(
            overrides={"tls_ca_file": cert},
            session="tlsok",
            api_base=https.api_base,
        )
        cw.send("hi")
        out = cw.read_prompt(timeout=6)
        self.assertIn("assistant> tls-pong", out)
        self.assertEqual(https.request_count(), 1)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        # Empty tls_ca_file resolves the system CA via SSL_CERT_FILE.
        https.script([text_response("sys-ca-ok")])
        cw_env = self.start_session(
            env={"SSL_CERT_FILE": cert},
            session="tlssysca",
            api_base=https.api_base,
        )
        cw_env.send("hi")
        out = cw_env.read_prompt(timeout=6)
        self.assertIn("assistant> sys-ca-ok", out)
        cw_env.send("/exit")
        code, _ = cw_env.wait_and_read()
        self.assertEqual(code, 0)

        # Missing CA: client connects to a plain TCP listener but must fail before TLS handshake.
        cw2 = self.start_session(
            overrides={"tls_ca_file": "/nonexistent/ca.pem"},
            session="tlsbad",
            api_base=f"https://127.0.0.1:{self.server.port}/v1",
        )
        cw2.send("hi")
        out = cw2.read_prompt(timeout=5)
        self.assertIn("error>", out)
        self.assertIn("CA", out)
        self.assertEqual(self.server.request_count(), 0)
        cw2.send("/exit")
        code, _ = cw2.wait_and_read()
        self.assertEqual(code, 0)

    def test_https_mixed_ca_bundle_no_parse_logs(self):
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        cert = os.path.join(repo_root, "tests", "tls_cert.pem")
        key = os.path.join(repo_root, "tests", "tls_key.pem")
        bundle_path = os.path.join(self.workspace, "ca_bundle.pem")
        system_bundle = "/etc/ssl/certs/ca-certificates.crt"
        with open(bundle_path, "wb") as out:
            if os.path.exists(system_bundle):
                with open(system_bundle, "rb") as src:
                    out.write(src.read())
            with open(cert, "rb") as src:
                out.write(src.read())

        https = MockOpenAIServer(tls=True, certfile=cert, keyfile=key).start()
        self.addCleanup(https.stop)
        https.script([text_response("bundle-ok")])
        cw = self.start_session(
            overrides={"tls_ca_file": bundle_path},
            session="cabundle",
            api_base=https.api_base,
        )
        cw.send("hi")
        out = cw.read_prompt(timeout=6)
        self.assertIn("assistant> bundle-ok", out)
        self.assertNotIn("unsupported OID", out)
        self.assertNotIn("failed to parse certificate", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_cli_help(self):
        res = subprocess.run([CLAW_BIN, "-h"], capture_output=True, text=True, timeout=5)
        self.assertEqual(res.returncode, 0)
        for flag in ("-c", "-w", "-s", "-v"):
            self.assertIn(flag, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
