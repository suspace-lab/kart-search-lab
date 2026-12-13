import base64
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from gcp_compute import (
    ENTRYPOINT,
    build_create_instance_command,
    encode_args,
    normalize_bucket,
    parse_argv,
    sanitize_instance_name,
    validate_resources_dir,
)


class GcpComputeTest(unittest.TestCase):
    def test_normalize_bucket_accepts_bare_and_gs_uri(self):
        self.assertEqual(normalize_bucket("my-kart-bucket"), "gs://my-kart-bucket")
        self.assertEqual(normalize_bucket("gs://my-kart-bucket/"), "gs://my-kart-bucket")
        for invalid in ("", "gs://", "gs://my-bucket/subdir", "UPPER_CASE"):
            with self.subTest(invalid=invalid):
                with self.assertRaises(ValueError):
                    normalize_bucket(invalid)

    def test_sanitize_instance_name_enforces_rfc1035(self):
        self.assertEqual(sanitize_instance_name("Kart_Archive_Scale_2026"), "kart-archive-scale-2026")
        self.assertTrue(sanitize_instance_name("123-job").startswith("k-"))
        self.assertLessEqual(len(sanitize_instance_name("a" * 80)), 63)

    def test_validate_resources_dir_checks_required_files(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            with self.assertRaises(ValueError):
                validate_resources_dir(root)
            (root / "p3553").mkdir()
            (root / "__p3553").mkdir()
            (root / "__p3553" / "resources").write_text("{}")
            (root / "__p3553" / "archive-index").write_text("{}")
            self.assertEqual(validate_resources_dir(root), root.resolve())

    def test_create_instance_command_encodes_metadata_without_secrets(self):
        extra = ["--max-ticks", "640000000", "--track", "village_R01"]
        cmd = build_create_instance_command(
            instance_name="kart-archive-scale-test",
            zone="us-central1-a",
            machine_type="c2d-highcpu-32",
            disk_size_gb=50,
            spot=True,
            preempt_action="STOP",
            project="demo-project",
            service_account=None,
            job_id="archive-scale-test",
            repo_url="https://github.com/suspace-lab/kart-search-lab.git",
            git_ref="4e087e3",
            experiment="archive-scale",
            extra_args=extra,
            bucket="gs://kart-lab-bucket",
            resources_gcs="gs://kart-lab-bucket/resources/p3553",
            seed_gcs=None,
            wandb_mode="online",
            wandb_secret="wandb-api-key",
            wandb_project="kart-search-lab",
            wandb_entity=None,
            sync_interval=120,
            auto_shutdown="delete",
            startup_script=ENTRYPOINT,
        )
        self.assertIn("--provisioning-model=SPOT", cmd)
        self.assertIn("--machine-type=c2d-highcpu-32", cmd)
        self.assertIn("--project=demo-project", cmd)
        self.assertIn(f"--metadata-from-file=startup-script={ENTRYPOINT}", cmd)

        meta_flag = next(arg for arg in cmd if arg.startswith("--metadata="))
        self.assertTrue(meta_flag.startswith("--metadata=^@^"))
        pairs = dict(item.split("=", 1) for item in meta_flag[len("--metadata=^@^"):].split("@"))
        self.assertEqual(pairs["kart-job-id"], "archive-scale-test")
        self.assertEqual(pairs["kart-git-ref"], "4e087e3")
        self.assertEqual(pairs["kart-wandb-secret"], "wandb-api-key")
        self.assertEqual(pairs["kart-auto-shutdown"], "delete")
        decoded = json.loads(base64.b64decode(pairs["kart-experiment-args-b64"]).decode("utf-8"))
        self.assertEqual(decoded, extra)
        self.assertNotIn("WANDB_API_KEY", meta_flag)

    def test_on_demand_omits_spot_flags(self):
        cmd = build_create_instance_command(
            instance_name="kart-smoke",
            zone="us-central1-a",
            machine_type="c2d-highcpu-16",
            disk_size_gb=50,
            spot=False,
            preempt_action="STOP",
            project=None,
            service_account="worker@demo.iam.gserviceaccount.com",
            job_id="smoke-1",
            repo_url="https://github.com/suspace-lab/kart-search-lab.git",
            git_ref="main",
            experiment="archive-smoke",
            extra_args=[],
            bucket=None,
            resources_gcs=None,
            seed_gcs=None,
            wandb_mode="off",
            wandb_secret="wandb-api-key",
            wandb_project=None,
            wandb_entity=None,
            sync_interval=60,
            auto_shutdown="stop",
            startup_script=ENTRYPOINT,
        )
        self.assertNotIn("--provisioning-model=SPOT", cmd)
        self.assertIn("--service-account=worker@demo.iam.gserviceaccount.com", cmd)

    def test_parser_supports_all_subcommands_and_remainder_args(self):
        with patch.dict("os.environ", {"KART_GCP_BUCKET": "gs://demo-bucket"}):
            parsed, extra = parse_argv([
                "launch", "archive-ensemble", "--dry-run", "--", "--max-ticks", "20000000", "--processes", "4",
            ])
        self.assertEqual(parsed.command, "launch")
        self.assertEqual(parsed.experiment, "archive-ensemble")
        self.assertTrue(parsed.dry_run)
        self.assertEqual(extra, ["--max-ticks", "20000000", "--processes", "4"])
        self.assertEqual(encode_args(["--a", "1"]), base64.b64encode(b'["--a", "1"]').decode("ascii"))
        with self.assertRaises(ValueError):
            parse_argv(["status", "--", "--max-ticks", "10"])


if __name__ == "__main__":
    unittest.main()
