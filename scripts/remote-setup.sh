#!/usr/bin/env bash
# Bootstrap kart-search-lab inside an Antigravity Remote sandbox or fresh cloud Linux host.
set -euo pipefail

ROOT_DIR="$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)"
cd "$ROOT_DIR"

echo "[remote-setup] repo: $ROOT_DIR"

# 1. Initialize pinned KartSim submodule without eagerly downloading 3.5 GiB Git LFS blobs.
if [ ! -d "upstream/kartsim/kart-native" ] || [ ! -e "upstream/kartsim/.git" ]; then
  echo "[remote-setup] initializing upstream/kartsim submodule (LFS smudge skipped)..."
  GIT_LFS_SKIP_SMUDGE=1 git submodule update --init --recursive
else
  echo "[remote-setup] upstream/kartsim submodule already present."
fi

# 2. Ensure Python virtualenv and W&B dependencies exist.
PYTHON_BIN="${PYTHON:-python3}"
if ! command -v "$PYTHON_BIN" >/dev/null 2>&1; then
  echo "[remote-setup] ERROR: python3 not found." >&2
  exit 1
fi

if [ ! -d ".venv" ]; then
  echo "[remote-setup] creating .venv with $("$PYTHON_BIN" --version)..."
  "$PYTHON_BIN" -m venv .venv
fi

VENV_PYTHON="$ROOT_DIR/.venv/bin/python"
if [ -f "requirements-wandb.txt" ]; then
  echo "[remote-setup] installing Python dependencies from requirements-wandb.txt..."
  "$VENV_PYTHON" -m pip install --quiet --upgrade pip
  "$VENV_PYTHON" -m pip install --quiet -r requirements-wandb.txt
fi

# 3. Check compiler and Node.js availability.
for tool in node npm; do
  if command -v "$tool" >/dev/null 2>&1; then
    echo "[remote-setup] $tool: $("$tool" --version)"
  else
    echo "[remote-setup] WARN: $tool not found (required for JS replay verification)." >&2
  fi
done

if command -v g++ >/dev/null 2>&1; then
  echo "[remote-setup] g++: $(g++ --version | head -n 1)"
elif command -v clang++ >/dev/null 2>&1; then
  echo "[remote-setup] clang++: $(clang++ --version | head -n 1)"
else
  echo "[remote-setup] WARN: no C++17 compiler (g++/clang++) found." >&2
fi

# 4. Optionally hydrate p3553 game resources from GCS or Git LFS.
RESOURCES_DIR="${KART_RESOURCES_DIR:-$HOME/.cache/kart-search-lab/resources}"
has_resources() {
  local dir="$1"
  [ -d "$dir/p3553" ] && [ -e "$dir/__p3553/resources" ] && [ -e "$dir/__p3553/archive-index" ]
}

if has_resources "$RESOURCES_DIR"; then
  echo "[remote-setup] game resources ready at $RESOURCES_DIR"
elif [ -n "${KART_RESOURCES_GCS:-}" ]; then
  if command -v gcloud >/dev/null 2>&1; then
    echo "[remote-setup] syncing game resources from $KART_RESOURCES_GCS -> $RESOURCES_DIR..."
    mkdir -p "$RESOURCES_DIR"
    gcloud storage rsync -r "$KART_RESOURCES_GCS" "$RESOURCES_DIR"
  else
    echo "[remote-setup] WARN: KART_RESOURCES_GCS is set but gcloud is not installed." >&2
  fi
elif [ "${KART_PULL_LFS:-0}" = "1" ]; then
  echo "[remote-setup] pulling p3553 game resources from Git LFS..."
  git -C upstream/kartsim lfs pull --include='mirror/p3553/*,mirror/__p3553/*'
else
  echo "[remote-setup] skipping 3.5 GiB game resources download (set KART_RESOURCES_GCS or KART_PULL_LFS=1 to hydrate automatically)."
fi

# 5. Optionally configure GCP project if gcloud is available.
if command -v gcloud >/dev/null 2>&1; then
  echo "[remote-setup] gcloud: $(gcloud --version | head -n 1)"
  if [ -n "${GCP_PROJECT:-}" ]; then
    gcloud config set project "$GCP_PROJECT" --quiet >/dev/null 2>&1 || true
  fi
fi

# 6. Run unit tests to verify the workspace.
if [ "${KART_SETUP_SKIP_TESTS:-0}" != "1" ]; then
  echo "[remote-setup] running unit tests..."
  "$VENV_PYTHON" -m unittest discover -s tests -p 'test_*.py'
fi

echo "[remote-setup] done."
