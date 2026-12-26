#!/usr/bin/env python3
"""HTTP tests for persistent model pins. No inference and no internet access.

Each test starts its own offline lemond with temporary folders and a free port. The
models are stub GGUF files, and a mock llama-server answers for the backend.

test/server_pinning.py covers pins with real models.

Usage:
    python test/server_pins.py --server-binary /path/to/lemond
"""

import argparse
import contextlib
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request

from utils.test_models import get_default_lemond_binary

SERVER_BINARY = get_default_lemond_binary()
PREFIXES = ("/api/v0", "/api/v1", "/v0", "/v1")
# The API answers with these names; config.json holds them with a source prefix.
ALPHA = "alpha"
BETA = "beta"
CACHED = "Cached"
GGUF_STUB = b"GGUF" + struct.pack("<IQQ", 3, 0, 0)

# The file named by MOCK_FAIL_CHAT makes every chat request fail while it exists.
MOCK_LLAMA_SERVER = """#!{python}
import json, os, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

if "--version" in sys.argv or "--help" in sys.argv:
    print("version: 9999 (mock)")
    sys.exit(0)


class Handler(BaseHTTPRequestHandler):
    def reply(self, status, payload):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply(200 if self.path == "/health" else 404, {{"status": "ok"}})

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if os.path.exists(os.environ["MOCK_FAIL_CHAT"]):
            self.reply(500, {{"error": {{"message": "mock backend failure"}}}})
            return
        message = {{"role": "assistant", "content": "mock reply"}}
        choice = {{"index": 0, "message": message, "finish_reason": "stop"}}
        self.reply(200, {{"id": "mock", "object": "chat.completion", "choices": [choice]}})

    def log_message(self, *args):
        pass


port = int(sys.argv[sys.argv.index("--port") + 1])
ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
"""


class Lemond:
    """One lemond over folders that outlive it, so a test can restart it."""

    def __init__(self, root, **config):
        self.root = Path(root)
        self.config_path = self.root / "config" / "config.json"
        self.fail_chat = self.root / "fail-chat"
        self.proc = None
        for name in ("config", "cache", "models", "home", "runtime"):
            (self.root / name).mkdir()
        (self.root / "runtime").chmod(0o700)
        for name in ("alpha", "beta"):
            (self.root / "models" / f"{name}.gguf").write_bytes(GGUF_STUB)
        self.cache_model()
        executable = self.root / "mock-llama-server"
        executable.write_text(MOCK_LLAMA_SERVER.format(python=sys.executable))
        executable.chmod(0o755)
        binding = {"executable": str(executable), "backend": "cpu"}
        self.bindings = {f"extra.{ALPHA}": binding, f"extra.{BETA}": binding}
        self.bindings[f"user.{CACHED}"] = binding
        settings = {
            "extra_models_dir": str(self.root / "models"),
            "max_loaded_models": 4,
            "no_fetch_executables": True,
            "offline": True,
            "llamacpp": {"model_executables": self.bindings},
            **config,
        }
        self.config_path.write_text(json.dumps(settings))
        self.env = {
            name: value
            for name, value in os.environ.items()
            if not name.startswith(("LEMONADE_", "HF_"))
            and name not in ("CACHE_DIRECTORY", "STATE_DIRECTORY")
        }
        self.env.update(
            HOME=str(self.root / "home"),
            XDG_RUNTIME_DIR=str(self.root / "runtime"),
            HF_HUB_CACHE=str(self.root / "hf"),
            LEMONADE_LLAMACPP_BINDINGS_DIR=str(self.root / "no-bindings"),
            MOCK_FAIL_CHAT=str(self.fail_chat),
        )

    def cache_model(self):
        """Put the repository acme/cached in the Hugging Face cache."""
        repository = self.root / "hf" / "models--acme--cached"
        snapshot = repository / "snapshots" / "0123456789abcdef"
        snapshot.mkdir(parents=True, exist_ok=True)
        (repository / "refs").mkdir(exist_ok=True)
        (repository / "refs" / "main").write_text(snapshot.name)
        (snapshot / "cached.gguf").write_bytes(GGUF_STUB)

    def start(self):
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
        command = [SERVER_BINARY, str(self.root / "cache"), str(self.root / "config")]
        command += ["--port", str(self.port), "--host", "127.0.0.1", "--no-broadcast"]
        with open(self.root / "server.log", "ab") as log:
            self.proc = subprocess.Popen(
                command, env=self.env, stdout=log, stderr=subprocess.STDOUT
            )
        self.wait_for(self.is_live, "lemond to answer")

    def stop(self):
        if self.proc is None or self.proc.poll() is not None:
            return
        self.proc.terminate()
        try:
            self.proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()

    def is_live(self):
        if self.proc.poll() is not None:
            raise RuntimeError(f"lemond exited early:\n{self.log_tail()}")
        try:
            return self.request("GET", "/live")[0] == 200
        except OSError:
            return False

    def log_tail(self):
        return (self.root / "server.log").read_text(errors="replace")[-4000:]

    def wait_for(self, condition, what, timeout=30):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            result = condition()
            if result:
                return result
            time.sleep(0.1)
        raise AssertionError(f"Timed out waiting for {what}:\n{self.log_tail()}")

    def request(self, method, path, body=None):
        request = urllib.request.Request(
            f"http://127.0.0.1:{self.port}{path}",
            data=None if body is None else json.dumps(body).encode(),
            headers={"Content-Type": "application/json"},
            method=method,
        )
        try:
            response = urllib.request.urlopen(request, timeout=60)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            text = response.read().decode()
        try:
            return response.status, json.loads(text)
        except ValueError:
            return response.status, text

    def pins(self, prefix="/v1"):
        status, body = self.request("GET", f"{prefix}/pins")
        if status != 200:
            raise AssertionError(f"GET {prefix}/pins returned {status}: {body}")
        return {pin["model_name"]: pin for pin in body["data"]}

    def loaded(self, model_name):
        """The /health entry of a loaded model, or None."""
        _, body = self.request("GET", "/v1/health")
        for entry in body["all_models_loaded"]:
            if entry["model_name"] == model_name and entry.get("loaded", True):
                return entry
        return None

    def saved_config(self):
        return json.loads(self.config_path.read_text())

    def saved_pins(self):
        names = self.saved_config().get("pinned_models", [])
        return [name.removeprefix("extra.") for name in names]


@contextlib.contextmanager
def lemond(**config):
    with tempfile.TemporaryDirectory(prefix="lemonade-pins-") as root:
        server = Lemond(root, **config)
        try:
            server.start()
            yield server
        finally:
            server.stop()


class PersistentPinTests(unittest.TestCase):
    def assert_ok(self, answer):
        status, body = answer
        self.assertEqual(status, 200, body)
        return body

    def load(self, server, model_name, **options):
        self.assert_ok(
            server.request("POST", "/v1/load", {"model_name": model_name, **options})
        )
        return server.loaded(model_name)

    def pin(self, server, model_name):
        self.assert_ok(server.request("POST", "/v1/pins", {"model_name": model_name}))

    def test_pin_round_trip_on_every_prefix(self):
        with lemond() as server:
            before = self.load(server, ALPHA)
            self.assertFalse(before["pinned"])
            for prefix in PREFIXES:
                with self.subTest(prefix=prefix):
                    body = {"model_name": ALPHA}
                    self.assert_ok(server.request("POST", f"{prefix}/pins", body))
                    expected = {
                        "model_name": ALPHA,
                        "loaded": True,
                        "load_error": None,
                    }
                    self.assertEqual(server.pins(prefix), {ALPHA: expected})
                    self.assertTrue(server.loaded(ALPHA)["pinned"])
                    self.assertEqual(server.saved_pins(), [ALPHA])

                    self.assert_ok(server.request("DELETE", f"{prefix}/pins/{ALPHA}"))
                    self.assertEqual(server.pins(prefix), {})
                    self.assertEqual(server.saved_pins(), [])
                    after = server.loaded(ALPHA)
                    self.assertFalse(after["pinned"])
                    self.assertEqual(after["pid"], before["pid"])

    def test_only_a_running_model_can_be_pinned(self):
        with lemond() as server:
            status, _ = server.request("POST", "/v1/pins", {"model_name": "no-such"})
            self.assertEqual(status, 404)

            status, body = server.request("POST", "/v1/pins", {"model_name": ALPHA})
            self.assertEqual(status, 400, body)
            self.assertEqual(body["error"]["code"], "model_not_loaded_or_loading")

            collection = {
                "model_name": "user.Kit",
                "recipe": "collection.omni",
                "components": [ALPHA],
            }
            self.assert_ok(server.request("POST", "/v1/models/register", collection))
            status, body = server.request(
                "POST", "/v1/pins", {"model_name": "user.Kit"}
            )
            self.assertEqual(status, 400, body)

            self.assertEqual(server.pins(), {})
            self.assertEqual(server.saved_pins(), [])

    def test_pins_are_restored_at_every_start(self):
        with lemond(pinned_models=[f"extra.{ALPHA}"]) as server:
            for run in ("first start", "restart"):
                with self.subTest(run=run):
                    entry = server.wait_for(
                        lambda: server.loaded(ALPHA), "the pinned model to load"
                    )
                    self.assertTrue(entry["pinned"])
                    self.assertIsNone(server.loaded(BETA))
                    pin = server.pins()[ALPHA]
                    self.assertTrue(pin["loaded"])
                    self.assertIsNone(pin["load_error"])
                    self.assertEqual(server.saved_pins(), [ALPHA])
                server.stop()
                server.start()

    def test_missing_model_reports_its_error_and_can_be_unpinned(self):
        name = "org/model:Q4_K_M"
        with lemond(pinned_models=[name, f"extra.{ALPHA}"]) as server:
            server.wait_for(lambda: server.loaded(ALPHA), "the other pin to load")
            pin = server.pins()[name]
            self.assertFalse(pin["loaded"])
            self.assertIn(name, pin["load_error"])

            quoted = urllib.parse.quote(name, safe="")
            self.assert_ok(server.request("DELETE", f"/v1/pins/{quoted}"))
            self.assertEqual(list(server.pins()), [ALPHA])
            self.assertEqual(server.saved_pins(), [ALPHA])

    def test_pinned_model_is_never_displaced(self):
        with lemond(max_loaded_models=1) as server:
            before = self.load(server, ALPHA)
            self.pin(server, ALPHA)
            status, body = server.request("POST", "/v1/load", {"model_name": BETA})
            self.assertEqual(status, 409, body)
            self.assertEqual(body["error"]["code"], "slots_pinned_error")
            self.assertEqual(server.loaded(ALPHA)["pid"], before["pid"])
            self.assertIsNone(server.loaded(BETA))

            self.assert_ok(server.request("DELETE", f"/v1/pins/{ALPHA}"))
            self.load(server, BETA)
            self.assertIsNone(server.loaded(ALPHA))

    def test_concurrent_writes_keep_pins_and_bindings(self):
        with lemond() as server:
            self.load(server, ALPHA)
            self.load(server, BETA)
            failures = []

            def repeat(*requests):
                for _ in range(15):
                    for request in requests:
                        status, body = server.request(*request)
                        if status != 200:
                            failures.append((request, status, body))

            writers = [
                (("POST", "/v1/pins", {"model_name": ALPHA}),),
                (
                    ("DELETE", f"/v1/pins/{BETA}"),
                    ("POST", "/v1/pins", {"model_name": BETA}),
                ),
                (
                    ("POST", "/internal/set", {"global_timeout": 700}),
                    ("POST", "/internal/set", {"global_timeout": 701}),
                ),
            ]
            threads = [threading.Thread(target=repeat, args=w) for w in writers]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()

            self.assertEqual(failures, [])
            saved = server.saved_config()
            self.assertEqual(sorted(server.saved_pins()), [ALPHA, BETA])
            self.assertEqual(saved["global_timeout"], 701)
            self.assertEqual(saved["llamacpp"]["model_executables"], server.bindings)

    def test_deleting_a_model_removes_its_pin(self):
        with lemond() as server:
            for method, path, key in (
                ("POST", "/v1/delete", "model_name"),
                ("DELETE", "/api/delete", "model"),
            ):
                with self.subTest(path=path):
                    server.cache_model()
                    definition = {
                        "model_name": f"user.{CACHED}",
                        "recipe": "llamacpp",
                        "checkpoint": "acme/cached:cached.gguf",
                    }
                    self.assert_ok(
                        server.request("POST", "/v1/models/register", definition)
                    )
                    self.load(server, CACHED)
                    self.pin(server, CACHED)
                    self.assertIn(CACHED, server.pins())

                    self.assert_ok(server.request(method, path, {key: CACHED}))
                    self.assertEqual(server.pins(), {})
                    self.assertIsNone(server.loaded(CACHED))
                    self.assertEqual(server.saved_pins(), [])

    def test_ollama_chat_restarts_a_killed_backend_with_its_pin(self):
        with lemond() as server:
            chat = {
                "model": ALPHA,
                "stream": False,
                "messages": [{"role": "user", "content": "hello"}],
            }
            self.assert_ok(server.request("POST", "/api/chat", chat))
            self.pin(server, ALPHA)
            before = server.loaded(ALPHA)
            os.kill(before["pid"], signal.SIGKILL)

            def answered():
                return server.request("POST", "/api/chat", chat)[0] == 200

            server.wait_for(answered, "the backend to restart")
            after = server.loaded(ALPHA)
            self.assertNotEqual(after["pid"], before["pid"])
            self.assertTrue(after["pinned"])

    def test_failed_collection_stream_ends_with_done(self):
        with lemond() as server:
            collection = {
                "model_name": "user.Kit",
                "recipe": "collection.omni",
                "components": [ALPHA],
            }
            self.assert_ok(server.request("POST", "/v1/models/register", collection))
            server.fail_chat.touch()
            body = {
                "model": "user.Kit",
                "stream": True,
                "messages": [{"role": "user", "content": "hello"}],
            }
            text = self.assert_ok(
                server.request("POST", "/v1/chat/completions", body)
            ).strip()
            self.assertIn("mock backend failure", text)
            self.assertTrue(text.endswith("data: [DONE]"), text)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--server-binary", default=SERVER_BINARY)
    args, remaining = parser.parse_known_args()
    SERVER_BINARY = args.server_binary
    unittest.main(argv=[__file__, *remaining])
