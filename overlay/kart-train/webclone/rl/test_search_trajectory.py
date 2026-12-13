"""Search inputs, value fitting, forward modes, and independent replay verification."""
from dataclasses import replace
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import fingering
import native_engine
import search_trajectory as search
from trajectory_physics import decompose


def sample_ticks():
    return [
        {"tick": 0, "timeMs": 0, "edges": [{"action": 2, "down": True}, {"action": 0, "down": True}]},
        {"tick": 1, "timeMs": 16, "edges": [
            {"action": 2, "down": False}, {"action": 5, "down": True}, {"action": 2, "down": True},
            {"action": 5, "down": False}, {"action": 8, "down": True}, {"action": 8, "down": False}]},
        {"tick": 2, "timeMs": 32, "edges": []},
        {"tick": 3, "timeMs": 48, "edges": [{"action": 0, "down": False}, {"action": 1, "down": True}]},
    ]


class CodecTest(unittest.TestCase):
    def test_python_round_trip_keeps_interleaved_pulses_and_empty_ticks(self):
        ticks = sample_ticks()
        text = search.encode_edges(ticks)
        self.assertIn("6 2 0 5 1 2 1 5 0 8 1 8 0", text)
        self.assertEqual(search.decode_edges(text), ticks)

    def test_cpp_switch_codec_preserves_the_original_event_order(self):
        program = native_engine.binary(search=True)
        if program is None:
            self.skipTest("kart-native-search is not built")
        prefix = search.load_seed(search.SEED_PREFIX)["ticks"]
        for ticks in (sample_ticks(), prefix):
            with self.subTest(length=len(ticks)):
                source = search.encode_edges(ticks)
                round_trip = subprocess.run([program, "--roundtrip"], input=source, text=True,
                                            capture_output=True, check=True)
                self.assertEqual(search.decode_edges(round_trip.stdout), ticks)
        invalid = subprocess.run([program, "--roundtrip"], input="1\n1 5 2\n", text=True, capture_output=True)
        self.assertNotEqual(invalid.returncode, 0)

    def test_malformed_edges_are_refused(self):
        for text in ("", "2\n0\n", "1\n1\n", "1\n1 2 2\n", "1\n1 99 1\n", "1\n1 11 1\n", "1\n0 4 1\n"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                search.decode_edges(text)

    def test_export_has_standard_timing_config_and_explicit_boost(self):
        race = search.Race()
        ticks = sample_ticks()
        data = search.export_data(race, ticks, 48)
        self.assertEqual(fingering.standard_problems(data), [])
        self.assertEqual(fingering.ranking_problems(data, len(fingering.encode(data))), [])
        self.assertFalse(fingering.dual_boost_auto(data))
        self.assertEqual(search.Race.from_seed(data), race)
        self.assertEqual(data["ticks"], ticks)
        self.assertEqual(data["race"]["raceMs"], 48)

    def test_input_hash_is_sensitive_to_edge_order_and_tick_length(self):
        race = search.Race()
        ticks = sample_ticks()
        digest = search.input_hash(race, ticks)
        self.assertEqual(digest, search.input_hash(replace(race, track="VILLAGE_r01"), ticks))
        self.assertNotEqual(digest, search.input_hash(race, ticks, 8))
        self.assertNotEqual(digest, search.input_hash(replace(race, personal_nitro=False), ticks))
        ticks[1]["edges"].reverse()
        self.assertNotEqual(digest, search.input_hash(race, ticks))


class FinishTest(unittest.TestCase):
    def test_same_tick_requires_strict_continuous_improvement(self):
        best = search.Finish.parse(("48", "4", "58"))
        self.assertTrue(search.Finish.parse(("48", "4", "57.9998")).improves(best))
        self.assertTrue(search.Finish.parse(("48", "4", "57.99995")).improves(best))
        self.assertFalse(best.improves(best))
        self.assertTrue(search.Finish.parse(("32", "3", "48")).improves(best))
        self.assertFalse(search.Finish.parse(("48", "4", "48")).improves(search.Finish.parse(("32", "3", "48"))))
        self.assertFalse(search.Finish.parse(("64", "5", "64")).improves(best))

    def test_crossing_must_be_finite_and_in_the_finish_tick(self):
        for fields in (("49", "4", "53"), ("48", "4", "64.01"), ("48", "4", "47.99"), ("48", "4", "nan")):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                search.Finish.parse(fields)


class SeedTest(unittest.TestCase):
    def test_a_fork_preserves_the_prefix_and_changes_the_generated_tail(self):
        previous = sample_ticks()
        regenerated = sample_ticks()
        regenerated[3]["edges"] = []
        self.assertEqual(search.first_changed_tick(previous, regenerated, 2), 3)
        self.assertEqual(search.first_changed_tick(previous, previous[:-1], 2), 3)
        with self.assertRaisesRegex(ValueError, "没有产生"):
            search.first_changed_tick(previous, previous, 2)
        regenerated[1]["edges"] = []
        with self.assertRaisesRegex(ValueError, "改变了快照之前"):
            search.first_changed_tick(previous, regenerated, 2)

    def test_auto_flag_and_legacy_source_convert_using_the_existing_tool(self):
        data = search.export_data(search.Race(), sample_ticks(), 48)
        automatic = {**data, "race": {**data["race"], "dualBoostAuto": True}}
        with mock.patch.object(search.fingering_sim, "dual_boost_taps", return_value=(data, {"taps": 1})) as taps:
            self.assertIs(search.explicit_seed(automatic), data)
            taps.assert_called_once_with(automatic)
            self.assertIs(search.explicit_seed(data), data)
            self.assertEqual(taps.call_count, 1)
        prefix = search.load_seed(search.SEED_PREFIX)
        self.assertTrue(fingering.dual_boost_auto(prefix))
        self.assertEqual(len(prefix["ticks"]), 1700)

    def test_diagnostic_states_can_detect_a_missing_booster_tap(self):
        ticks = sample_ticks()
        for tick, mode in zip(ticks, (0, 3, 3, 10)):
            tick["state"] = [0] * 8 + [mode, 0]
        # The original nitro press starts the burn. It cannot arm the second stage.
        self.assertTrue(search.recorded_automatic_dual(ticks))
        ticks[2]["edges"] = [{"action": 5, "down": True}, {"action": 5, "down": False}]
        self.assertFalse(search.recorded_automatic_dual(ticks))

    def test_selection_uses_replay_results_and_matching_configuration(self):
        race = search.Race()
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            demos = folder / "demos"
            demos.mkdir()
            candidates = {
                folder / "false-record.json": (race, 1),
                demos / "best.json": (race, 99_999),
                folder / "slow.json": (race, 5),
                folder / "other-speed.json": (replace(race, speed=6), 3),
                folder / "other-kart.json": (replace(race, kart=1), 2),
                folder / "other-laps.json": (replace(race, laps=1), 4),
            }
            for path, (entry, declared) in candidates.items():
                path.write_bytes(fingering.encode(search.export_data(entry, sample_ticks(), declared)))
            (folder / "malformed.json").write_text("{", "utf-8")
            outcomes = [search.Replay(4, 1, 64, 0, 0, []), search.Replay(4, 0, 0, 0, 0, []),
                        search.Replay(5, 1, 80, 0, 0, [])]
            with mock.patch.object(search.config, "LOCAL", folder), mock.patch.object(
                    search, "replay_native", side_effect=outcomes) as replay:
                chosen, data = search.choose_seed(race, None, None, "native", "scene", folder)
            self.assertEqual(chosen, demos / "best.json")
            self.assertEqual(data["race"]["raceMs"], 99_999)
            self.assertEqual(replay.call_count, 3)

    def test_8ms_seed_is_rejected_without_retiming(self):
        data = search.export_data(search.Race(), sample_ticks(), 24)
        data["timing"]["tickMs"] = 8
        for tick in data["ticks"]:
            tick["timeMs"] = tick["tick"] * 8
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "seed.json"
            path.write_text(json.dumps(data), "utf-8")
            with self.assertRaisesRegex(ValueError, "8 ms"):
                search.load_seed(path)

    def test_native_explicit_seed_requires_a_complete_race(self):
        race = search.Race()
        native = native_engine.binary()
        program = native_engine.binary(search=True)
        track = search.CLIENT / f"{race.track}-track.1s"
        if not native or not program or not track.is_file() or not (search.config.SITE / "p3553").is_dir():
            self.skipTest("local native build and Village Highway resources are required")
        _, scene, _ = search.prepare(race, native)
        with tempfile.TemporaryDirectory() as directory:
            edges = Path(directory) / "prefix.edges"
            edges.write_text(search.encode_edges(sample_ticks()), "ascii")
            result = subprocess.run([program, scene, edges, directory, "0.1", "1"],
                                    capture_output=True, text=True, check=False)
        self.assertNotEqual(0, result.returncode)
        self.assertIn("explicit seed did not finish", result.stderr)
        self.assertNotIn("PREFIX", result.stdout)


class ValueModelTest(unittest.TestCase):
    def test_native_ridge_filters_samples_and_bounds_ood_extrapolation(self):
        program = native_engine.binary(search=True)
        if program is None:
            self.skipTest("kart-native-search is not built")
        subprocess.run([program, "--test-ridge"], check=True, timeout=10)

    def test_native_four_channel_edges_protect_acceleration(self):
        program = native_engine.binary(search=True)
        if program is None:
            self.skipTest("kart-native-search is not built")
        subprocess.run([program, "--test-controls"], check=True, timeout=10)

    def test_archive_unit_and_exact_milestone_schedule(self):
        self.assertEqual(tuple(search.scaling_ticks(640_000_000)),
                         (10_000_000, 20_000_000, 40_000_000, 80_000_000,
                          160_000_000, 320_000_000, 640_000_000))
        self.assertEqual(tuple(search.scaling_ticks(17_000_000)), (10_000_000, 17_000_000))
        self.assertEqual(tuple(search.scaling_ticks(100)), (100,))
        program = native_engine.binary(search=True)
        if program is None:
            self.skipTest("kart-native-search is not built")
        subprocess.run([program, "--test-archive"], check=True, timeout=10)


    def test_native_village_geodesic_is_supported_and_shorter_than_center(self):
        race = search.Race()
        native = native_engine.binary()
        program = native_engine.binary(search=True)
        track = search.CLIENT / f"{race.track}-track.1s"
        if not native or not program or not track.is_file() or not (search.config.SITE / "p3553").is_dir():
            self.skipTest("local native build and Village Highway resources are required")
        _, scene, _ = search.prepare(race, native)
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([program, scene, "--test-geodesic", directory, "1", "1"],
                                    check=True, capture_output=True, text=True, timeout=10)
        geometry = json.loads(result.stdout.split(" ", 1)[1])
        self.assertEqual(geometry["fallbackNodes"], 0)
        self.assertEqual(geometry["unsupportedSlices"], 0)
        self.assertEqual(geometry["lanes"], 23)
        self.assertLess(geometry["lapMetres"], geometry["totalMetres"])
        self.assertLess(geometry["totalMetres"], geometry["centerMetres"])

    def test_symmetric_3d_decomposition_closes_the_time_gap(self):
        result = decompose(7500, 103000, 7000, 91500)
        self.assertAlmostEqual(result["distanceMs"] + result["speedMs"], 11500)
        reverse = decompose(7000, 91500, 7500, 103000)
        for key in result:
            self.assertAlmostEqual(result[key], -reverse[key])


@unittest.skipUnless(os.environ.get("KART_SEARCH_INTEGRATION"), "requires real Village assets and a search budget")
class ForwardIntegrationTest(unittest.TestCase):
    def run_search(self, folder, label, mode, budget):
        output = folder / f"{label}-best.json"
        metrics = folder / f"{label}-metrics.json"
        result = subprocess.run(
            [sys.executable, search.__file__, *mode, "--laps", "1", "--threads", "10",
             "--budget-seconds", str(budget), "--out", str(output), "--metrics", str(metrics)],
            capture_output=True, text=True, timeout=budget + 120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = json.loads(metrics.read_text("utf-8"))
        trajectory = search.load_seed(output)
        self.assertFalse(fingering.dual_boost_auto(trajectory))
        physical = report["optimized"]
        self.assertEqual(sum(physical["physicsStateTicks"].values()), len(trajectory["ticks"]))
        self.assertAlmostEqual(sum(sector["actual3DMeters"] for sector in physical["segments"]),
                               physical["actual3DMetersAtFinish"], places=6)
        self.assertEqual(report["verification"],
                         dict(ticks=len(trajectory["ticks"]), done="finished", rescues=0,
                              bitExact=True, assistedTaps=0, standardErrors=0))
        return output, report

    def test_archive_cold_checkpoint_replays_exactly(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "best.json"
            metrics = Path(directory) / "metrics.json"
            run = subprocess.run([sys.executable, search.__file__, "--algorithm", "archive-scale",
                                  "--from-scratch", "--max-ticks", "10000000", "--track", "village_R01",
                                  "--kart", "1587", "--threads", "10", "--out", str(target),
                                  "--metrics", str(metrics)], capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            report = json.loads(metrics.read_text("utf-8"))
            self.assertIsNone(report["seedInputHash"])
            self.assertEqual(report["search"]["ticks"], 10_000_000)
            self.assertEqual(len(report["checkpoints"]), 1)
            checkpoint = report["checkpoints"][0]
            self.assertEqual(checkpoint["simulatedTicks"], 10_000_000)
            self.assertTrue(checkpoint["bitExact"])
            self.assertEqual(checkpoint["assistedTaps"], 0)
            self.assertEqual(fingering.standard_problems(search.load_seed(Path(checkpoint["path"]))), [])


    def test_native_pulse_icem_finishes_from_zero_and_from_a_fork(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            seed, scratch = self.run_search(folder, "scratch", ["--from-scratch"], 40)
            self.assertIsNone(scratch["seedInputHash"])
            self.assertEqual(scratch["geodesic"]["fallbackNodes"], 0)
            self.assertEqual(scratch["rounds"][0]["beamWidth"], 10)
            first = scratch["rounds"][0]
            self.assertEqual((first["horizonTicks"], first["pulseParameters"]), (152, 11))
            self.assertEqual(first["hotCandidates"], 0)
            self.assertEqual((first["mode"], first["startGate"], first["startTick"]), ("global", 0, 0))
            complete = next(r for r in scratch["rounds"] if r["mode"] == "global" and r["finishes"])
            self.assertEqual(complete["reachedGate"], len(complete["gates"]) - 1)
            self.assertIn("firstRound", scratch)
            positions = [gate["progressMetres"] for gate in complete["gates"]]
            spacings = {hi - lo for lo, hi in zip(positions, positions[1:-1])}
            self.assertEqual(spacings, {27})
            self.assertGreater(complete["lookaheadDecisions"], 0)
            self.assertEqual(complete["coveredGates"], sum(gate["samples"] > 0 for gate in complete["gates"]))
            self.assertGreaterEqual(complete["coveredGates"] / complete["totalGates"], 0.95)
            self.assertEqual(scratch["optimized"]["unsafeNitroForwardUps"], 0)
            self.assertLessEqual(scratch["optimized"]["hardWallTicks"], scratch["optimized"]["wallTicks"])
            self.assertGreater(scratch["optimized"]["minimumCornerKmh"], 0)
            self.assertGreater(scratch["optimized"]["driftPct"], 0)
            self.assertGreater(complete["newEliteSamples"], 0)
            self.assertLessEqual(complete["newEliteSamples"], complete["finishes"] * len(complete["gates"]))
            _, seeded = self.run_search(folder, "seeded", ["--seed", str(seed)], 40)
            self.assertTrue(all(r["mode"] == "fork" for r in seeded["rounds"]))
            fork = next(r for r in seeded["rounds"] if r["finishes"])
            self.assertGreater(fork["startTick"], 0)
            self.assertEqual(fork["reachedGate"], len(fork["gates"]) - 1)
            self.assertEqual(seeded["optimized"]["unsafeNitroForwardUps"], 0)
            # Each selected fork has a generated suffix through the finish and a tick-0 replay.
            for improvement in seeded["improvements"]:
                if improvement["phase"] == "fork":
                    start, end = improvement["window"]
                    self.assertGreaterEqual(improvement["firstChangedTick"], start)
                    self.assertEqual(end, improvement["ticks"])


class ReplayTest(unittest.TestCase):
    def test_bitwise_comparison_flags_signed_zero_and_terminal_differences(self):
        row = ("0000000000000000",) * len(search.STATE_NAMES)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "states.txt"
            path.write_text("S " + " ".join(row) + "\nE 1 1 16 0 0\n", "ascii")
            native = search.parse_replay(path)
        native.require_finish(0, 1)
        search.compare_replays(native, replace(native))
        with self.assertRaisesRegex(ValueError, "第 0 拍的 x"):
            search.compare_replays(native, replace(native, states=[("8000000000000000", *row[1:])]))
        for invalid in (replace(native, done=0), replace(native, rescues=1), replace(native, clock_ms=32)):
            with self.subTest(replay=invalid), self.assertRaises(ValueError):
                invalid.require_finish(0, 1)


if __name__ == "__main__":
    unittest.main()
