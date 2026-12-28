import re
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
ARCHIVE_PLATFORM_DIR = REPO_ROOT / "src/cpp/server/utils/platform"
SHELL_CALL = re.compile(r"\b(?:system|popen|_popen|run_command)\s*\(")


def _function_body(source: str, name: str) -> str:
    match = re.search(rf"bool {name}\b[^\{{]*\{{", source)
    if not match:
        raise AssertionError(f"{name} not found")

    depth = 0
    for index in range(match.end() - 1, len(source)):
        char = source[index]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return source[match.end() : index]
    raise AssertionError(f"{name} body not terminated")


class BackendArchiveExtractionSecurityTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sources = {
            name: (ARCHIVE_PLATFORM_DIR / name).read_text(encoding="utf-8")
            for name in ("archive_unix.cpp", "archive_windows.cpp")
        }

    def test_archive_extractors_execute_with_argument_vectors(self):
        for name, source in self.sources.items():
            for function in ("extract_zip", "extract_tarball"):
                with self.subTest(file=name, function=function):
                    body = _function_body(source, function)
                    self.assertIn("ProcessManager::run_process_with_output(", body)
                    self.assertNotRegex(body, SHELL_CALL)

    def test_powershell_zip_fallback_uses_escaped_literal_paths(self):
        body = _function_body(self.sources["archive_windows.cpp"], "extract_zip")
        self.assertIn(
            '"Expand-Archive -LiteralPath \'" + escape_powershell_literal(zip_path)',
            body,
        )
        self.assertIn(
            "\"' -DestinationPath '\" + escape_powershell_literal(dest_dir)", body
        )
        self.assertNotIn("Expand-Archive -Path", body)


if __name__ == "__main__":
    unittest.main()
