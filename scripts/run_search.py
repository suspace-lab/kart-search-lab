#!/usr/bin/env python3
"""Prepare the pinned simulator in a disposable build tree and launch a search."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

from wandb_metrics import EVENT_PREFIX, WandbMetrics

ROOT = Path(__file__).resolve().parents[1]
SUBMODULE = ROOT / "upstream" / "kartsim"
OVERLAY = ROOT / "overlay"
PATCH = ROOT / "patches" / "native-search.patch"
CACHE = ROOT / ".build"


def child_environment() -> dict[str, str]:
    # The simulator, build tools, npm and replay subprocesses do not need cloud credentials.
    return {
        key: value for key, value in os.environ.items()
        if not key.startswith("WANDB_") and key not in {
            "GH_TOKEN", "GITHUB_TOKEN",
            "GOOGLE_APPLICATION_CREDENTIALS", "CLOUDSDK_AUTH_ACCESS_TOKEN",
        }
    }


def engine_environment(stage: Path) -> dict[str, str]:
    return {**child_environment(), "KART_NATIVE_DIR": str(stage / "kart-native"),
            "KART_RESOURCE_ROOT": str(stage / "kart-train")}


def configure(upstream: Path, resources: Path, node_modules: Path | None) -> tuple[Path, str]:
    entry = subprocess.check_output(
        ["git", "ls-files", "--stage", "--", "upstream/kartsim"], cwd=ROOT, text=True
    ).split()
    if len(entry) != 4 or entry[0] != "160000":
        raise RuntimeError("缺少 KartSim 的 Git submodule 引用。")
    commit = entry[1]
    if not (upstream / "kart-native").is_dir() or not (upstream / ".git").exists():
        raise RuntimeError("请先初始化 KartSim submodule。")
    if subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=upstream, text=True).strip() != commit:
        raise RuntimeError("KartSim submodule 版本不匹配，请执行 git submodule update --init。")
    if not all((resources / path).exists() for path in ("p3553", "__p3553/resources", "__p3553/archive-index")):
        raise RuntimeError("资源目录需要 p3553/ 及 __p3553/resources、__p3553/archive-index。可使用 --resources 指向现成镜像。")

    digest = hashlib.sha256(commit.encode("ascii"))
    for path in [PATCH, *sorted(OVERLAY.rglob("*"))]:
        if path.is_file():
            digest.update(str(path.relative_to(ROOT)).encode())
            digest.update(path.read_bytes())
    digest.update(repr((str(resources), str(node_modules))).encode())
    stage = CACHE / digest.hexdigest()[:20]
    if stage.is_dir():
        return stage, commit

    CACHE.mkdir(exist_ok=True)
    env = child_environment()
    with tempfile.TemporaryDirectory(prefix="prepare-", dir=CACHE) as temp:
        source = Path(temp) / "source"
        source.mkdir()
        # Read the pinned tree from Git. Local client edits and generated files
        # in the submodule never enter the search build.
        with subprocess.Popen(
            ["git", "archive", "--format=tar", commit, "client", "kart-native", "kart-train",
             "FINGERING_STANDARD.md"],
            cwd=upstream, env=env, stdout=subprocess.PIPE,
        ) as export:
            with tarfile.open(fileobj=export.stdout, mode="r|") as archive:
                archive.extractall(source, filter="data")
            if export.wait():
                raise RuntimeError("无法读取 KartSim 固定版本的源文件。")

        subprocess.run(["git", "apply", "--no-index", str(PATCH)], cwd=source,
                       env={**env, "GIT_CEILING_DIRECTORIES": temp}, check=True)
        shutil.copytree(OVERLAY, source, dirs_exist_ok=True)
        webclone = source / "kart-train" / "webclone"
        (webclone / "site").symlink_to(resources, target_is_directory=True)
        if node_modules is not None:
            if not (node_modules / "esbuild").is_dir():
                raise RuntimeError("--node-modules 需要包含 esbuild。")
            candidate = webclone / "KartSim-src" / "client"
            subprocess.run(
                [sys.executable, "-c", "import sys, setup_env; sys.exit(0 if setup_env.upstream() and setup_env.placed() else 1)"],
                cwd=webclone, env=env, check=True,
            )
            (candidate / "node_modules").symlink_to(node_modules, target_is_directory=True)
        try:
            source.rename(stage)
        except OSError:
            if not stage.is_dir():
                raise
    return stage, commit


def main() -> int:
    parser = argparse.ArgumentParser(
        description="运行固定上游版本的独立轨迹搜索。用 -- 分隔搜索参数。")
    parser.add_argument("--resources", type=Path, default=SUBMODULE / "mirror",
                        help="含 p3553 和 __p3553 的资源镜像目录")
    parser.add_argument("--node-modules", type=Path, help="复用同版本 client 的 Node 依赖")
    parser.add_argument("--wandb", choices=("off", "offline", "online"), default="off")
    parser.add_argument("search_arguments", nargs=argparse.REMAINDER)
    options = parser.parse_args()
    arguments = options.search_arguments
    if arguments[:1] == ["--"]:
        arguments = arguments[1:]
    if not arguments:
        parser.error("请在 -- 后指定搜索参数，例如 --from-scratch --algorithm archive-scale --max-ticks 10000000。")

    metrics = None
    exit_code = 1
    try:
        stage, commit = configure(
            SUBMODULE, options.resources.resolve(),
            options.node_modules.resolve() if options.node_modules else None,
        )
        search = stage / "kart-train/webclone/rl/search_trajectory.py"
        env = engine_environment(stage)
        if options.wandb == "off":
            return subprocess.call([sys.executable, str(search), *arguments], env=env)

        try:
            import wandb  # noqa: F401
        except ImportError as error:
            raise RuntimeError("请先安装 requirements-wandb.txt。") from error
        metrics = WandbMetrics(options.wandb, commit)
        env["KART_SEARCH_EVENTS"] = "1"
        with subprocess.Popen([sys.executable, str(search), *arguments], env=env,
                              stdout=subprocess.PIPE, text=True, encoding="utf-8") as process:
            try:
                for line in process.stdout:
                    if line.startswith(EVENT_PREFIX):
                        event = json.loads(line[len(EVENT_PREFIX):])
                        metrics(event["kind"], event["data"])
                    else:
                        print(line, end="", flush=True)
            except BaseException:
                # Let the runner unwind and terminate its active native process.
                if process.poll() is None:
                    if os.name == "nt":
                        process.terminate()
                    else:
                        import signal
                        process.send_signal(signal.SIGINT)
                raise
            exit_code = process.wait()
        return exit_code
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as error:
        print(f"kart-search-lab: {error}", file=sys.stderr)
        return 1
    finally:
        if metrics is not None:
            metrics.finish(exit_code)


if __name__ == "__main__":
    sys.exit(main())
