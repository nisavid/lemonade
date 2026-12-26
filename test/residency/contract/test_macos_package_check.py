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
test "$1" = --expand-full && test ! -e "$3" && cp -R "$FAKE_PACKAGE" "$3" &&
    cd "$3" && eval "$FAKE_AFTER_EXPANSION"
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
        self.app = (
            self.root / "Applications/lemonade-app.app/Contents/MacOS/lemonade-app"
        )
        self.write(self.app, "#!/bin/sh\n")
        (self.bin / "lemonade-app").symlink_to(self.app)
        self.write(self.root / "Lemonade.pkg", "")
        self.package = self.root / "package"
        self.write(self.package / "Distribution", "")
        self.write(self.package / "Applications.pkg/Payload/Applications/app", "")
        self.write(self.package / "Runtime.pkg/Payload/usr/local/bin/lemond", "")
        (self.package / "core.pkg/Payload").mkdir(parents=True)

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
        for directory in ("/Library/", "/Applications/"):
            script = script.replace(directory, f"{self.root}{directory}")
        return self.run_script(script)

    def assert_passes(self, result: "subprocess.CompletedProcess[str]") -> None:
        self.assertEqual(result.returncode, 0, result.stdout)

    def assert_fails(
        self, result: "subprocess.CompletedProcess[str]", *found: str
    ) -> None:
        self.assertEqual(result.returncode, 1, result.stdout)
        for text in ("ERROR: ", "expected: ", "found: ", *found):
            self.assertIn(text, result.stdout)
        self.assertNotIn("sudo installer", result.stdout)

    def assert_rejects(self, *found: str) -> None:
        result = self.install()
        self.assert_fails(result, "must hold residency_profiles.json once")
        listed = result.stdout.split("found: ")[1].split("\n  components")[0]
        self.assertCountEqual(listed.splitlines(), found)

    def test_install_accepts_one_catalog_in_any_component(self) -> None:
        for component in ("Applications.pkg", "Resources.pkg", "core.pkg"):
            with self.subTest(component=component):
                catalog = self.add_member(component)
                result = self.install()
                self.assert_passes(result)
                self.assertIn("sudo installer -pkg ./Lemonade.pkg", result.stdout)
                catalog.unlink()

    def test_install_rejects_a_package_without_a_catalog(self) -> None:
        self.assert_rejects("none")

    def test_install_shows_the_components_and_the_top_of_each_payload(self) -> None:
        result = self.install()
        for path in (
            "./Distribution",
            "./Applications.pkg/Payload/Applications",
            "./Runtime.pkg/Payload/usr",
            "./core.pkg/Payload",
        ):
            self.assertRegex(result.stdout, rf"(?m)^[d-]r.* {path}$")

    def test_install_rejects_a_second_catalog(self) -> None:
        first = f"./Resources.pkg/Payload/{CATALOG_MEMBER}"
        self.add_member("Resources.pkg")
        for path in (
            f"Applications.pkg/Payload/{CATALOG_MEMBER}",
            f"core.pkg/Payload/{CATALOG_MEMBER}",
            "core.pkg/Payload/opt/residency_profiles.json",
            "Resources.pkg/Payload/opt/residency_profiles.json",
            "Runtime.pkg/Scripts/residency_profiles.json",
        ):
            with self.subTest(path=path):
                second = self.add_catalog(self.package / path)
                self.assert_rejects(first, f"./{path}")
                second.unlink()
        link = self.package / "core.pkg/Payload/residency_profiles.json"
        link.symlink_to("elsewhere")
        self.assert_rejects(first, "./core.pkg/Payload/residency_profiles.json")

    def test_install_rejects_a_catalog_at_another_path(self) -> None:
        for path in (
            f"Resources.pkg/Payload/usr/local/{CATALOG_MEMBER}",
            f"Resources.pkg/{CATALOG_MEMBER}",
            f"nested/Resources.pkg/Payload/{CATALOG_MEMBER}",
            f"Payload/{CATALOG_MEMBER}",
        ):
            with self.subTest(path=path):
                catalog = self.add_catalog(self.package / path)
                self.assert_rejects(f"./{path}")
                catalog.unlink()

    def test_install_rejects_a_catalog_that_is_not_a_regular_file(self) -> None:
        catalog = self.add_member("Resources.pkg")
        catalog.unlink()
        catalog.symlink_to(SOURCE_CATALOG)
        self.assert_rejects(f"./Resources.pkg/Payload/{CATALOG_MEMBER}")
        catalog.unlink()
        catalog.mkdir()
        self.assert_rejects(f"./Resources.pkg/Payload/{CATALOG_MEMBER}")

    def test_install_rejects_a_changed_catalog(self) -> None:
        with self.add_member("Resources.pkg").open("a", encoding="utf-8") as catalog:
            catalog.write(" ")
        self.assert_fails(self.install(), "differs from the source")

    def test_install_reports_a_pkgutil_failure(self) -> None:
        self.add_member("Resources.pkg")
        result = self.install(FAKE_AFTER_EXPANSION="exit 3")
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

    def test_verify_checks_the_app_command(self) -> None:
        self.add_catalog(self.root / CATALOG_MEMBER)
        self.assert_passes(self.verify())
        command = self.bin / "lemonade-app"
        old_app = self.root / "Applications/Lemonade.app/Contents/MacOS/Lemonade"
        self.write(old_app, "#!/bin/sh\n")
        command.unlink()
        self.assert_fails(self.verify(), "lemonade-app command")
        command.symlink_to(old_app)
        self.assert_fails(self.verify(), "lemonade-app command", str(old_app))
        command.unlink()
        command.symlink_to(self.app)
        self.assert_passes(self.verify())
        self.app.unlink()
        self.assert_fails(self.verify(), "lemonade-app command")

    @unittest.skipIf(os.geteuid() == 0, "root can read every directory")
    def test_verify_reads_only_the_installed_resources(self) -> None:
        installed = self.add_catalog(self.root / CATALOG_MEMBER)
        (installed.parents[1] / ".cache").mkdir(mode=0)
        self.assert_passes(self.verify())
        (installed.parent / "unreadable").mkdir(mode=0)
        self.assert_fails(self.verify(), "find could not read")


if __name__ == "__main__":
    unittest.main()
