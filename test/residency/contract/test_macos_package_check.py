"""Run the macOS package action's shell steps against a fake pkgutil."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import textwrap
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
ACTION = REPO_ROOT / ".github/actions/install-lemonade-server-dmg/action.yml"
SOURCE_CATALOG = REPO_ROOT / "src/cpp/resources/residency_profiles.json"
CATALOG_MEMBER = (
    "Library/Application Support/Lemonade/resources/residency_profiles.json"
)

# A package is a directory of components, each with a Payload directory. That is
# what `pkgutil --expand-full` produces from a product archive.
FAKE_PKGUTIL = """\
#!/bin/sh
case "$1" in
--payload-files)
    for payload in "$FAKE_PACKAGE"/*/Payload; do
        (cd "$payload" && find . | sed "s|^\\./|$FAKE_PREFIX|")
    done
    exit "$FAKE_LISTING_STATUS"
    ;;
--expand-full)
    test ! -e "$3" && cp -R "${FAKE_EXPANDED:-$FAKE_PACKAGE}" "$3" && cd "$3" &&
        eval "$FAKE_AFTER_EXPANSION"
    ;;
esac
"""


def step_script(name: str) -> str:
    step = ACTION.read_text(encoding="utf-8").split(f"- name: {name}\n", 1)[1]
    body = step.split("      run: |\n", 1)[1].split("\n    - name:", 1)[0]
    return textwrap.dedent(body)


class MacosPackageCheck(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="macos-package-check-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.bin = self.root / "bin"
        self.write(self.bin / "pkgutil", FAKE_PKGUTIL)
        self.write(self.bin / "sudo", '#!/bin/sh\necho "sudo $*"\n')
        self.write(self.bin / "lemond", "#!/bin/sh\necho lemond\n")
        self.write(self.root / "Lemonade.pkg", "")
        self.package = self.root / "package"
        self.write(self.package / "Runtime.pkg/Payload/usr/local/bin/lemond", "")

    def write(self, path: Path, content: str) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        path.chmod(0o755)

    def add_catalog(self, path: Path) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(SOURCE_CATALOG, path)
        return path

    def add_member(self, component: str, member: str = CATALOG_MEMBER) -> Path:
        return self.add_catalog(self.package / component / "Payload" / member)

    def run_script(
        self, script: str, **environment: str
    ) -> "subprocess.CompletedProcess[str]":
        return subprocess.run(
            ["bash", "--noprofile", "--norc", "-e", "-o", "pipefail", "-c", script],
            cwd=self.root,
            env={
                **os.environ,
                "PATH": f"{self.bin}{os.pathsep}{os.environ['PATH']}",
                "FAKE_PACKAGE": str(self.package),
                "FAKE_PREFIX": "./",
                "FAKE_LISTING_STATUS": "0",
                "FAKE_AFTER_EXPANSION": "",
                "GITHUB_ENV": str(self.root / "github-env"),
                "GITHUB_OUTPUT": str(self.root / "github-output"),
                "GITHUB_PATH": str(self.root / "github-path"),
                "GITHUB_WORKSPACE": str(REPO_ROOT),
                "RUNNER_TEMP": str(self.root),
                **environment,
            },
            check=False,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )

    def install(self, **environment: str) -> "subprocess.CompletedProcess[str]":
        return self.run_script(step_script("Install .pkg"), **environment)

    def verify(self) -> "subprocess.CompletedProcess[str]":
        script = step_script("Verify installation")
        script = script.replace("${{ steps.install.outputs.bin-path }}", str(self.bin))
        return self.run_script(script.replace("/Library/", f"{self.root}/Library/"))

    def assert_passes(self, result: "subprocess.CompletedProcess[str]") -> None:
        self.assertEqual(result.returncode, 0, result.stdout)

    def assert_fails(
        self, result: "subprocess.CompletedProcess[str]", *found: str
    ) -> None:
        self.assertEqual(result.returncode, 1, result.stdout)
        for text in ("ERROR: ", "expected: ", "found: ", *found):
            self.assertIn(text, result.stdout)
        self.assertNotIn("sudo installer", result.stdout)

    def test_install_accepts_one_catalog_among_several_components(self) -> None:
        self.add_member("Resources.pkg")
        for prefix in ("./", ""):
            with self.subTest(prefix=prefix):
                result = self.install(FAKE_PREFIX=prefix)
                self.assert_passes(result)
                self.assertIn("sudo installer -pkg ./Lemonade.pkg", result.stdout)

    def test_install_rejects_a_package_without_a_catalog(self) -> None:
        self.assert_fails(self.install(), "found: none", "./usr/local/bin/lemond")

    def test_install_rejects_a_second_catalog(self) -> None:
        self.add_member("Resources.pkg")
        for member in (CATALOG_MEMBER, "opt/residency_profiles.json"):
            with self.subTest(member=member):
                second = self.add_member("core.pkg", member)
                result = self.install()
                self.assert_fails(result)
                found = result.stdout.split("found: ")[1].split("\n  ")[0]
                self.assertCountEqual(found.splitlines(), [CATALOG_MEMBER, member])
                second.unlink()

    def test_install_rejects_a_catalog_at_another_path(self) -> None:
        self.add_member("Resources.pkg", f"usr/local/{CATALOG_MEMBER}")
        self.assert_fails(self.install(), f"found: usr/local/{CATALOG_MEMBER}")

    def test_install_rejects_a_changed_catalog(self) -> None:
        with self.add_member("Resources.pkg").open("a", encoding="utf-8") as catalog:
            catalog.write(" ")
        self.assert_fails(self.install(), "differs from the source")

    def test_install_rejects_an_expansion_without_the_listed_catalog(self) -> None:
        self.add_member("Resources.pkg")
        expanded = self.root / "other-package"
        moved = self.add_catalog(expanded / "core.pkg/Payload/residency_profiles.json")
        self.assert_fails(
            self.install(FAKE_EXPANDED=str(expanded)),
            "found: none",
            str(moved.relative_to(expanded)),
        )

    def test_install_rejects_an_expansion_with_a_second_catalog(self) -> None:
        self.add_member("Resources.pkg")
        result = self.install(FAKE_AFTER_EXPANSION="cp -R Resources.pkg core.pkg")
        self.assert_fails(result, "must hold exactly one", "/core.pkg/Payload/")

    def test_install_reports_a_pkgutil_failure(self) -> None:
        self.add_member("Resources.pkg")
        for name, value in (
            ("FAKE_LISTING_STATUS", "3"),
            ("FAKE_AFTER_EXPANSION", "exit 3"),
        ):
            with self.subTest(name=name):
                result = self.install(**{name: value})
                self.assert_fails(result, "pkgutil could not", "found: exit status 3")

    def test_install_reports_a_missing_temporary_directory(self) -> None:
        self.add_member("Resources.pkg")
        result = self.install(RUNNER_TEMP=str(self.root / "missing"))
        self.assert_fails(result, "mktemp could not")

    @unittest.skipIf(os.geteuid() == 0, "root can read every directory")
    def test_install_reports_an_unreadable_expanded_directory(self) -> None:
        self.add_member("Resources.pkg")
        result = self.install(FAKE_AFTER_EXPANSION="mkdir -m 0 unreadable")
        self.assert_fails(result, "find could not read")

    def test_verify_checks_the_installed_catalog(self) -> None:
        self.assert_fails(self.verify(), "is missing")
        installed = self.add_catalog(self.root / CATALOG_MEMBER)
        self.assert_passes(self.verify())
        second = self.add_catalog(installed.parent / "old/residency_profiles.json")
        self.assert_fails(self.verify(), "Exactly one", str(second))
        second.unlink()
        installed.write_text("{}", encoding="utf-8")
        self.assert_fails(self.verify(), "differs from the source")

    @unittest.skipIf(os.geteuid() == 0, "root can read every directory")
    def test_verify_reads_only_the_installed_resources(self) -> None:
        installed = self.add_catalog(self.root / CATALOG_MEMBER)
        (installed.parents[1] / ".cache").mkdir(mode=0)
        self.assert_passes(self.verify())
        (installed.parent / "unreadable").mkdir(mode=0)
        self.assert_fails(self.verify(), "find could not read")


if __name__ == "__main__":
    unittest.main()
