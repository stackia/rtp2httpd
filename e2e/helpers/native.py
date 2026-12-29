"""Compile small C programs and libraries used by the tests."""

import os
import platform
import shlex
import subprocess
from pathlib import Path

from .constants import PROJECT_ROOT


def run_native_test(tmp_path: Path, name: str, sources: list[str]) -> None:
    executable = tmp_path / name
    subprocess.run(
        [
            *shlex.split(os.environ.get("CC", "cc")),
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Werror",
            *(["-D_GNU_SOURCE"] if platform.system() == "Linux" else []),
            '-DPACKAGE="rtp2httpd"',
            '-DVERSION="test"',
            "-I",
            str(PROJECT_ROOT / "src"),
            str(PROJECT_ROOT / "e2e" / f"{name}.c"),
            *(str(PROJECT_ROOT / source) for source in sources),
            "-o",
            str(executable),
        ],
        check=True,
        capture_output=True,
        text=True,
        timeout=30,
    )
    subprocess.run([str(executable)], check=True, capture_output=True, text=True, timeout=10)


def build_preload_env(tmp_path: Path, name: str) -> dict[str, str]:
    """Compile e2e/<name>.c as a preload library and return the environment
    variables that load it into a dynamically linked executable."""
    system = platform.system()
    library = tmp_path / f"{name}{'.dylib' if system == 'Darwin' else '.so'}"
    subprocess.run(
        [
            *shlex.split(os.environ.get("CC", "cc")),
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-D_GNU_SOURCE",
            "-fPIC",
            "-dynamiclib" if system == "Darwin" else "-shared",
            str(PROJECT_ROOT / "e2e" / f"{name}.c"),
            "-o",
            str(library),
            *(["-ldl"] if system == "Linux" else []),
        ],
        check=True,
        capture_output=True,
        text=True,
        timeout=30,
    )
    return {"DYLD_INSERT_LIBRARIES" if system == "Darwin" else "LD_PRELOAD": str(library)}
