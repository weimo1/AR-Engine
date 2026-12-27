"""Desktop-friendly limits for the Visual Studio build and test entry points."""
from __future__ import annotations

import ctypes
import os
import subprocess
from dataclasses import dataclass

# Heuristics for this project's heavy C++ translation units, not hard memory limits.
DESKTOP_MIB = 3072
WORKER_MIB = 1536
BUILD_PRIORITY = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)


class _MemoryStatus(ctypes.Structure):
    _fields_ = [
        ("length", ctypes.c_uint32), ("load", ctypes.c_uint32),
        ("total_phys", ctypes.c_uint64), ("avail_phys", ctypes.c_uint64),
        ("total_page", ctypes.c_uint64), ("avail_page", ctypes.c_uint64),
        ("total_virtual", ctypes.c_uint64), ("avail_virtual", ctypes.c_uint64),
        ("avail_extended", ctypes.c_uint64),
    ]


def available_mib() -> int | None:
    if os.name != "nt":
        return None
    status = _MemoryStatus()
    status.length = ctypes.sizeof(status)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
        return None
    return status.avail_phys // (1024 * 1024)


def worker_limit(cores: int, free_mib: int | None) -> int:
    if free_mib is None:
        return 1
    return max(1, min(8, cores // 2, (free_mib - DESKTOP_MIB) // WORKER_MIB))


def _parallel(argv: list[str], flag: str, count: int) -> list[str]:
    args = argv.copy()
    end = args.index("--") if "--" in args else len(args)
    for index, arg in enumerate(args[:end]):
        if arg in ("--parallel", "-j"):
            stop = index + 1
            if stop < end and args[stop].isdigit():
                stop += 1
            args[index:stop] = [flag, str(count)]
            return args
    args[end:end] = [flag, str(count)]
    return args


@dataclass(frozen=True)
class BuildBudget:
    jobs: int | None = None
    test_jobs: int | None = None
    no_gpu: bool = False

    def __post_init__(self) -> None:
        if any(n is not None and n < 1 for n in (self.jobs, self.test_jobs)):
            raise ValueError("Parallel job counts must be >= 1")

    @staticmethod
    def _workers(stage: str, cap: int) -> int:
        free = available_mib()
        count = min(cap, worker_limit(os.cpu_count() or 1, free))
        memory = f"{free} MiB" if free is not None else "unknown"
        print(f"[budget] available={memory}, {stage}={count}", flush=True)
        return count

    def build(self, argv: list[str], child_env: dict[str, str]) -> list[str]:
        # Serialize projects so a second project cannot multiply the /MP budget.
        count = self._workers("MSVC workers", self.jobs or 8)
        child_env["AR_BUILD_WORKERS"] = str(count)
        args = _parallel(argv, "--parallel", 1)
        if "--" not in args:
            args.append("--")
        return [*args, f"/p:CL_MPCount={count}", f"/p:MultiProcMaxCount={count}"]

    def test(self, argv: list[str]) -> list[str]:
        count = self._workers("CTest jobs", self.test_jobs or (8 if self.no_gpu else 2))
        return _parallel(argv, "-j", count)
