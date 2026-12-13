import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from cpu_workers import available_cpus, cgroup_cpu_quota
from experiments import benchmark_row, default_sweep, output_dir, parser, search_command


class CpuCapacityTest(unittest.TestCase):
    def test_cgroup_v2_uses_nested_mount_and_tightest_ancestor(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            proc, mount = root / "proc", root / "mount with space"
            proc.mkdir()
            (mount / "child").mkdir(parents=True)
            (proc / "cgroup").write_text("0::/container/child\n")
            point = str(mount).replace(" ", r"\040")
            (proc / "mountinfo").write_text(f"24 17 0:21 /container {point} rw - cgroup2 none rw\n")
            (mount / "child" / "cpu.max").write_text("max 100000\n")
            (mount / "cpu.max").write_text("250000 100000\n")
            self.assertEqual(cgroup_cpu_quota(proc), 2.5)

    def test_cgroup_v1_reads_cpu_controller(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            proc, mount = root / "proc", root / "cpu"
            proc.mkdir()
            current = mount / "search"
            current.mkdir(parents=True)
            (proc / "cgroup").write_text("3:cpu,cpuacct:/search\n")
            (proc / "mountinfo").write_text(f"24 17 0:21 / {mount} rw - cgroup cpu rw,cpu,cpuacct\n")
            (current / "cpu.cfs_quota_us").write_text("600000\n")
            (current / "cpu.cfs_period_us").write_text("100000\n")
            self.assertEqual(cgroup_cpu_quota(proc), 6)

    def test_auto_workers_respect_affinity_quota_and_scheduler(self):
        with patch("cpu_workers.os.cpu_count", return_value=64), \
             patch("cpu_workers.os.process_cpu_count", return_value=12, create=True), \
             patch("cpu_workers.os.sched_getaffinity", return_value=set(range(8)), create=True), \
             patch("cpu_workers.cgroup_cpu_quota", return_value=3.5), \
             patch.dict("os.environ", {"SLURM_CPUS_PER_TASK": "6"}):
            self.assertEqual(available_cpus()["auto_workers"], 4)


class ExperimentTest(unittest.TestCase):
    def test_presets_keep_zero_seed_and_explicit_seed_separate(self):
        root = parser()
        archive = search_command(root.parse_args(["archive-scale", "--threads", "auto"]), Path("archive"), 12)
        self.assertIn("--from-scratch", archive)
        self.assertNotIn("--seed", archive)
        self.assertEqual(archive[archive.index("--max-ticks") + 1], "640000000")
        self.assertEqual(archive[archive.index("--threads") + 1], "12")
        fork = search_command(root.parse_args(["pulse-seeded", "--seed", "baseline.json"]), Path("fork"), 4)
        self.assertIn("--seed", fork)
        self.assertNotIn("--from-scratch", fork)
        self.assertEqual(fork[fork.index("--budget-seconds") + 1], "240")

    def test_default_benchmark_covers_available_cpu_count(self):
        self.assertEqual(default_sweep(10), [1, 2, 4, 8, 10])
        self.assertEqual(default_sweep(1), [1])

    def test_benchmark_reports_real_worker_load_and_exact_budget(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "metrics.json"
            checkpoint = dict(simulatedTicks=300, workerThreads=2, workerTicks=[125, 175],
                              elapsedSeconds=2, nativeCpuSeconds=3, nativeAvgCpuCores=1.5,
                              nativeTicksPerSecond=150, workerDispatchSeconds=1.7, activeCells=10)
            path.write_text(json.dumps({"checkpoints": [checkpoint]}))
            record = benchmark_row(path, 300, 2, 1, 3)
            self.assertEqual(record["worker_busy_count"], 2)
            self.assertEqual(record["native_avg_cpu_cores"], 1.5)
            self.assertIsNone(record["race_ms"])
            with self.assertRaises(ValueError):
                benchmark_row(path, 301, 2, 1, 3)

    def test_run_directory_protects_existing_results(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "best.json").touch()
            with self.assertRaises(ValueError):
                output_dir("archive-smoke", directory)


if __name__ == "__main__":
    unittest.main()
