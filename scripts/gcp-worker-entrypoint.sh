#!/usr/bin/env bash
# GCE startup script for ephemeral kart-search-lab compute jobs.
# Reads job parameters from GCE instance metadata and secrets from Secret Manager.
set -euo pipefail

LOG_FILE="/var/log/kart-search-job.log"
mkdir -p "$(dirname "$LOG_FILE")"
exec > >(tee -a "$LOG_FILE") 2>&1

META_URL="http://metadata.google.internal/computeMetadata/v1"
meta() {
  curl -fsSL -H "Metadata-Flavor: Google" "$META_URL/$1" 2>/dev/null || true
}

INSTANCE_NAME="$(meta instance/name)"
ZONE_FULL="$(meta instance/zone)"
ZONE="${ZONE_FULL##*/}"
PROJECT_ID="$(meta project/project-id)"

JOB_ID="$(meta instance/attributes/kart-job-id)"
REPO_URL="$(meta instance/attributes/kart-repo-url)"
GIT_REF="$(meta instance/attributes/kart-git-ref)"
EXPERIMENT="$(meta instance/attributes/kart-experiment)"
ARGS_B64="$(meta instance/attributes/kart-experiment-args-b64)"
GCS_BUCKET="$(meta instance/attributes/kart-gcs-bucket)"
RESOURCES_GCS="$(meta instance/attributes/kart-resources-gcs)"
SEED_GCS="$(meta instance/attributes/kart-seed-gcs)"
WANDB_MODE="$(meta instance/attributes/kart-wandb-mode)"
WANDB_SECRET="$(meta instance/attributes/kart-wandb-secret)"
WANDB_PROJECT="$(meta instance/attributes/kart-wandb-project)"
WANDB_ENTITY="$(meta instance/attributes/kart-wandb-entity)"
SYNC_INTERVAL="$(meta instance/attributes/kart-sync-interval)"
AUTO_SHUTDOWN="$(meta instance/attributes/kart-auto-shutdown)"

JOB_ID="${JOB_ID:-$INSTANCE_NAME}"
WANDB_MODE="${WANDB_MODE:-off}"
WANDB_SECRET="${WANDB_SECRET:-wandb-api-key}"
SYNC_INTERVAL="${SYNC_INTERVAL:-120}"
AUTO_SHUTDOWN="${AUTO_SHUTDOWN:-delete}"

WORK_DIR="/opt/kart-search-lab"
RES_DIR="/opt/kart-resources"
RUN_DIR="/opt/kart-runs/$JOB_ID"
SEED_LOCAL="/opt/kart-seed.json"
mkdir -p "$RUN_DIR"

echo "[gcp-worker] starting job=$JOB_ID instance=$INSTANCE_NAME zone=$ZONE project=$PROJECT_ID"
echo "[gcp-worker] repo=$REPO_URL ref=$GIT_REF experiment=$EXPERIMENT wandb=$WANDB_MODE auto_shutdown=$AUTO_SHUTDOWN"

export PATH="/snap/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH"

SYNC_PID=""
JOB_PID=""
FINAL_STATE="failed"
FINAL_CODE=1

write_status() {
  local state="$1"
  local code="$2"
  python3 - "$RUN_DIR/status.json" "$JOB_ID" "$INSTANCE_NAME" "$ZONE" "$GIT_REF" "$EXPERIMENT" "$state" "$code" <<'PY' || true
import json, sys, time
out, job_id, inst, zone, ref, exp, state, code = sys.argv[1:]
payload = {
    "jobId": job_id,
    "instance": inst,
    "zone": zone,
    "gitRef": ref,
    "experiment": exp,
    "state": state,
    "exitCode": int(code),
    "updatedAt": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
}
with open(out, "w", encoding="utf-8") as fh:
    json.dump(payload, fh, indent=2)
    fh.write("\n")
PY
}

upload_artifacts() {
  if [ -z "$GCS_BUCKET" ]; then
    return 0
  fi
  if ! command -v gcloud >/dev/null 2>&1; then
    echo "[gcp-worker] WARN: gcloud not found; cannot upload artifacts to $GCS_BUCKET"
    return 0
  fi
  local dest="${GCS_BUCKET%/}/runs/$JOB_ID"
  cp -f "$LOG_FILE" "$RUN_DIR/worker.log" 2>/dev/null || true
  gcloud storage rsync -r "$RUN_DIR" "$dest" --quiet || true
}

cleanup() {
  local code="$?"
  set +e
  trap - EXIT SIGTERM SIGINT
  if [ -n "$JOB_PID" ] && kill -0 "$JOB_PID" 2>/dev/null; then
    echo "[gcp-worker] signal received, forwarding SIGINT to job pid $JOB_PID..."
    kill -INT "$JOB_PID" 2>/dev/null || true
    for _ in $(seq 1 15); do
      kill -0 "$JOB_PID" 2>/dev/null || break
      sleep 1
    done
  fi
  if [ -n "$SYNC_PID" ] && kill -0 "$SYNC_PID" 2>/dev/null; then
    kill "$SYNC_PID" 2>/dev/null || true
    wait "$SYNC_PID" 2>/dev/null || true
  fi
  if [ "$FINAL_STATE" != "succeeded" ]; then
    FINAL_CODE="${FINAL_CODE:-$code}"
  fi
  echo "[gcp-worker] finalizing state=$FINAL_STATE exit_code=$FINAL_CODE"
  write_status "$FINAL_STATE" "$FINAL_CODE"
  upload_artifacts

  case "$AUTO_SHUTDOWN" in
    delete)
      echo "[gcp-worker] self-deleting GCE instance $INSTANCE_NAME ($ZONE)..."
      gcloud compute instances delete "$INSTANCE_NAME" --zone="$ZONE" --project="$PROJECT_ID" --quiet || shutdown -h now
      ;;
    stop)
      echo "[gcp-worker] shutting down VM..."
      shutdown -h now
      ;;
    keep)
      echo "[gcp-worker] auto_shutdown=keep; leaving VM running."
      ;;
    *)
      echo "[gcp-worker] unknown auto_shutdown=$AUTO_SHUTDOWN; shutting down VM."
      shutdown -h now
      ;;
  esac
}

trap cleanup EXIT SIGTERM SIGINT

write_status "bootstrapping" 0
upload_artifacts

# 1. Install system toolchain on Ubuntu 24.04 LTS.
export DEBIAN_FRONTEND=noninteractive
apt-get update -y -qq
apt-get install -y -qq git git-lfs build-essential python3 python3-venv python3-pip curl ca-certificates gnupg jq

NODE_MAJOR=0
if command -v node >/dev/null 2>&1; then
  NODE_MAJOR="$(node -v | sed -E 's/^v([0-9]+).*/\1/')"
fi
if [ "$NODE_MAJOR" -lt 22 ]; then
  echo "[gcp-worker] installing Node.js 22..."
  curl -fsSL https://deb.nodesource.com/setup_22.x | bash -
  apt-get install -y -qq nodejs
fi

echo "[gcp-worker] toolchain: python=$(python3 --version) node=$(node -v) g++=$(g++ --version | head -n 1)"

# 2. Clone repo and pin to exact requested ref.
rm -rf "$WORK_DIR"
GIT_LFS_SKIP_SMUDGE=1 git clone --recurse-submodules "$REPO_URL" "$WORK_DIR"
cd "$WORK_DIR"
if [ -n "$GIT_REF" ]; then
  git fetch --depth 1 origin "$GIT_REF" 2>/dev/null || git fetch origin "$GIT_REF" || true
  git checkout "$GIT_REF"
  GIT_LFS_SKIP_SMUDGE=1 git submodule update --init --recursive
fi

python3 -m venv .venv
.venv/bin/python -m pip install --quiet --upgrade pip
.venv/bin/python -m pip install --quiet -r requirements-wandb.txt

# 3. Hydrate p3553 game resources from GCS (fast internal network) or Git LFS fallback.
if [ -n "$RESOURCES_GCS" ]; then
  echo "[gcp-worker] syncing resources from $RESOURCES_GCS -> $RES_DIR..."
  mkdir -p "$RES_DIR"
  gcloud storage rsync -r "$RESOURCES_GCS" "$RES_DIR"
else
  echo "[gcp-worker] pulling p3553 resources from Git LFS..."
  git -C upstream/kartsim lfs install --local
  git -C upstream/kartsim lfs pull --include='mirror/p3553/*,mirror/__p3553/*'
  RES_DIR="$WORK_DIR/upstream/kartsim/mirror"
fi

# 4. Optional seed trajectory from GCS.
EXTRA_SEED_ARGS=()
if [ -n "$SEED_GCS" ]; then
  echo "[gcp-worker] downloading seed from $SEED_GCS -> $SEED_LOCAL..."
  gcloud storage cp "$SEED_GCS" "$SEED_LOCAL"
  EXTRA_SEED_ARGS=(--seed "$SEED_LOCAL")
fi

# 5. Fetch W&B API key from Secret Manager into memory only (never logged or saved to disk).
if [ "$WANDB_MODE" = "online" ] && [ -n "$WANDB_SECRET" ]; then
  echo "[gcp-worker] fetching W&B key from Secret Manager ($WANDB_SECRET)..."
  set +x
  WANDB_API_KEY="$(gcloud secrets versions access latest --secret="$WANDB_SECRET" --project="$PROJECT_ID")"
  export WANDB_API_KEY
  if [ -n "$WANDB_PROJECT" ]; then export WANDB_PROJECT; fi
  if [ -n "$WANDB_ENTITY" ]; then export WANDB_ENTITY; fi
fi

# 6. Decode extra experiment arguments from base64 JSON list.
EXTRA_ARGS=()
if [ -n "$ARGS_B64" ]; then
  while IFS= read -r -d '' item; do
    EXTRA_ARGS+=("$item")
  done < <(python3 - "$ARGS_B64" <<'PY'
import base64, json, sys
items = json.loads(base64.b64decode(sys.argv[1]).decode("utf-8"))
for item in items:
    sys.stdout.write(str(item) + "\0")
PY
)
fi

# 7. Periodic background artifact uploader.
if [ -n "$GCS_BUCKET" ] && [ "$SYNC_INTERVAL" -gt 0 ]; then
  (
    while true; do
      sleep "$SYNC_INTERVAL"
      write_status "running" 0
      upload_artifacts
    done
  ) &
  SYNC_PID="$!"
fi

# 8. Launch the requested experiment.
write_status "running" 0
upload_artifacts

CMD=(
  "$WORK_DIR/.venv/bin/python"
  "$WORK_DIR/scripts/experiments.py"
  "$EXPERIMENT"
  --resources "$RES_DIR"
  --out-dir "$RUN_DIR"
)
if [ "$EXPERIMENT" != "bench-cpu" ] && [ "$EXPERIMENT" != "compare" ]; then
  CMD+=(--wandb "$WANDB_MODE")
fi
if [ "${#EXTRA_SEED_ARGS[@]}" -gt 0 ]; then
  CMD+=("${EXTRA_SEED_ARGS[@]}")
fi
if [ "${#EXTRA_ARGS[@]}" -gt 0 ]; then
  CMD+=("${EXTRA_ARGS[@]}")
fi

echo "[gcp-worker] executing: ${CMD[*]}"
set +e
"${CMD[@]}" &
JOB_PID="$!"
wait "$JOB_PID"
JOB_RC="$?"
JOB_PID=""
set -e

FINAL_CODE="$JOB_RC"
if [ "$JOB_RC" -eq 0 ]; then
  FINAL_STATE="succeeded"
else
  FINAL_STATE="failed"
fi
exit "$JOB_RC"
