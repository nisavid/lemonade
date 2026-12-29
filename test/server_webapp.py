"""
Regression tests for the web app page and the /web-app/ static asset route.

Tests the path-traversal security fix:
- Normal assets return 200
- Encoded traversal attempts are rejected with 403
- Nonexistent assets return 404
- Windows validation note (string-prefix check was broken on Windows)

Tests the web app page's security headers and per-response nonce.

Requires a running server (started by the installer or manually).
No inference backends are needed.

Usage:
    python server_webapp.py
"""

import base64
import hashlib
import html
import os
import re
import sys
import unittest
from urllib.parse import quote

import requests

from utils.server_base import (
    ServerTestBase,
    _auth_headers,
    run_server_tests,
    parse_args,
    PORT,
    TIMEOUT_DEFAULT,
)


class WebAppAssetTests(ServerTestBase):
    """Tests for web-app static asset serving and path-traversal prevention."""

    additional_server_args = []

    @classmethod
    def setUpClass(cls):
        """Verify server is reachable. Do NOT pull any models."""
        super().setUpClass()

    def _is_webapp_available(self):
        """Check if the server has a web-app directory compiled in."""
        resp = requests.get(f"http://localhost:{PORT}/", timeout=TIMEOUT_DEFAULT)
        return resp.status_code == 200 and "<!doctype" in resp.text[:4096].lower()

    def test_001_normal_js_asset_returns_200(self):
        """A normal web-app JS asset should return 200."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        # renderer.bundle.js is a standard web-app asset
        resp = requests.get(
            f"http://localhost:{PORT}/renderer.bundle.js", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(resp.status_code, 200)
        self.assertIn("text/javascript", resp.headers.get("Content-Type", ""))
        self.assertGreater(
            len(resp.content), 0, "renderer.bundle.js should not be empty"
        )
        print("[OK] renderer.bundle.js returned 200 with correct content-type")

    def test_002_web_app_prefix_asset_returns_200(self):
        """A /web-app/ prefixed asset should return 200 (backwards compat)."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        resp = requests.get(
            f"http://localhost:{PORT}/web-app/renderer.bundle.js",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp.status_code, 200)
        self.assertGreater(len(resp.content), 0)
        print("[OK] /web-app/ prefixed path returned 200")

    def test_003_url_encoded_traversal_rejected(self):
        """
        URL-encoded path traversal (..%2f) should return 403 specifically.

        Uses backend_versions.json as a known existing file outside web-app.
        If the traversal check is broken, this would return 200 with the file content.
        """
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        # Try to access src/cpp/resources/backend_versions.json via traversal
        # From web-app directory: ../../resources/backend_versions.json
        # %2f = /, %2e = .
        resp = requests.get(
            f"http://localhost:{PORT}/web-app/..%2f..%2fresources%2fbackend_versions.json",
            timeout=TIMEOUT_DEFAULT,
        )
        # Must return 403 Forbidden, not 200 (file leaked) or 404 (file not found)
        self.assertEqual(
            resp.status_code,
            403,
            f"Encoded traversal to existing file should return 403, got {resp.status_code}",
        )
        print("[OK] URL-encoded traversal to backend_versions.json returned 403")

        # The answer for a file outside web-app does not depend on whether it exists.
        rooted = os.path.splitdrive(os.path.abspath(__file__))[1]
        for path in (
            "..%2f..%2fresources%2fnonexistent-file-xyz123.json",
            quote(rooted, safe=""),
            quote(rooted + ".nonexistent", safe=""),
        ):
            with self.subTest(path=path):
                resp = requests.get(
                    f"http://localhost:{PORT}/web-app/{path}", timeout=TIMEOUT_DEFAULT
                )
                self.assertEqual(resp.status_code, 403)
        print("[OK] Names outside web-app returned 403")

    def test_004_double_encoded_traversal_rejected(self):
        """Double-encoded traversal should be rejected with 403."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        # %252e = %2e (literal %2e), %252f = %2f (literal %2f)
        # Some proxies double-decode, so this tests defense-in-depth
        resp = requests.get(
            f"http://localhost:{PORT}/web-app/%252e%252e%252f%252e%252e%252fetc%252fpasswd",
            timeout=TIMEOUT_DEFAULT,
        )
        # This should either be 403 (traversal blocked) or 404 (file not found)
        # It should NOT be 200 (file leaked)
        self.assertNotEqual(
            resp.status_code, 200, "Double-encoded traversal should not return 200"
        )
        print(f"[OK] Double-encoded traversal returned {resp.status_code} (not 200)")

    def test_005_backslash_traversal_rejected(self):
        """Backslash-based traversal should be rejected with 403 on all platforms."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        # Some clients send backslashes as path separators
        resp = requests.get(
            f"http://localhost:{PORT}/web-app/..%5c..%5c..%5cetc%5cpasswd",
            timeout=TIMEOUT_DEFAULT,
        )
        # Should be 403 (traversal blocked) or 404 (not found)
        self.assertNotEqual(
            resp.status_code, 200, "Backslash traversal should not return 200"
        )
        print(f"[OK] Backslash traversal returned {resp.status_code} (not 200)")

    def test_006_nonexistent_asset_returns_404(self):
        """A nonexistent asset should return 404."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        resp = requests.get(
            f"http://localhost:{PORT}/nonexistent-file-xyz123.js",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp.status_code, 404)
        print("[OK] Nonexistent asset returned 404")

    def test_007_legitimate_filename_with_dots_allowed(self):
        """
        Legitimate filenames containing ".." as a substring should be allowed.

        This verifies we're checking path components, not substring matching.
        The old implementation using rel_str.find("..") would incorrectly
        reject filenames like "my..test..file.js".
        """
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        resp = requests.get(
            f"http://localhost:{PORT}/web-app/my..test..file.js",
            timeout=TIMEOUT_DEFAULT,
        )
        # Should return 404 (file doesn't exist), not 403 (forbidden)
        self.assertEqual(
            resp.status_code,
            404,
            f"Filename with .. substring should return 404 (not found), not 403 (forbidden). Got {resp.status_code}",
        )
        print("[OK] Filename with .. substring returned 404 (not 403)")

    def test_008_windows_validation_note(self):
        """
        Windows path-separator validation note.

        The old string-prefix check compared candidate.string() against
        base.string() + "/" which is broken on Windows because
        std::filesystem::path::string() uses backslashes (e.g.
        C:\\web-app\\renderer.bundle.js won't start with C:\\web-app/).

        The fix uses std::filesystem::relative(candidate, base) which
        is platform-agnostic and works correctly on Windows, Linux, and macOS.

        Windows validation checklist (run manually on a Windows build):
        1. Build with: cmake --build --preset windows --target web-app
        2. Start lemond
        3. Verify: curl http://localhost:13305/renderer.bundle.js -> 200
        4. Verify: curl http://localhost:13305/web-app/..%2f..%2f..%2fetc%2fpasswd -> 403
        5. Verify: curl http://localhost:13305/nonexistent.js -> 404
        """
        self.skipTest("Windows validation must be done manually on a Windows build")

    def _get_page(self, path):
        """Fetch a page of the web app and return its body and parsed policy."""
        resp = requests.get(f"http://localhost:{PORT}{path}", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(resp.status_code, 200)
        self.assertIn("text/html", resp.headers.get("Content-Type", ""))
        self.assertEqual(resp.headers.get("X-Content-Type-Options"), "nosniff")
        self.assertIn("no-store", resp.headers.get("Cache-Control", ""))
        directives = [
            directive.split()
            for directive in resp.headers["Content-Security-Policy"].split(";")
        ]
        return resp.text, {name: sources for name, *sources in directives}

    def test_009_every_page_route_sends_policy_with_fresh_nonce(self):
        """Each HTML route sends the policy, and its nonce is on every inline script."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        nonces = set()
        paths = [
            "/",
            "/",
            "/web-app",
            "/web-app/",
            "/web-app/index.html",
            "/index.html",
            "/app",
            "/client/route?q=%3Cscript%3E",
        ]
        for path in paths:
            with self.subTest(path=path):
                body, policy = self._get_page(path)
                page_nonces = [
                    source[len("'nonce-") : -1]
                    for source in policy["script-src"]
                    if source.startswith("'nonce-")
                ]
                self.assertEqual(len(page_nonces), 1)
                self.assertGreaterEqual(len(base64.b64decode(page_nonces[0])), 16)
                self.assertNotIn(page_nonces[0], nonces)
                nonces.add(page_nonces[0])

                self.assertIn("window.api = {", body)
                inline = [
                    tag
                    for tag in re.findall(r"<script\b[^>]*>", body, re.IGNORECASE)
                    if " src=" not in tag
                ]
                self.assertEqual(set(inline), {f'<script nonce="{page_nonces[0]}">'})

                self.assertNotIn("'unsafe-inline'", policy["script-src"])
                self.assertNotIn("'unsafe-eval'", policy["script-src"])
                self.assertEqual(policy["worker-src"], ["'self'"])
                for name in (
                    "object-src",
                    "base-uri",
                    "form-action",
                    "frame-src",
                    "frame-ancestors",
                ):
                    self.assertEqual(policy[name], ["'none'"], name)
        print("[OK] Every page route sends the policy with its own nonce")

    def test_010_policy_hash_matches_inline_event_handlers(self):
        """The policy allows exactly the inline event handlers that the page has."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        body, policy = self._get_page("/")
        tags = "".join(re.findall(r"<(?!script|style)[a-z][^>]*>", body, re.IGNORECASE))
        handlers = re.findall(r"""\son[a-z]+=("[^"]*"|'[^']*')""", tags, re.IGNORECASE)
        hashes = {
            "'sha256-"
            + base64.b64encode(
                hashlib.sha256(html.unescape(handler[1:-1]).encode()).digest()
            ).decode()
            + "'"
            for handler in handlers
        }
        self.assertTrue(hashes)
        self.assertEqual(
            {s for s in policy["script-src"] if s.startswith("'sha256-")}, hashes
        )
        print("[OK] Policy hashes match the page's inline event handlers")

    def test_011_policy_is_not_sent_with_other_responses(self):
        """API responses, errors, and plain assets do not carry the page's policy."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        self._get_page("/")
        for path in (
            "/api/v1/health",
            "/v1/models",
            "/v1/docs",
            "/live",
            "/api/v1/nonexistent",
            "/nonexistent-file-xyz123.js",
            "/web-app/nonexistent.html",
            "/renderer.bundle.js",
        ):
            with self.subTest(path=path):
                resp = requests.get(
                    f"http://localhost:{PORT}{path}", timeout=TIMEOUT_DEFAULT
                )
                self.assertNotIn("Content-Security-Policy", resp.headers)
        print("[OK] Other responses do not carry the page's policy")

    def test_012_page_headers_do_not_depend_on_the_file_name(self):
        """Every name that returns the page's file returns it with its headers."""
        if not self._is_webapp_available():
            self.skipTest("Web app not available on this server")

        for path in (
            "/web-app/index.HTML",
            "/web-app/index.html.",
            "/web-app/index.html%20",
            "/web-app/.%2f",
        ):
            with self.subTest(path=path):
                resp = requests.get(
                    f"http://localhost:{PORT}{path}", timeout=TIMEOUT_DEFAULT
                )
                if resp.status_code == 200:
                    self._get_page(path)
                else:
                    self.assertEqual(resp.status_code, 404)

        for path in (
            "/index.html%00.js",
            "/web-app/index.html%00.js",
            "/web-app/index.html::$DATA",
            "/web-app/missing/..%2findex.html",
        ):
            with self.subTest(path=path):
                resp = requests.get(
                    f"http://localhost:{PORT}{path}", timeout=TIMEOUT_DEFAULT
                )
                self.assertEqual(resp.status_code, 403)
        print("[OK] The page has its headers under every name")

    def test_013_unknown_path_that_is_not_utf8_returns_404(self):
        """An unknown path that is not valid UTF-8 gets a JSON 404 that shows U+FFFD."""
        for path, shown in (
            ("/a/%ff.js", "/a/\ufffd.js"),
            ("/api/v1/%ff", "/api/v1/\ufffd"),
        ):
            with self.subTest(path=path):
                resp = requests.get(
                    f"http://localhost:{PORT}{path}",
                    headers=_auth_headers(),
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(resp.status_code, 404)
                self.assertEqual(resp.json()["error"]["path"], shown)


def main():
    parse_args()
    run_server_tests(
        WebAppAssetTests,
        description="WEB APP ASSET & SECURITY TESTS",
    )


if __name__ == "__main__":
    main()
