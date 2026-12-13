import os
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from run_search import child_environment
from wandb_metrics import WandbMetrics, scalar_metrics


class MetricsTest(unittest.TestCase):
    def test_checkpoint_keeps_only_known_scalars(self):
        data = {
            "simulatedTicks": 10_000_000, "finestTicks": 16,
            "continuousFinishMs": 114060.5, "wallTicks": 0,
            "path": "/tmp/trajectory.json", "seed": "local seed",
            "activeCells": float("nan"), "launchExceed": True,
        }
        self.assertEqual(scalar_metrics("checkpoint", data), {
            "search/sim_ticks": 10_000_000, "search/finest_action_ticks": 16,
            "race/continuous_finish_ms": 114060.5, "physics/wall_ticks": 0,
        })

    def test_search_children_do_not_inherit_remote_credentials(self):
        with patch.dict(os.environ, {"WANDB_API_KEY": "unit-test", "GITHUB_TOKEN": "unit-test",
                                     "GH_TOKEN": "unit-test",
                                     "GOOGLE_APPLICATION_CREDENTIALS": "/tmp/sa.json",
                                     "CLOUDSDK_AUTH_ACCESS_TOKEN": "unit-test",
                                     "KART_RESOURCE_ROOT": "resources"}):
            self.assertEqual(child_environment()["KART_RESOURCE_ROOT"], "resources")
            for key in ("WANDB_API_KEY", "GITHUB_TOKEN", "GH_TOKEN",
                        "GOOGLE_APPLICATION_CREDENTIALS", "CLOUDSDK_AUTH_ACCESS_TOKEN"):
                self.assertNotIn(key, child_environment())

    def test_wandb_records_verified_checkpoints_with_simulation_ticks(self):
        client = Mock()
        client.init.return_value.summary = {}
        with patch.dict(sys.modules, {"wandb": client}):
            tracker = WandbMetrics("offline", "upstream-pin")
            tracker("configuration", {"track": "village_R01", "secret": "unit-test"})
            tracker("checkpoint", {"simulatedTicks": 10_000_000, "nitroUsed": 1,
                                   "continuousFinishMs": 112000.25})
            tracker("final", {"simulatedTicks": 10_000_000, "continuousFinishMs": 112000.25})
            tracker.finish(0)
        self.assertEqual(client.init.call_args.kwargs["config"],
                         {"track": "village_R01", "upstream_commit": "upstream-pin"})
        self.assertEqual(client.init.return_value.log.call_args_list[0].args[0],
                         {"search/sim_ticks": 10_000_000, "race/continuous_finish_ms": 112000.25})
        self.assertEqual(client.init.return_value.summary["race/continuous_finish_ms"], 112000.25)
        client.init.return_value.finish.assert_called_once_with(exit_code=0)


if __name__ == "__main__":
    unittest.main()
