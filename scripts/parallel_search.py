"""Run independent native searches under one CPU allocation."""
from __future__ import annotations

from contextlib import ExitStack
import json
import math
import os
from pathlib import Path
import shutil
import signal
import subprocess
from typing import Any


def worker_plan(capacity: int, processes: int | None, threads: int | None) -> list[int]:
    # On larger hosts, trade very wide individual searches for more independent attempts.
    if processes is None:
        processes = max(1, min(8, capacity // (threads or 8)))
    if threads is not None and processes == 1:
        return [threads]
    if processes > capacity or (threads is not None and processes * threads > capacity):
        raise ValueError(f"多进程申请超过当前任务的 {capacity} 个可用 CPU。")
    if threads is not None:
        return [threads] * processes
    base, extra = divmod(capacity, processes)
    return [base + int(index < extra) for index in range(processes)]


def handle_termination(signum: int, _frame: Any) -> None:
    raise SystemExit(128 + signum)


def run_processes(directory: Path, jobs: list[tuple[Path, list[str]]]) -> list[int]:
    workers: list[subprocess.Popen] = []
    with ExitStack() as logs:
        previous = signal.signal(signal.SIGTERM, handle_termination)
        try:
            for path, command in jobs:
                log = logs.enter_context((path / "search.log").open("w", encoding="utf-8"))
                env = os.environ.copy()
                env.setdefault("WANDB_RUN_GROUP", directory.name)
                prefix = env.get("WANDB_NAME")
                env["WANDB_NAME"] = f"{prefix}-{path.name}" if prefix else path.name
                env.pop("WANDB_RUN_ID", None)
                print(f"启动 {path.name}，日志 {path / 'search.log'}", flush=True)
                workers.append(subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                                env=env, start_new_session=os.name != "nt"))
            return [worker.wait() for worker in workers]
        except BaseException:
            for worker in workers:
                if worker.poll() is None:
                    try:
                        if os.name == "nt":
                            worker.terminate()
                        else:
                            os.killpg(worker.pid, signal.SIGTERM)
                    except ProcessLookupError:
                        pass
            for worker in workers:
                worker.wait()
            raise
        finally:
            signal.signal(signal.SIGTERM, previous)


def ensemble_summary(directory: Path, runs: list[dict[str, Any]], elapsed: float) -> dict[str, Any]:
    winner = None
    for run in runs:
        run_dir = directory / run["name"]
        run["status"] = "failed"
        if run["returnCode"] != 0:
            continue
        try:
            metrics = json.loads((run_dir / "metrics.json").read_text(encoding="utf-8"))
            run["simulatedTicks"] = metrics["search"]["ticks"]
            if metrics.get("status") == "budget_complete_without_finish":
                run["status"] = "no_finish"
                continue
            verify, result = metrics["verification"], metrics["optimized"]
            finish = result["continuousFinishMs"]
            if (verify["done"] != "finished" or verify["rescues"] != 0 or verify["standardErrors"] != 0
                    or verify["bitExact"] is not True or not math.isfinite(finish) or finish <= 0
                    or not (run_dir / "best.json").is_file()):
                continue
            run.update(status="verified", raceMs=result["raceMs"], continuousFinishMs=finish)
        except (OSError, TypeError, KeyError, ValueError):
            continue
        if winner is None or finish < winner["continuousFinishMs"]:
            winner = run
    summary = {"elapsedSeconds": elapsed, "totalWorkerThreads": sum(run["threads"] for run in runs),
               "reportedSimulatedTicks": sum(run.get("simulatedTicks", 0) for run in runs), "runs": runs,
               "winner": winner["name"] if winner else None}
    if winner is not None:
        partial = directory / "best.json.part"
        shutil.copyfile(directory / winner["name"] / "best.json", partial)
        partial.replace(directory / "best.json")
    (directory / "ensemble.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary
