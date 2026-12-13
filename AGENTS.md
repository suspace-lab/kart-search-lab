# AGENTS.md — Kart Search Lab

This repository (`suspace-lab/kart-search-lab`) runs standalone trajectory search, CPU throughput benchmarks, W&B telemetry, and automated GCP Compute Engine jobs for KartSim.

## Repository Layout

- `upstream/kartsim/` — Git submodule pinned to the upstream KartSim commit. Do **not** edit files inside `upstream/kartsim/` directly; place modifications in `patches/native-search.patch` or `overlay/`.
- `patches/` & `overlay/` — Applied cleanly into a disposable `.build/<hash>/` directory at runtime by `scripts/run_search.py`.
- `scripts/` — Experiment launchers (`archive-smoke.sh`, `archive-scale.sh`, `archive-ensemble.sh`, `pulse-scratch.sh`, `pulse-seeded.sh`, `bench-cpu.sh`, `compare.sh`), core runners (`run_search.py`, `experiments.py`, `parallel_search.py`, `cpu_workers.py`, `wandb_metrics.py`), remote bootstrap (`remote-setup.sh`), and GCP compute automation (`gcp_compute.py`, `gcp-job.sh`, `gcp-worker-entrypoint.sh`).
- `tests/` — Python `unittest` suite covering CPU cgroup detection, experiment presets, W&B metric filtering, and GCP job command generation.

## Environment & Commands

- **Bootstrap (Antigravity Remote or fresh Linux host):**
  ```sh
  bash scripts/remote-setup.sh
  ```
- **Run all unit tests:**
  ```sh
  .venv/bin/python -m unittest discover -s tests -p 'test_*.py'
  ```
- **Local / Remote Sandbox search (requires p3553 resource mirror):**
  ```sh
  scripts/archive-smoke.sh --resources "$KART_RESOURCES_DIR"
  ```
- **GCP Compute Engine automation (Spot / high-CPU VMs with GCS sync & auto-shutdown):**
  ```sh
  # 1. One-time upload of p3553 resource mirror to GCS (optional, speeds up VM boot)
  scripts/gcp-job.sh sync-resources --resources /path/to/mirror --bucket gs://<bucket>

  # 2. Launch a reproducible job on a GCE Spot VM (defaults to c2d-highcpu-32, auto-deletes on exit)
  scripts/gcp-job.sh launch archive-scale --bucket gs://<bucket> --wandb online -- --max-ticks 640000000

  # 3. Inspect running jobs, stream logs, or pull artifacts from GCS
  scripts/gcp-job.sh status
  scripts/gcp-job.sh logs <instance-name>
  scripts/gcp-job.sh pull <job-id> --bucket gs://<bucket>
  ```

## Security & Hygiene Rules (Public Repository)

- This is a **public** GitHub repository. Never commit API keys, tokens, GCP service account JSON files, `.env` files, or private session credentials.
- Store `WANDB_API_KEY` in GCP Secret Manager (default secret name: `wandb-api-key`) or Antigravity Project Environment / Network Secrets.
- Keep `child_environment()` in `scripts/run_search.py` stripping cloud credentials (`WANDB_*`, `GH_TOKEN`, `GITHUB_TOKEN`, `GOOGLE_APPLICATION_CREDENTIALS`, `CLOUDSDK_AUTH_ACCESS_TOKEN`) from simulator/build subprocesses.
- Never hardcode personal account emails or private keys in scripts or configs; read GCP settings from CLI flags or environment variables (`GCP_PROJECT`, `GCP_ZONE`, `KART_GCP_BUCKET`, `KART_RESOURCES_GCS`).
