"""wasi-testsuite runtime adapter for Pendulum.

Used as:  run-tests -r conformance/wasi/pendulum.py
The binary is taken from $PENDULUM (default: "pendulum" on PATH) and the
engine from $PENDULUM_ENGINE (default: the reference engine).
"""
import os
import shlex
import subprocess
from typing import Dict, List, Optional, Tuple

PENDULUM = shlex.split(os.getenv("PENDULUM", "pendulum"), posix=os.name != "nt")


def get_name() -> str:
    return "pendulum"


def get_version() -> str:
    result = subprocess.run(PENDULUM[0:1] + ["--version"], encoding="UTF-8",
                            capture_output=True, check=True)
    return result.stdout.splitlines()[0].split(" ")[1]


def get_wasi_versions() -> List[str]:
    return ["wasm32-wasip1"]


def get_wasi_worlds() -> List[str]:
    return ["wasi:cli/command"]


def compute_argv(test_path: str,
                 args_env_root: Tuple[List[str], Dict[str, str], Optional[str]],
                 proposals: List[str],
                 wasi_world: str,
                 wasi_version: str) -> List[str]:
    args, env, root = args_env_root
    argv = PENDULUM + ["run", "--engine", os.getenv("PENDULUM_ENGINE", "reference")]
    for k, v in env.items():
        argv += ["--env", f"{k}={v}"]
    if root:
        argv += ["--dir", f"{root}::/"]
    argv += [test_path]
    argv += args
    return argv
