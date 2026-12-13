#!/usr/bin/env python3
"""Repeatable experiment presets and same-budget CPU sweeps."""
from __future__ import annotations

import argparse
import csv
import json
import platform
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from typing import Any

from cpu_workers import MAX_THREADS, available_cpus
from parallel_search import ensemble_summary, run_processes, worker_plan
from run_search import ROOT, SUBMODULE, configure, engine_environment

SEARCH = ROOT / "scripts" / "run_search.py"
RNG_SPAN = 2**32


def positive_int(text: str) -> int:
    try:
        value = int(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError("需要正整数。") from error
    if value < 1:
        raise argparse.ArgumentTypeError("需要正整数。")
    return value


def thread_number(text: str) -> int:
    value = positive_int(text)
    if value > MAX_THREADS:
        raise argparse.ArgumentTypeError(f"线程数上限为 {MAX_THREADS}。")
    return value


def threads(text: str) -> int | None:
    return None if text == "auto" else thread_number(text)


def rng_seed(text: str) -> int:
    try:
        value = int(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError("随机数种子需要整数。") from error
    if not 0 <= value < RNG_SPAN:
        raise argparse.ArgumentTypeError("随机数种子应为 0–4294967295。")
    return value


def thread_list(text: str) -> list[int]:
    return list(dict.fromkeys(thread_number(value.strip()) for value in text.split(",")))


def default_sweep(capacity: int) -> list[int]:
    return sorted({capacity, *(n for n in (1, 2, 4, 8, 16, 32, 64, 128) if n <= capacity)})


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(description=__doc__)
    commands = root.add_subparsers(dest="experiment", required=True)
    resource = argparse.ArgumentParser(add_help=False)
    resource.add_argument("--resources", type=Path, help="p3553 游戏资源镜像")
    resource.add_argument("--node-modules", type=Path, help="复用同版本客户端 Node 依赖")
    resource.add_argument("--out-dir", type=Path, help="输出目录，默认在 runs 下生成独立目录")

    race = argparse.ArgumentParser(add_help=False)
    race.add_argument("--track", help="零种子默认 village_R01")
    race.add_argument("--kart", type=int, help="零种子默认 1587")
    race.add_argument("--laps", type=int, help="零种子默认 2 圈")

    options = argparse.ArgumentParser(add_help=False)
    options.add_argument("--threads", type=threads, metavar="auto|N", help="每个进程的 C++ 工作线程数")
    options.add_argument("--rng-seed", type=rng_seed, help="只控制搜索随机数，不读取指法")
    parallel = argparse.ArgumentParser(add_help=False)
    parallel.add_argument("--processes", type=threads, metavar="auto|N",
                          help="独立搜索进程数，默认按实际可用 CPU 自动分配")
    options.add_argument("--wandb", choices=("off", "offline", "online"), default="off")

    for name, budget, help_text in (
        ("archive-smoke", 10_000_000, "零种子归档，验证环境和首个检查点"),
        ("archive-scale", 640_000_000, "零种子归档，连续倍增算力实验"),
        ("archive-ensemble", 10_000_000, "多进程零种子归档，汇总最快完赛"),
    ):
        parents = [resource, race, options]
        if name == "archive-ensemble":
            parents.append(parallel)
        mode = commands.add_parser(name, parents=parents, help=help_text)
        mode.add_argument("--max-ticks", type=positive_int, default=budget, help="每个进程的精确拍数预算")
        mode.add_argument("--save-state", nargs="?", const=Path("archive-state.bin"), default=None, type=Path,
                          help="保存归档二进制状态检查点（不填路径时默认写入输出目录的 archive-state.bin）")
        mode.add_argument("--save-state-interval", type=float, default=0.0,
                          help="定期保存状态检查点的秒数间隔（默认 0，仅在倍增检查点和中断时保存）")
        if name != "archive-ensemble":
            mode.add_argument("--resume-state", type=Path, help="从已保存的归档状态检查点断点续跑")

    for name, help_text in (
        ("pulse-scratch", "零种子脉冲搜索"),
        ("pulse-seeded", "从已验证指法分叉做脉冲搜索"),
    ):
        mode = commands.add_parser(name, parents=[resource, race, options, parallel], help=help_text)
        mode.add_argument("--budget-seconds", type=float, default=240, help="每个进程的搜索秒数")
        if name == "pulse-seeded":
            mode.add_argument("--seed", type=Path, required=True)
        mode.add_argument("--diverse", action="store_true", help="同时保存经过验证的多样轨迹")

    bench = commands.add_parser("bench-cpu", parents=[resource, race],
                                help="串行比较同一精确拍数预算下的线程数")
    bench.add_argument("--workers", type=thread_list, help="逗号分隔的线程数，默认覆盖可用核心")
    bench.add_argument("--max-ticks", type=positive_int, default=3_000_000)
    bench.add_argument("--repeat", type=positive_int, default=1)

    compare = commands.add_parser("compare", parents=[resource], help="重放两份指法并比较物理遥测")
    compare.add_argument("left", type=Path)
    compare.add_argument("right", type=Path)
    return root


def output_dir(experiment: str, target: Path | None) -> Path:
    if target is None:
        parent = ROOT / "runs" / experiment
        parent.mkdir(parents=True, exist_ok=True)
        return Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"), dir=parent))
    target = target.resolve()
    target.mkdir(parents=True, exist_ok=True)
    # Each experiment writes atomic checkpoints. Keep past runs from being overwritten.
    if any(target.iterdir()):
        raise ValueError(f"输出目录已有文件，请换一个目录。{target}")
    return target


def search_command(args: argparse.Namespace, directory: Path, count: int, benchmark: bool = False,
                   *, seed: int | None = None, prepare: bool = False) -> list[str]:
    command = [sys.executable, str(SEARCH), "--wandb", "off" if prepare else getattr(args, "wandb", "off")]
    for key in ("resources", "node_modules"):
        value = getattr(args, key)
        if value is not None:
            command.extend(("--" + key.replace("_", "-"), str(value.resolve())))
    command += ["--", "--threads", str(count), "--out", str(directory / "best.json"),
                "--metrics", str(directory / "metrics.json")]
    for key in ("track", "kart", "laps"):
        value = getattr(args, key)
        if value is not None:
            command.extend(("--" + key, str(value)))
    if getattr(args, "seed", None) is not None:
        command.extend(("--algorithm", "pulse", "--seed", str(args.seed.resolve())))
    elif args.experiment.startswith("pulse"):
        command.extend(("--algorithm", "pulse", "--from-scratch"))
    else:
        command.extend(("--algorithm", "archive-scale", "--from-scratch"))
    if args.experiment.startswith("pulse"):
        command.extend(("--budget-seconds", str(args.budget_seconds)))
        if args.diverse:
            command.extend(("--diverse-dir", str(directory / "diverse")))
    else:
        command.extend(("--max-ticks", str(args.max_ticks)))
        save_state = getattr(args, "save_state", None)
        if save_state is not None:
            target = save_state if save_state.is_absolute() else directory / save_state
            command.extend(("--save-state", str(target)))
        save_interval = getattr(args, "save_state_interval", 0.0)
        if save_interval:
            command.extend(("--save-state-interval", str(save_interval)))
        resume_state = getattr(args, "resume_state", None)
        if resume_state is not None:
            command.extend(("--resume-state", str(resume_state.resolve())))
    if benchmark:
        command.append("--allow-no-finish")
    actual_seed = getattr(args, "rng_seed", None) if seed is None else seed
    if actual_seed is not None:
        command.extend(("--rng-seed", str(actual_seed)))
    if prepare:
        command.append("--prepare-only")
    return command


def benchmark_row(path: Path, budget: int, count: int, trial: int, wall: float) -> dict[str, Any]:
    metrics = json.loads(path.read_text(encoding="utf-8"))
    checkpoint = metrics["checkpoints"][-1]
    worker_ticks = checkpoint["workerTicks"]
    if (checkpoint["simulatedTicks"] != budget or checkpoint["workerThreads"] != count
            or len(worker_ticks) != count or sum(worker_ticks) != budget):
        raise ValueError("吞吐测试的拍数或工作线程计数不一致。")
    return {
        "threads": count, "repeat": trial, "simulated_ticks": budget,
        "native_wall_seconds": checkpoint["elapsedSeconds"], "end_to_end_seconds": wall,
        "ticks_per_second": checkpoint["nativeTicksPerSecond"],
        "native_cpu_seconds": checkpoint.get("nativeCpuSeconds"),
        "native_avg_cpu_cores": checkpoint.get("nativeAvgCpuCores"),
        "worker_dispatch_seconds": checkpoint["workerDispatchSeconds"],
        "worker_busy_count": sum(ticks > 0 for ticks in worker_ticks),
        "worker_min_ticks": min(worker_ticks), "worker_max_ticks": max(worker_ticks),
        "active_cells": checkpoint["activeCells"], "race_ms": checkpoint.get("raceMs"),
    }


def bench_cpu(args: argparse.Namespace, directory: Path, cpu: dict[str, Any]) -> None:
    counts = args.workers or default_sweep(cpu["auto_workers"])
    configuration = {"platform": platform.platform(), "cpu": cpu, "workers": counts, "repeat": args.repeat,
                     "max_ticks": args.max_ticks, "track": args.track or "village_R01",
                     "kart": 1587 if args.kart is None else args.kart, "laps": args.laps or 2}
    (directory / "cpu-config.json").write_text(json.dumps(configuration, indent=2) + "\n", encoding="utf-8")
    with (directory / "cpu.csv").open("w", encoding="utf-8", newline="") as output:
        writer = None
        # Run one search process at a time so that the sweep itself does not oversubscribe the CPU.
        for repetition in range(1, args.repeat + 1):
            for count in counts:
                run = directory / f"threads-{count:03d}-run-{repetition:02d}"
                run.mkdir()
                print(f"测量 {count} 线程，第 {repetition} 次。日志 {run / 'search.log'}", flush=True)
                start = time.monotonic()
                with (run / "search.log").open("w", encoding="utf-8") as log:
                    subprocess.run(search_command(args, run, count, benchmark=True), check=True,
                                   stdout=log, stderr=subprocess.STDOUT)
                row = benchmark_row(run / "metrics.json", args.max_ticks, count, repetition, time.monotonic() - start)
                if writer is None:
                    writer = csv.DictWriter(output, fieldnames=list(row))
                    writer.writeheader()
                writer.writerow(row)
                output.flush()
                cores = row["native_avg_cpu_cores"]
                print(f"{row['ticks_per_second']:,.0f} 拍/秒，"
                      f"平均 CPU 核数 {cores:.2f}" if cores is not None else
                      f"{row['ticks_per_second']:,.0f} 拍/秒", flush=True)


def launch_search(args: argparse.Namespace, directory: Path, capacity: int) -> None:
    counts = worker_plan(capacity, getattr(args, "processes", 1), args.threads)
    print(f"搜索进程 {len(counts)} 个，各进程 C++ 工作线程 {counts}", flush=True)
    if len(counts) == 1:
        subprocess.run(search_command(args, directory, counts[0]), check=True)
        return
    start = time.monotonic()
    # Build and export the scene once before the searches share the build cache.
    preparation = directory / "prepare.log"
    print(f"准备共享构建和场景，日志 {preparation}", flush=True)
    with preparation.open("w", encoding="utf-8") as log:
        subprocess.run(search_command(args, directory, 1, prepare=True), check=True,
                       stdout=log, stderr=subprocess.STDOUT)
    archive = args.experiment == "archive-ensemble"
    base = args.rng_seed
    if base is None:
        base = 0xd8c51349 if archive else 0x8ad33d7
    runs = []
    jobs = []
    for index, count in enumerate(counts):
        name = f"process-{index + 1:02d}"
        child = directory / name
        child.mkdir()
        seed = (base + index) % RNG_SPAN
        runs.append({"name": name, "threads": count, "rngSeed": seed})
        jobs.append((child, search_command(args, child, count, benchmark=archive, seed=seed)))
    for run, code in zip(runs, run_processes(directory, jobs), strict=True):
        run["returnCode"] = code
    summary = ensemble_summary(directory, runs, time.monotonic() - start)
    if summary["winner"] is None:
        raise RuntimeError(f"所有进程均无已核验完赛。请查看 {directory / 'ensemble.json'}。")
    print(f"最快进程 {summary['winner']}，汇总 {directory / 'ensemble.json'}", flush=True)


def main() -> int:
    args = parser().parse_args()
    try:
        directory = output_dir(args.experiment, args.out_dir)
        print(f"实验输出 {directory}", flush=True)
        if args.experiment == "compare":
            stage, _ = configure(SUBMODULE, (args.resources or SUBMODULE / "mirror").resolve(),
                                 args.node_modules.resolve() if args.node_modules else None)
            command = [sys.executable, str(stage / "kart-train/webclone/rl/trajectory_physics.py"),
                       str(args.left.resolve()), str(args.right.resolve()), "--out", str(directory / "comparison.json")]
            subprocess.run(command, env=engine_environment(stage), check=True)
        else:
            cpu = available_cpus()
            print(f"CPU 配置 {json.dumps(cpu)}", flush=True)
            if args.experiment == "bench-cpu":
                bench_cpu(args, directory, cpu)
            else:
                launch_search(args, directory, cpu["auto_workers"])
        return 0
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"kart-search-lab: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
