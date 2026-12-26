import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Mapping
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
PUBLIC_SEAM = REPO_ROOT / "test/residency/contract/catalog_public_seam.cpp"
INCLUDE_ROOT = REPO_ROOT / "src/cpp/include"
CATALOG_HEADER = INCLUDE_ROOT / "lemon/residency/catalog.h"
CATALOG_SOURCE = REPO_ROOT / "src/cpp/server/residency/catalog.cpp"
GENERATED_SOURCE = REPO_ROOT / "src/cpp/server/residency/generated_contract.cpp"
PACKAGED_CATALOG = REPO_ROOT / "src/cpp/resources/residency_profiles.json"


def configured_compiler() -> list[str]:
    configured = shlex.split(os.environ.get("CXX", "c++"))
    if not configured or shutil.which(configured[0]) is None:
        raise RuntimeError(f"C++ compiler is unavailable: {configured!r}")
    return configured


def compiler_command(
    output: Path,
    *,
    configured: list[str] | None = None,
    environment: Mapping[str, str] | None = None,
) -> list[str]:
    if configured is None:
        configured = configured_compiler()
    if environment is None:
        environment = os.environ
    executable = Path(configured[0]).name.lower()
    sources = [CATALOG_SOURCE, GENERATED_SOURCE, PUBLIC_SEAM]
    nlohmann_include = environment.get("NLOHMANN_JSON_INCLUDE_DIR")
    openssl_include = environment.get("OPENSSL_INCLUDE_DIR")
    crypto_library = environment.get("OPENSSL_CRYPTO_LIBRARY")

    if executable in {"cl", "cl.exe"}:
        command = [
            *configured,
            "/nologo",
            "/std:c++17",
            "/W4",
            "/WX",
            "/EHsc",
            f"/I{INCLUDE_ROOT}",
        ]
        if nlohmann_include:
            command.append(f"/I{nlohmann_include}")
        if openssl_include:
            command.append(f"/I{openssl_include}")
        if not crypto_library:
            raise RuntimeError(
                "OPENSSL_CRYPTO_LIBRARY is required for the MSVC public seam"
            )
        command.extend(
            [
                f"/Fo{output.parent}{os.sep}",
                f"/Fd{output.with_suffix('.pdb')}",
                *(str(source) for source in sources),
                crypto_library,
                f"/Fe:{output}",
            ]
        )
        return command

    command = [
        *configured,
        "-std=c++17",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-pedantic",
        "-I",
        str(INCLUDE_ROOT),
    ]
    if nlohmann_include:
        command.extend(["-I", nlohmann_include])
    if openssl_include:
        command.extend(["-I", openssl_include])
    command.extend(
        [
            *(str(source) for source in sources),
            crypto_library or "-lcrypto",
            "-o",
            str(output),
        ]
    )
    return command


def require_posix_command_contract() -> None:
    output = Path("catalog-public-seam")
    fallback = compiler_command(output, configured=["c++"], environment={})
    if "-lcrypto" not in fallback:
        raise AssertionError("POSIX catalog seam omitted the libcrypto fallback")

    environment: Mapping[str, str] = {
        "NLOHMANN_JSON_INCLUDE_DIR": "/fixture/nlohmann",
        "OPENSSL_INCLUDE_DIR": "/fixture/openssl",
        "OPENSSL_CRYPTO_LIBRARY": "/fixture/libcrypto.a",
    }
    configured = compiler_command(output, configured=["c++"], environment=environment)
    for include in ("/fixture/nlohmann", "/fixture/openssl"):
        include_index = configured.index(include)
        if configured[include_index - 1] != "-I":
            raise AssertionError(f"POSIX catalog seam miswired include {include}")
    if "/fixture/libcrypto.a" not in configured:
        raise AssertionError("POSIX catalog seam ignored OPENSSL_CRYPTO_LIBRARY")
    if "-lcrypto" in configured:
        raise AssertionError("POSIX catalog seam kept fallback with an override")


def require_msvc_command_contract() -> None:
    output = Path("catalog-public-seam.exe")
    try:
        compiler_command(output, configured=["cl.exe"], environment={})
    except RuntimeError:
        pass
    else:
        raise AssertionError("MSVC catalog seam accepted a missing libcrypto library")

    environment: Mapping[str, str] = {
        "NLOHMANN_JSON_INCLUDE_DIR": "C:/fixture/nlohmann",
        "OPENSSL_INCLUDE_DIR": "C:/fixture/openssl",
        "OPENSSL_CRYPTO_LIBRARY": "C:/fixture/libcrypto.lib",
    }
    command = compiler_command(output, configured=["cl.exe"], environment=environment)
    for include in ("C:/fixture/nlohmann", "C:/fixture/openssl"):
        if f"/I{include}" not in command:
            raise AssertionError(f"MSVC catalog seam miswired include {include}")
    if "C:/fixture/libcrypto.lib" not in command:
        raise AssertionError("MSVC catalog seam ignored OPENSSL_CRYPTO_LIBRARY")
    if f"/Fo{output.parent}{os.sep}" not in command:
        raise AssertionError("MSVC catalog seam miswired the object output directory")


def main() -> int:
    if not CATALOG_HEADER.is_file() or not CATALOG_SOURCE.is_file():
        sys.stderr.write("TASK-010 residency catalog contract is unavailable\n")
        return 1

    require_posix_command_contract()
    require_msvc_command_contract()

    with tempfile.TemporaryDirectory(prefix="residency-catalog-") as directory:
        suffix = ".exe" if os.name == "nt" else ""
        output = Path(directory) / f"catalog_public_seam{suffix}"
        compiled = subprocess.run(
            compiler_command(output),
            cwd=REPO_ROOT,
            check=False,
            text=True,
            capture_output=True,
        )
        if compiled.returncode != 0:
            sys.stdout.write(compiled.stdout)
            sys.stderr.write(compiled.stderr)
            return compiled.returncode

        executed = subprocess.run(
            [str(output), str(PACKAGED_CATALOG)],
            cwd=REPO_ROOT,
            check=False,
            text=True,
            capture_output=True,
        )
        sys.stdout.write(executed.stdout)
        sys.stderr.write(executed.stderr)
        return executed.returncode


if __name__ == "__main__":
    raise SystemExit(main())
