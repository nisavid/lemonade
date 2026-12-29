#!/usr/bin/env python3
"""
Integration tests for WebSocket API-key authentication via the
Sec-WebSocket-Protocol header.

Clients that cannot set request headers (browsers) authenticate by offering the
registered application subprotocol ("lemonade-realtime") alongside a base64url
credential subprotocol ("bearer.<base64url(api_key)>"). These tests exercise
that path for both /realtime and /logs/stream, on the dedicated WebSocket port
and the main HTTP port, plus the backward-compatible api_key query parameter.
"""

import asyncio
import base64
import json
import os
import shutil
import sys
import socket
import time
import tempfile
import subprocess
import unittest

import requests
import websockets

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from utils.test_models import get_default_lemond_binary

API_KEY = "secret_key"
APP_PROTOCOL = "lemonade-realtime"
START_ATTEMPTS = 300

# What each path answers to a message of an unknown type
UNKNOWN_TYPE_ANSWERS = {
    "/realtime": "Unknown message type",
    "/logs/stream": "Expected logs.subscribe message",
    "/spans/stream": "Unknown message type",
}


def find_free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


def find_lemond_binary():
    lemond = os.environ.get("LEMOND_BINARY")
    if lemond:
        lemond = shutil.which(lemond)
    else:
        lemond = shutil.which(get_default_lemond_binary()) or shutil.which("lemond")
    if not lemond:
        raise RuntimeError("lemond binary not found; build it or set LEMOND_BINARY")
    return lemond


def credential_protocol(api_key):
    encoded = base64.urlsafe_b64encode(api_key.encode()).decode().rstrip("=")
    return f"bearer.{encoded}"


def auth_subprotocols(api_key):
    return [APP_PROTOCOL, credential_protocol(api_key)]


class WebSocketAuthTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lemond_bin = find_lemond_binary()
        cls.temp_dir = tempfile.mkdtemp(prefix="lemond_ws_auth_")
        cls.port = find_free_port()

        env = os.environ.copy()
        env["LEMONADE_ADMIN_API_KEY"] = ""
        env["LEMONADE_API_KEY"] = API_KEY

        cls.log_path = os.path.join(cls.temp_dir, "lemond.log")
        cls.log_file = open(cls.log_path, "w")
        cls.proc = subprocess.Popen(
            [cls.lemond_bin, cls.temp_dir, "--port", str(cls.port)],
            stdout=cls.log_file,
            stderr=cls.log_file,
            env=env,
        )

        cls.ws_port = None
        for _ in range(START_ATTEMPTS):
            try:
                res = requests.get(f"http://localhost:{cls.port}/live", timeout=0.2)
                if res.status_code == 200:
                    health = requests.get(
                        f"http://localhost:{cls.port}/api/v1/health",
                        headers={"Authorization": f"Bearer {API_KEY}"},
                        timeout=0.5,
                    )
                    cls.ws_port = health.json().get("websocket_port")
                    break
            except Exception:
                pass
            time.sleep(0.05)

        if cls.ws_port is None:
            cls.tearDownClass()
            raise RuntimeError("Failed to start lemond server for WebSocket auth tests")

    @classmethod
    def tearDownClass(cls):
        proc = getattr(cls, "proc", None)
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except Exception:
                proc.kill()
                proc.wait()
        log_file = getattr(cls, "log_file", None)
        if log_file:
            log_file.close()
        temp_dir = getattr(cls, "temp_dir", None)
        if temp_dir:
            shutil.rmtree(temp_dir, ignore_errors=True)

    def test_000_empty_admin_key_does_not_bypass_http_auth(self):
        """An explicitly empty admin key must fall back to the regular API key."""
        valid_headers = {"Authorization": f"Bearer {API_KEY}"}
        for path in ("/api/v1/health", "/internal/routes"):
            url = f"http://localhost:{self.port}{path}"
            with self.subTest(path=path):
                for headers in (
                    {},
                    {"Authorization": "Bearer "},
                    {"Authorization": "Bearer wrong-key"},
                ):
                    res = requests.get(url, headers=headers, timeout=5)
                    self.assertEqual(res.status_code, 401, res.text[:500])
                res = requests.get(url, headers=valid_headers, timeout=5)
                self.assertEqual(res.status_code, 200, res.text[:500])

    # --- realtime -----------------------------------------------------------

    def test_001_realtime_subprotocol_auth_ws_port(self):
        """Valid subprotocol credential upgrades /realtime on the WS port."""

        async def run():
            uri = f"ws://localhost:{self.ws_port}/realtime"
            async with websockets.connect(
                uri, subprotocols=auth_subprotocols(API_KEY)
            ) as ws:
                self.assertEqual(ws.subprotocol, APP_PROTOCOL)
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "session.created")

        asyncio.run(run())

    def test_002_realtime_subprotocol_auth_main_port(self):
        """Valid subprotocol credential upgrades /v1/realtime on the main port."""

        async def run():
            uri = f"ws://localhost:{self.port}/v1/realtime"
            async with websockets.connect(
                uri, subprotocols=auth_subprotocols(API_KEY)
            ) as ws:
                self.assertEqual(ws.subprotocol, APP_PROTOCOL)
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "session.created")

        asyncio.run(run())

    def test_003_realtime_wrong_key_rejected(self):
        """A subprotocol credential with the wrong key is rejected."""

        async def run():
            uri = f"ws://localhost:{self.ws_port}/realtime"
            with self.assertRaises(
                (
                    websockets.exceptions.InvalidStatus,
                    websockets.exceptions.InvalidHandshake,
                )
            ):
                async with websockets.connect(
                    uri, subprotocols=auth_subprotocols("wrong_key")
                ):
                    pass

        asyncio.run(run())

    def test_004_realtime_query_param_backward_compat(self):
        """The legacy api_key query parameter still authenticates /realtime."""

        async def run():
            uri = f"ws://localhost:{self.ws_port}/realtime?api_key={API_KEY}"
            async with websockets.connect(uri) as ws:
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "session.created")

        asyncio.run(run())

    # --- logs ---------------------------------------------------------------

    def test_005_logs_subprotocol_auth_ws_port(self):
        """Valid subprotocol credential upgrades /logs/stream on the WS port."""

        async def run():
            uri = f"ws://localhost:{self.ws_port}/logs/stream"
            async with websockets.connect(
                uri, subprotocols=auth_subprotocols(API_KEY)
            ) as ws:
                self.assertEqual(ws.subprotocol, APP_PROTOCOL)
                await ws.send(json.dumps({"type": "logs.subscribe", "after_seq": None}))
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "logs.snapshot")

        asyncio.run(run())

    def test_006_logs_subprotocol_auth_main_port(self):
        """Valid subprotocol credential upgrades /logs/stream on the main port."""

        async def run():
            uri = f"ws://localhost:{self.port}/logs/stream"
            async with websockets.connect(
                uri, subprotocols=auth_subprotocols(API_KEY)
            ) as ws:
                self.assertEqual(ws.subprotocol, APP_PROTOCOL)
                await ws.send(json.dumps({"type": "logs.subscribe", "after_seq": None}))
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "logs.snapshot")

        asyncio.run(run())

    def test_007_logs_wrong_key_rejected(self):
        """A subprotocol credential with the wrong key is rejected for logs."""

        async def run():
            uri = f"ws://localhost:{self.ws_port}/logs/stream"
            with self.assertRaises(
                (
                    websockets.exceptions.InvalidStatus,
                    websockets.exceptions.InvalidHandshake,
                )
            ):
                async with websockets.connect(
                    uri, subprotocols=auth_subprotocols("wrong_key")
                ):
                    pass

        asyncio.run(run())

    def test_008_logs_missing_credentials_rejected(self):
        """No credentials at all is rejected for /logs/stream."""

        async def run():
            uri = f"ws://localhost:{self.ws_port}/logs/stream"
            with self.assertRaises(
                (
                    websockets.exceptions.InvalidStatus,
                    websockets.exceptions.InvalidHandshake,
                )
            ):
                async with websockets.connect(uri):
                    pass

        asyncio.run(run())

    # --- origin -------------------------------------------------------------

    def test_009_tauri_windows_origin_accepted(self):
        """The Windows Tauri WebView2 origin (http://tauri.localhost) upgrades."""

        async def run():
            uri = f"ws://localhost:{self.port}/logs/stream"
            async with websockets.connect(
                uri,
                subprotocols=auth_subprotocols(API_KEY),
                origin="http://tauri.localhost",
            ) as ws:
                await ws.send(json.dumps({"type": "logs.subscribe", "after_seq": None}))
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "logs.snapshot")

        asyncio.run(run())

    def test_010_foreign_origin_rejected(self):
        """A cross-site browser origin is rejected even with valid credentials."""

        async def run():
            uri = f"ws://localhost:{self.port}/logs/stream"
            with self.assertRaises(
                (
                    websockets.exceptions.InvalidStatus,
                    websockets.exceptions.InvalidHandshake,
                )
            ):
                async with websockets.connect(
                    uri,
                    subprotocols=auth_subprotocols(API_KEY),
                    origin="http://evil.example.com",
                ):
                    pass

        asyncio.run(run())

    def test_011_desktop_app_origins_accepted(self):
        """Desktop app webview origins (file://, app://., jan://) upgrade and subscribe."""

        async def run():
            uri = f"ws://localhost:{self.port}/logs/stream"
            for test_origin in ["file://", "app://.", "jan://app"]:
                async with websockets.connect(
                    uri,
                    subprotocols=auth_subprotocols(API_KEY),
                    origin=test_origin,
                ) as ws:
                    await ws.send(
                        json.dumps({"type": "logs.subscribe", "after_seq": None})
                    )
                    msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                    self.assertEqual(msg.get("type"), "logs.snapshot")

            # Verify sandboxed iframe 'null' origin is rejected for security (CSWSH prevention)
            with self.assertRaises(
                (
                    websockets.exceptions.InvalidStatus,
                    websockets.exceptions.InvalidHandshake,
                )
            ):
                async with websockets.connect(
                    uri,
                    subprotocols=auth_subprotocols(API_KEY),
                    origin="null",
                ):
                    pass

        asyncio.run(run())

    def test_012_spans_anonymous_connection_gate(self):
        """Spans stream upgrades anonymously but rejects messages before authentication."""

        async def run():
            uri = f"ws://localhost:{self.port}/spans/stream"
            # Note: Do not pass any subprotocols or credentials
            async with websockets.connect(uri) as ws:
                # 1. Verify it upgraded successfully (anonymous is accepted)
                # Let's send a non-auth message
                await ws.send(json.dumps({"type": "logs.subscribe"}))

                # 2. Verify it is rejected
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "error")
                self.assertIn(
                    "Unauthorized. Please authenticate first",
                    msg.get("error", {}).get("message", ""),
                )

                # 3. Now authenticate
                await ws.send(json.dumps({"type": "auth", "token": API_KEY}))
                auth_resp = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(auth_resp.get("type"), "auth.ok")

        asyncio.run(run())

    def test_013_admin_only_auth(self):
        """Under admin-only auth configuration (LEMONADE_API_KEY empty, LEMONADE_ADMIN_API_KEY set),
        verify that WebSocket connection retains admin token and can authenticate."""
        temp_dir = tempfile.mkdtemp(prefix="lemond_admin_only_")
        port = find_free_port()
        env = os.environ.copy()
        env.pop("LEMONADE_API_KEY", None)
        env["LEMONADE_ADMIN_API_KEY"] = "admin_secret"

        proc = subprocess.Popen(
            [self.lemond_bin, temp_dir, "--port", str(port)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )

        try:
            # Wait for startup
            ws_port = None
            for _ in range(START_ATTEMPTS):
                try:
                    res = requests.get(f"http://localhost:{port}/live", timeout=0.2)
                    if res.status_code == 200:
                        # Since api_key is empty, health is public
                        health = requests.get(
                            f"http://localhost:{port}/api/v1/health", timeout=0.5
                        )
                        ws_port = health.json().get("websocket_port")
                        break
                except Exception:
                    pass
                time.sleep(0.05)

            self.assertIsNotNone(ws_port, "Failed to start server for admin-only test")

            # Now let's connect to /spans/stream with the admin subprotocol
            async def run():
                uri = f"ws://localhost:{port}/v1/spans/stream"
                async with websockets.connect(
                    uri,
                    subprotocols=auth_subprotocols("admin_secret"),
                ) as ws:
                    # Connection should upgrade successfully
                    self.assertEqual(ws.subprotocol, APP_PROTOCOL)

                    # Now trigger a span from a public request without an Authorization token
                    def trigger():
                        payload = {
                            "model": "nonexistent-model",
                            "messages": [{"role": "user", "content": "hello"}],
                        }
                        requests.post(
                            f"http://localhost:{port}/api/v1/chat/completions",
                            json=payload,
                            timeout=5,
                        )

                    # The server may add the connection to the stream a moment after the
                    # upgrade, and it doesn't send earlier spans.
                    loop = asyncio.get_running_loop()
                    msg = None
                    for _ in range(10):
                        await loop.run_in_executor(None, trigger)
                        try:
                            msg = json.loads(
                                await asyncio.wait_for(ws.recv(), timeout=1.0)
                            )
                            break
                        except asyncio.TimeoutError:
                            pass

                    # Assert that the admin WebSocket receives the span
                    self.assertIsNotNone(msg, "No span arrived")
                    self.assertIn("name", msg)
                    self.assertEqual(msg.get("name"), "chat.completions")

            asyncio.run(run())

        finally:
            proc.terminate()
            proc.wait()
            shutil.rmtree(temp_dir, ignore_errors=True)

    def test_014_null_origin_explicit_allowlist(self):
        """Verify that Origin: null is accepted when allowed origins config contains 'null'."""
        temp_dir = tempfile.mkdtemp(prefix="lemond_null_origin_")
        port = find_free_port()
        env = os.environ.copy()
        env.pop("LEMONADE_ADMIN_API_KEY", None)
        env["LEMONADE_API_KEY"] = API_KEY
        env["LEMONADE_ALLOWED_ORIGINS"] = "null"

        proc = subprocess.Popen(
            [self.lemond_bin, temp_dir, "--port", str(port)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )

        try:
            # Wait for startup
            ws_port = None
            for _ in range(START_ATTEMPTS):
                try:
                    res = requests.get(f"http://localhost:{port}/live", timeout=0.2)
                    if res.status_code == 200:
                        health = requests.get(
                            f"http://localhost:{port}/api/v1/health",
                            headers={"Authorization": f"Bearer {API_KEY}"},
                            timeout=0.5,
                        )
                        ws_port = health.json().get("websocket_port")
                        break
                except Exception:
                    pass
                time.sleep(0.05)

            self.assertIsNotNone(ws_port, "Failed to start server for null origin test")

            # Connect with Origin: null
            async def run():
                uri = f"ws://localhost:{ws_port}/logs/stream"
                async with websockets.connect(
                    uri,
                    subprotocols=auth_subprotocols(API_KEY),
                    origin="null",
                ) as ws:
                    await ws.send(json.dumps({"type": "logs.subscribe"}))
                    msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                    self.assertEqual(msg.get("type"), "logs.snapshot")

            asyncio.run(run())

        finally:
            proc.terminate()
            proc.wait()
            shutil.rmtree(temp_dir, ignore_errors=True)

    # --- messages of the wrong shape ------------------------------------------

    async def _assert_error_answers(self, ws, messages):
        for message in messages:
            with self.subTest(message=message):
                await ws.send(message)
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "error")
                self.assertEqual(msg["error"]["type"], "invalid_request_error")

    async def _check_wrong_shapes(self, port, subprotocols):
        """Every such message gets an error answer on the connection it came from."""
        not_an_object = ["5", '"text"', "[]", "null", "true", "1e999", "{", b'"\xff"']
        wrong_field = [
            {"type": 5},
            {"type": "auth", "token": 5},
            {"type": "auth", "api_key": []},
            {"type": "auth", "token": API_KEY, "client_session_id": 5},
        ]
        too_large = ['{"type": "auth", "a": 1e9999}']
        common = not_an_object + too_large + [json.dumps(m) for m in wrong_field]
        by_path = {
            "/logs/stream": [
                {"type": "logs.subscribe", "after_seq": "1"},
                {"type": "logs.subscribe", "after_seq": {}},
            ],
            "/spans/stream": [],
            "/realtime": [
                {"type": "session.update", "session": {"model": 5}},
                {
                    "type": "session.update",
                    "session": {"turn_detection": {"threshold": "high"}},
                },
                {"type": "input_audio_buffer.append", "audio": 5},
            ],
        }
        for path, messages in by_path.items():
            with self.subTest(path=path):
                async with websockets.connect(
                    f"ws://localhost:{port}{path}", subprotocols=subprotocols
                ) as ws:
                    if path == "/realtime":
                        msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                        self.assertEqual(msg.get("type"), "session.created")
                    await self._assert_error_answers(
                        ws, common + [json.dumps(m) for m in messages]
                    )
                    if path == "/logs/stream":
                        await ws.send(json.dumps({"type": "logs.subscribe"}))
                        # New log entries can arrive before the snapshot
                        for _ in range(100):
                            msg = json.loads(
                                await asyncio.wait_for(ws.recv(), timeout=3.0)
                            )
                            if msg.get("type") != "logs.entry":
                                break
                        self.assertEqual(msg.get("type"), "logs.snapshot")

        return common

    async def _check_rejected_session_update(self, port, subprotocols):
        """A session.update that gets an error leaves the session as it was."""

        async def update(ws, session):
            await ws.send(json.dumps({"type": "session.update", "session": session}))
            return json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))

        async with websockets.connect(
            f"ws://localhost:{port}/realtime", subprotocols=subprotocols
        ) as ws:
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
            self.assertEqual(msg.get("type"), "session.created")

            before = await update(ws, {"model": "first"})
            self.assertEqual(before.get("type"), "session.updated")
            self.assertEqual(before["session"]["model"], "first")

            rejected = {
                "model": "second",
                "turn_detection": {"threshold": 0.5, "silence_duration_ms": "long"},
            }
            msg = await update(ws, rejected)
            self.assertEqual(msg.get("type"), "error")

            self.assertEqual(await update(ws, {}), before)

    async def _check_rejected_auth_when_signed_in(self, port, token, other_token):
        """An auth message that gets an error leaves the sign-in and session id."""
        async with websockets.connect(f"ws://localhost:{port}/spans/stream") as ws:
            await ws.send(
                json.dumps({"type": "auth", "token": token, "client_session_id": "one"})
            )
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
            self.assertEqual(msg.get("type"), "auth.ok")

            wrong = {"type": "auth", "token": other_token, "client_session_id": 5}
            await self._assert_error_answers(ws, [json.dumps(wrong)])

            # A span of that sign-in and session still arrives
            headers = {"X-Client-Session-Id": "one"}
            if token:
                headers["Authorization"] = f"Bearer {token}"
            await asyncio.to_thread(
                requests.post,
                f"http://localhost:{port}/api/v1/chat/completions",
                json={"model": "nonexistent-model", "messages": []},
                headers=headers,
                timeout=5,
            )
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
            self.assertEqual(msg.get("name"), "chat.completions")

    async def _check_broken_catalog(self, port, temp_dir):
        """A failure in the server's own data gets a plain error or closes the connection."""
        path = os.path.join(temp_dir, "broken_catalog.json")
        with open(path, "w") as f:
            f.write("{")
        catalog = {"id": "broken", "path": path, "required": True}
        # The setting is applied, although this answer reports the broken file
        requests.post(
            f"http://localhost:{port}/internal/set",
            json={"model_catalogs": [catalog]},
            timeout=10,
        )

        uri = f"ws://localhost:{port}/realtime"
        # Setting up this connection needs the model name, so it is closed
        async with websockets.connect(
            f"{uri}?model=any", subprotocols=[APP_PROTOCOL]
        ) as ws:
            with self.assertRaises(websockets.ConnectionClosed):
                await asyncio.wait_for(ws.recv(), timeout=3.0)

        async with websockets.connect(uri, subprotocols=[APP_PROTOCOL]) as ws:
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
            self.assertEqual(msg.get("type"), "session.created")
            update = {"type": "session.update", "session": {"model": "any"}}
            await ws.send(json.dumps(update))
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
            self.assertEqual(msg.get("type"), "error")
            self.assertEqual(
                msg["error"],
                {"message": "Internal server error", "type": "server_error"},
            )

    def test_015_wrong_shape_gets_error_with_key(self):
        """With a key: an error answer, before and after authentication."""

        async def run():
            common = await self._check_wrong_shapes(
                self.port, auth_subprotocols(API_KEY)
            )

            async with websockets.connect(
                f"ws://localhost:{self.port}/spans/stream"
            ) as ws:
                await self._assert_error_answers(ws, common)

                # None of them authenticated the connection
                await ws.send(json.dumps({"type": "x"}))
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertIn("Unauthorized", msg["error"]["message"])

                await ws.send(json.dumps({"type": "auth", "token": API_KEY}))
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                self.assertEqual(msg.get("type"), "auth.ok")

            await self._check_rejected_auth_when_signed_in(self.port, API_KEY, API_KEY)
            await self._check_rejected_session_update(
                self.port, auth_subprotocols(API_KEY)
            )

        asyncio.run(run())

    async def _check_nesting_limit(
        self, port, subprotocols, answers=UNKNOWN_TYPE_ANSWERS
    ):
        """257 levels get an error that names the limit; 256 levels are read."""

        async def answer(ws, levels):
            arrays = levels - 1
            await ws.send('{"type": "x", "a": ' + "[" * arrays + "]" * arrays + "}")
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
            self.assertEqual(msg.get("type"), "error")
            self.assertEqual(msg["error"]["type"], "invalid_request_error")
            return msg["error"]["message"]

        for path, answer_when_read in answers.items():
            with self.subTest(path=path):
                async with websockets.connect(
                    f"ws://localhost:{port}{path}", subprotocols=subprotocols
                ) as ws:
                    if path == "/realtime":
                        msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
                        self.assertEqual(msg.get("type"), "session.created")
                    limit = "JSON must not nest deeper than 256 levels"
                    self.assertIn(limit, await answer(ws, 257))
                    self.assertIn(answer_when_read, await answer(ws, 256))

    def test_016_wrong_shape_gets_error_without_key(self):
        """Without a key: an error answer on every path."""
        temp_dir = tempfile.mkdtemp(prefix="lemond_no_key_")
        port = find_free_port()
        env = os.environ.copy()
        env.pop("LEMONADE_API_KEY", None)
        env.pop("LEMONADE_ADMIN_API_KEY", None)

        proc = subprocess.Popen(
            [self.lemond_bin, temp_dir, "--port", str(port)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )

        try:
            for _ in range(START_ATTEMPTS):
                try:
                    if requests.get(f"http://localhost:{port}/live", timeout=0.2).ok:
                        break
                except Exception:
                    pass
                time.sleep(0.05)
            else:
                self.fail("Failed to start server without a key")

            asyncio.run(self._check_wrong_shapes(port, [APP_PROTOCOL]))
            for token, other_token in (("", "two"), ("one", "two")):
                asyncio.run(
                    self._check_rejected_auth_when_signed_in(port, token, other_token)
                )
            asyncio.run(self._check_rejected_session_update(port, [APP_PROTOCOL]))
            asyncio.run(self._check_nesting_limit(port, [APP_PROTOCOL]))
            asyncio.run(self._check_broken_catalog(port, temp_dir))
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()

            shutil.rmtree(temp_dir, ignore_errors=True)

    def test_017_nesting_limit_with_key(self):
        """With a key: the same limit on every path, and before signing in."""
        asyncio.run(self._check_nesting_limit(self.port, auth_subprotocols(API_KEY)))
        before_sign_in = {"/spans/stream": "Unauthorized"}
        asyncio.run(
            self._check_nesting_limit(self.port, [APP_PROTOCOL], before_sign_in)
        )


if __name__ == "__main__":
    unittest.main()
