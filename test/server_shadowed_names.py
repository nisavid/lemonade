#!/usr/bin/env python3
"""HTTP tests for a built-in model whose bare name a user model also has.

`X` then names `user.X`, and only `builtin.X` names the built-in, while the server stores
the built-in under the key `X`. A route that reads that key as a name acts on the wrong
model. No inference and no internet access; the setup is that of test/server_pins.py.

Usage:
    python test/server_shadowed_names.py --server-binary /path/to/lemond
"""

import argparse
import contextlib
import json
from pathlib import Path
import tempfile
import unittest

import server_pins
from utils.test_models import ENDPOINT_TEST_MODEL

BUILTIN = f"builtin.{ENDPOINT_TEST_MODEL}"
USER = f"user.{ENDPOINT_TEST_MODEL}"
OMNI = "LMX-Omni-5.5B-Lite"
REGISTRY = Path(__file__).resolve().parents[1] / "src/cpp/resources/server_models.json"


class Lemond(server_pins.Lemond):
    """A lemond whose only downloaded model is the built-in."""

    def __init__(self, root, **config):
        super().__init__(root, extra_models_dir="", **config)
        checkpoint = json.loads(REGISTRY.read_text())[ENDPOINT_TEST_MODEL]["checkpoint"]
        repository, _, filename = checkpoint.partition(":")
        self.cache_file(repository, filename, server_pins.GGUF_STUB)
        binding = self.bindings[f"user.{server_pins.CACHED}"]
        self.bindings.update({ENDPOINT_TEST_MODEL: binding, USER: binding})
        self.save_bindings()

    def cache_file(self, repository, filename, content):
        folder = self.root / "hf" / f"models--{repository.replace('/', '--')}"
        snapshot = folder / "snapshots" / "0123456789abcdef"
        snapshot.mkdir(parents=True)
        (folder / "refs").mkdir()
        (folder / "refs" / "main").write_text(snapshot.name)
        (snapshot / filename).write_bytes(content)

    def save_bindings(self):
        settings = self.saved_config()
        settings["llamacpp"]["model_executables"] = self.bindings
        self.config_path.write_text(json.dumps(settings))

    def register(self, model_name, **entry):
        body = {"model_name": model_name, **entry}
        status, answer = self.request("POST", "/v1/models/register", body)
        if status != 200:
            raise AssertionError(
                f"Registering {model_name} returned {status}: {answer}"
            )

    def register_user_model(self, checkpoint):
        self.register(USER, recipe="llamacpp", checkpoint=checkpoint)

    def saved_options(self):
        path = self.config_path.with_name("recipe_options.json")
        return json.loads(path.read_text()) if path.exists() else {}


@contextlib.contextmanager
def lemond(prepare=None, **config):
    with tempfile.TemporaryDirectory(prefix="lemonade-shadowed-") as root:
        server = Lemond(root, **config)
        if prepare:
            prepare(server)
        try:
            server.start()
            yield server
        finally:
            server.stop()


def bind_to_different_backends(server):
    binding = server.bindings[USER]
    server.bindings[USER] = {**binding, "backend": "vulkan"}
    server.save_bindings()


class ShadowedNameTests(unittest.TestCase):
    def call_mcp_tool(self, server, name):
        arguments = {"messages": [{"role": "user", "content": "hello"}]}
        call = {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {"name": name, "arguments": arguments},
        }
        status, body = server.request("POST", "/mcp", call)
        self.assertEqual(status, 200, body)
        self.assertFalse(body["result"]["isError"], body)

    def test_pinning_the_builtin_does_not_pin_the_loaded_user_model(self):
        with lemond() as server:
            server.register_user_model("acme/cached:cached.gguf")
            status, body = server.request("POST", "/v1/load", {"model_name": USER})
            self.assertEqual(status, 200, body)

            status, body = server.request("POST", "/v1/pins", {"model_name": BUILTIN})
            self.assertEqual(status, 400, body)
            self.assertEqual(body["error"]["code"], "model_not_loaded_or_loading")
            self.assertEqual(server.saved_pins(), [])
            self.assertFalse(server.loaded(ENDPOINT_TEST_MODEL)["pinned"])

    def test_pinned_builtin_reports_its_failed_load(self):
        def break_builtin(server):
            missing = {"executable": str(server.root / "missing"), "backend": "cpu"}
            server.bindings[ENDPOINT_TEST_MODEL] = missing
            server.save_bindings()

        with lemond(break_builtin, pinned_models=[ENDPOINT_TEST_MODEL]) as server:
            server.register_user_model("acme/cached:cached.gguf")
            status, body = server.request("POST", "/v1/load", {"model_name": BUILTIN})
            self.assertNotEqual(status, 200, body)
            pin = server.pins()[BUILTIN]
            self.assertIn(str(server.root / "missing"), pin["load_error"] or "")

    def test_mcp_chat_picks_the_downloaded_builtin(self):
        with lemond() as server:
            server.register_user_model("acme/absent:absent.gguf")
            self.call_mcp_tool(server, "lemonade_chat")
            self.assertIsNotNone(server.loaded(BUILTIN))

    def test_mcp_omni_picks_the_downloaded_builtin(self):
        parts = {
            "model_name": OMNI,
            "recipe": "collection.omni",
            "components": [ENDPOINT_TEST_MODEL],
            "models": [],
        }

        def cache_builtin_collection(server):
            repository = f"lemonade-sdk/{OMNI}"
            server.cache_file(repository, "collection.json", json.dumps(parts).encode())
            server.bindings["user.Absent"] = server.bindings[USER]
            server.save_bindings()

        with lemond(cache_builtin_collection) as server:
            server.register(
                "user.Absent", recipe="llamacpp", checkpoint="acme/absent:absent.gguf"
            )
            server.register(
                f"user.{OMNI}", recipe="collection.omni", components=["user.Absent"]
            )
            self.call_mcp_tool(server, "lemonade_omni")
            self.assertIsNotNone(server.loaded(ENDPOINT_TEST_MODEL))

    def test_saved_options_stay_with_the_builtin(self):
        with lemond(bind_to_different_backends) as server:
            server.register_user_model("acme/cached:cached.gguf")
            alias = {"alias": "al", "target": BUILTIN}
            status, body = server.request("POST", "/internal/aliases", alias)
            self.assertEqual(status, 200, body)

            for name in (BUILTIN, "al"):
                with self.subTest(name=name):
                    path = f"/v1/models/{name}/options"
                    status, body = server.request(
                        "POST", path, {"llamacpp_backend": "vulkan"}
                    )
                    self.assertEqual(status, 400, body)
                    self.assertEqual(server.saved_options(), {})

                    cpu = {"llamacpp_backend": "cpu"}
                    status, body = server.request("POST", path, cpu)
                    self.assertEqual(status, 200, body)
                    self.assertEqual(server.saved_options(), {BUILTIN: cpu})
                    self.assertEqual(server.request("GET", path)[1]["saved"], cpu)
                    _, body = server.request("GET", f"/v1/models/{USER}/options")
                    self.assertEqual(body["saved"], {})

                    status, body = server.request("DELETE", path)
                    self.assertEqual(status, 200, body)
                    self.assertEqual(server.saved_options(), {})


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--server-binary", default=server_pins.SERVER_BINARY)
    args, remaining = parser.parse_known_args()
    server_pins.SERVER_BINARY = args.server_binary
    unittest.main(argv=[__file__, *remaining])
