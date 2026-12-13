"""CPU capacity seen by this job, including Linux container quotas."""
from __future__ import annotations

import math
import os
from pathlib import Path, PurePosixPath
import re

MAX_THREADS = 256


def read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8").strip()
    except (OSError, UnicodeError):
        return ""


def unescape_mount_path(value: str) -> str:
    return re.sub(r"\\(040|011|012|134)", lambda match: chr(int(match[1], 8)), value)


def quota_ratio(limit: str, period: str) -> float | None:
    try:
        numerator, denominator = int(limit), int(period)
    except ValueError:
        return None
    return numerator / denominator if numerator > 0 and denominator > 0 else None


def cgroup_cpu_quota(proc: Path = Path("/proc/self")) -> float | None:
    memberships: dict[str, PurePosixPath] = {}
    for line in read(proc / "cgroup").splitlines():
        fields = line.split(":", 2)
        if len(fields) == 3 and (fields[1] == "" or "cpu" in fields[1].split(",")):
            memberships["cgroup2" if fields[1] == "" else "cgroup"] = PurePosixPath(fields[2])

    ratios = []
    for line in read(proc / "mountinfo").splitlines():
        before, separator, after = line.partition(" - ")
        mount, filesystem = before.split(), after.split()
        if not separator or len(mount) < 5 or len(filesystem) < 3:
            continue
        kind = filesystem[0]
        member = memberships.get(kind)
        if member is None or (kind == "cgroup" and "cpu" not in filesystem[2].split(",")):
            continue
        root = PurePosixPath(unescape_mount_path(mount[3]))
        point = Path(unescape_mount_path(mount[4]))
        if member.is_relative_to(root):
            current = point / member.relative_to(root)
        elif member == PurePosixPath("/"):
            # In a private cgroup namespace '/' can represent the mount root.
            current = point
        else:
            continue
        while True:
            if kind == "cgroup2":
                fields = read(current / "cpu.max").split()
                value = quota_ratio(*fields) if len(fields) == 2 else None
            else:
                value = quota_ratio(read(current / "cpu.cfs_quota_us"), read(current / "cpu.cfs_period_us"))
            if value is not None:
                ratios.append(value)
            if current == point:
                break
            current = current.parent
    return min(ratios, default=None)


def available_cpus() -> dict[str, int | float | None]:
    logical = os.cpu_count()
    usable = getattr(os, "process_cpu_count", os.cpu_count)()
    try:
        affinity = len(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        affinity = None
    quota = cgroup_cpu_quota()
    try:
        slurm = int(os.environ.get("SLURM_CPUS_PER_TASK", "0"))
    except ValueError:
        slurm = 0
    limits = [value for value in (logical, usable, affinity, slurm) if value and value > 0]
    if quota is not None:
        limits.append(math.ceil(quota))
    return {"logical": logical, "process": usable, "affinity": affinity, "quota": quota,
            "slurm": slurm if slurm > 0 else None,
            "auto_workers": min(MAX_THREADS, min(limits, default=1))}
