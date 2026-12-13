"""Map verified search events to an allowlist of W&B scalars."""
from __future__ import annotations

import math
import os
from typing import Any

EVENT_PREFIX = "KART_SEARCH_EVENT "
PROGRESS = {
    "simulatedTicks": "search/sim_ticks",
    "elapsedSeconds": "search/elapsed_seconds",
    "activeCells": "search/active_cells",
    "furthestGate": "search/furthest_gate",
    "workerThreads": "search/worker_threads",
    "nativeTicksPerSecond": "search/ticks_per_second",
    "nativeCpuSeconds": "search/native_cpu_seconds",
    "nativeAvgCpuCores": "search/native_avg_cpu_cores",
    "timeBoundPrunes": "search/time_bound_prunes",
    "capacityRejects": "search/capacity_rejects",
    "finestTicks": "search/finest_action_ticks",
    "incumbentUpdates": "search/incumbent_updates",
}
PERFORMANCE = {
    "raceMs": "race/race_ms",
    "continuousFinishMs": "race/continuous_finish_ms",
    "actual3DMetersAtFinish": "race/distance_m",
    "actual3DMeanKmh": "race/mean_speed_kmh",
    "nitroGained": "physics/nitro_gained",
    "nitroReleased": "physics/nitro_used",
    "dualNitroActivations": "physics/dual_activations",
    "driftTaps": "physics/mini_boosts",
    "exceedReleased": "physics/exceed_activations",
    "launchExceed": "physics/launch_exceed",
    "wallTicks": "physics/wall_ticks",
    "hardWallTicks": "physics/hard_wall_ticks",
    "bothDirectionPct": "physics/both_direction_pct",
    "state2Pct": "physics/state_2_pct",
}
CONFIG = {"algorithm", "track", "kart", "laps", "threads", "maxTicks", "budgetSeconds", "rngSeed",
          "saveState", "resumeState"}


def scalar_metrics(kind: str, record: dict[str, Any]) -> dict[str, int | float]:
    if kind not in {"progress", "incumbent", "checkpoint", "final"}:
        return {}
    fields = PROGRESS if kind == "progress" else PROGRESS | PERFORMANCE
    return {
        target: record[source]
        for source, target in fields.items()
        if type(record.get(source)) in (int, float) and math.isfinite(record[source])
    }


class WandbMetrics:
    def __init__(self, mode: str, upstream_commit: str):
        self.mode = mode
        self.upstream_commit = upstream_commit
        self.run = None

    def __call__(self, kind: str, record: dict[str, Any]) -> None:
        if kind == "configuration":
            import wandb

            config = {key: record[key] for key in CONFIG if key in record}
            config["upstream_commit"] = self.upstream_commit
            self.run = wandb.init(
                project=os.environ.get("WANDB_PROJECT", "kart-search-lab"),
                mode=self.mode,
                config=config,
                settings=wandb.Settings(console="off", disable_git=True, save_code=False,
                                        x_disable_stats=True, x_disable_meta=True, disable_job_creation=True),
            )
            self.run.define_metric("search/sim_ticks")
            for prefix in ("search/*", "race/*", "physics/*"):
                self.run.define_metric(prefix, step_metric="search/sim_ticks")
            return
        values = scalar_metrics(kind, record)
        if values and self.run is not None:
            self.run.log(values)
            if kind == "final":
                for name, value in values.items():
                    self.run.summary[name] = value

    def finish(self, exit_code: int) -> None:
        if self.run is not None:
            self.run.finish(exit_code=exit_code)
