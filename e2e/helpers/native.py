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


def build_preload_library(tmp_path: Path, name: str) -> dict[str, str]:
    """Compile e2e/<name>.c and return the environment that preloads it into a child process."""
    darwin = platform.system() == "Darwin"
    library = tmp_path / f"{name}.{'dylib' if darwin else 'so'}"
    subprocess.run(
        [
            *shlex.split(os.environ.get("CC", "cc")),
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Werror",
            *(["-dynamiclib"] if darwin else ["-shared", "-fPIC", "-D_GNU_SOURCE"]),
            str(PROJECT_ROOT / "e2e" / f"{name}.c"),
            *(["-ldl"] if platform.system() == "Linux" else []),
            "-o",
            str(library),
        ],
        check=True,
        capture_output=True,
        text=True,
        timeout=30,
    )
    return {"DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD": str(library)}
