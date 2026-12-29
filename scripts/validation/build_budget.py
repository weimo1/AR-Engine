"""Desktop-friendly limits for the Visual Studio build and test entry points."""
from __future__ import annotations

import ctypes
import os
import subprocess
from dataclasses import dataclass
from collections.abc import Callable

# Scheduling estimates, not hard limits. Only compilation uses the aggressive profile.
@dataclass(frozen=True)
class CompileProfile:
    name: str
    reserve_mib: int
    worker_mib: int
    max_workers: int
    cpu_divisor: int
    priority: int


BALANCED = CompileProfile("balanced", 1536, 896, 4, 2,
                          getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
PERFORMANCE = CompileProfile("performance", 512, 448, 8, 1, 0)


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
    performance: bool = False
    report: Callable[[str], None] = print

    def __post_init__(self) -> None:
        if any(n is not None and n < 1 for n in (self.jobs, self.test_jobs)):
            raise ValueError("Parallel job counts must be >= 1")

    @property
    def profile(self) -> CompileProfile:
        return PERFORMANCE if self.performance else BALANCED

    @property
    def priority(self) -> int:
        return self.profile.priority

    def _workers(self, *, testing: bool = False) -> int:
        free = available_mib()
        cores = os.cpu_count() or 1
        # GPU tests contend for device memory regardless of compiler settings.
        profile = BALANCED if testing else self.profile
        limits = {
            "cpu": max(1, cores // profile.cpu_divisor),
            "memory": 1 if free is None else max(1, (free - profile.reserve_mib) // profile.worker_mib),
        }
        if testing:
            limits["test cap"] = min(8, self.test_jobs or (8 if self.no_gpu else 2))
        else:
            limits["profile"] = profile.max_workers
            if self.jobs is not None:
                limits["--jobs"] = self.jobs
        count = min(limits.values())
        reason = ", ".join(key for key, value in limits.items() if value == count)
        memory = f"{free} MiB" if free is not None else "unknown"
        stage = "CTest jobs" if testing else "MSVC workers"
        self.report(f"[budget] {profile.name}, available={memory}, {stage}={count}, "
              f"limited by {reason}")
        return count

    def build(self, argv: list[str], child_env: dict[str, str]) -> list[str]:
        # Serialize projects so a second project cannot multiply the /MP budget.
        count = self._workers()
        child_env["AR_BUILD_WORKERS"] = str(count)
        args = _parallel(argv, "--parallel", 1)
        if "--" not in args:
            args.append("--")
        return [*args, f"/p:CL_MPCount={count}", f"/p:MultiProcMaxCount={count}"]

    def test(self, argv: list[str]) -> list[str]:
        count = self._workers(testing=True)
        return _parallel(argv, "-j", count)
