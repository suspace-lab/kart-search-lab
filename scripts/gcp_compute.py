#!/usr/bin/env python3
"""Automate ephemeral GCP Compute Engine jobs and GCS resource syncing for kart-search-lab."""
from __future__ import annotations

import argparse
import base64
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
ENTRYPOINT = ROOT / "scripts" / "gcp-worker-entrypoint.sh"
EXPERIMENTS = (
    "archive-smoke",
    "archive-scale",
    "archive-ensemble",
    "pulse-scratch",
    "pulse-seeded",
    "bench-cpu",
)


def normalize_bucket(bucket: str) -> str:
    cleaned = bucket.strip().rstrip("/")
    if not cleaned:
        raise ValueError("GCS bucket 不能为空。")
    if not cleaned.startswith("gs://"):
        cleaned = f"gs://{cleaned}"
    name = cleaned[len("gs://"):]
    if "/" in name or not re.fullmatch(r"[a-z0-9][a-z0-9._-]{1,61}[a-z0-9]", name):
        raise ValueError(f"无效的 GCS bucket 名称：{bucket}")
    return cleaned


def sanitize_instance_name(raw: str) -> str:
    lowered = re.sub(r"[^a-z0-9-]+", "-", raw.lower()).strip("-")
    lowered = re.sub(r"-{2,}", "-", lowered)
    if not lowered:
        lowered = "kart-search-job"
    if not lowered[0].isalpha():
        lowered = f"k-{lowered}"
    return lowered[:63].rstrip("-")


def resolve_git_context(repo_root: Path = ROOT) -> tuple[str, str]:
    repo_url = subprocess.check_output(
        ["git", "config", "--get", "remote.origin.url"], cwd=repo_root, text=True
    ).strip()
    commit = subprocess.check_output(
        ["git", "rev-parse", "HEAD"], cwd=repo_root, text=True
    ).strip()
    return repo_url, commit


def resolve_gcp_project(explicit: str | None) -> str | None:
    if explicit:
        return explicit.strip()
    env_project = os.environ.get("GCP_PROJECT") or os.environ.get("GOOGLE_CLOUD_PROJECT")
    if env_project:
        return env_project.strip()
    try:
        value = subprocess.check_output(
            ["gcloud", "config", "get-value", "project"], text=True, stderr=subprocess.DEVNULL
        ).strip()
    except (OSError, subprocess.SubprocessError):
        return None
    return None if not value or value == "(unset)" else value


def validate_resources_dir(path: Path) -> Path:
    resolved = path.resolve()
    required = ("p3553", "__p3553/resources", "__p3553/archive-index")
    missing = [rel for rel in required if not (resolved / rel).exists()]
    if missing:
        raise ValueError(f"资源目录缺少必要文件：{', '.join(missing)} ({resolved})")
    return resolved


def encode_args(extra_args: list[str]) -> str:
    return base64.b64encode(json.dumps(extra_args, ensure_ascii=False).encode("utf-8")).decode("ascii")


def build_create_instance_command(
    *,
    instance_name: str,
    zone: str,
    machine_type: str,
    disk_size_gb: int,
    spot: bool,
    preempt_action: str,
    project: str | None,
    service_account: str | None,
    job_id: str,
    repo_url: str,
    git_ref: str,
    experiment: str,
    extra_args: list[str],
    bucket: str | None,
    resources_gcs: str | None,
    seed_gcs: str | None,
    wandb_mode: str,
    wandb_secret: str,
    wandb_project: str | None,
    wandb_entity: str | None,
    sync_interval: int,
    auto_shutdown: str,
    startup_script: Path = ENTRYPOINT,
) -> list[str]:
    if not startup_script.is_file():
        raise ValueError(f"找不到启动脚本：{startup_script}")
    if disk_size_gb < 20:
        raise ValueError("磁盘容量至少需要 20 GB。")

    metadata = {
        "kart-job-id": job_id,
        "kart-repo-url": repo_url,
        "kart-git-ref": git_ref,
        "kart-experiment": experiment,
        "kart-experiment-args-b64": encode_args(extra_args),
        "kart-wandb-mode": wandb_mode,
        "kart-wandb-secret": wandb_secret,
        "kart-sync-interval": str(sync_interval),
        "kart-auto-shutdown": auto_shutdown,
    }
    if bucket:
        metadata["kart-gcs-bucket"] = bucket
    if resources_gcs:
        metadata["kart-resources-gcs"] = resources_gcs
    if seed_gcs:
        metadata["kart-seed-gcs"] = seed_gcs
    if wandb_project:
        metadata["kart-wandb-project"] = wandb_project
    if wandb_entity:
        metadata["kart-wandb-entity"] = wandb_entity

    # Use custom delimiter so commas inside URLs or values never break gcloud --metadata parsing.
    meta_pairs = [f"{k}={v}" for k, v in metadata.items()]
    meta_arg = "^@^" + "@".join(meta_pairs)

    cmd = [
        "gcloud", "compute", "instances", "create", instance_name,
        f"--zone={zone}",
        f"--machine-type={machine_type}",
        "--image-family=ubuntu-2404-lts-amd64",
        "--image-project=ubuntu-os-cloud",
        f"--boot-disk-size={disk_size_gb}GB",
        "--boot-disk-type=pd-balanced",
        "--scopes=https://www.googleapis.com/auth/cloud-platform",
        f"--labels=app=kart-search-lab,experiment={sanitize_instance_name(experiment)}",
        f"--metadata={meta_arg}",
        f"--metadata-from-file=startup-script={startup_script}",
    ]
    if project:
        cmd.append(f"--project={project}")
    if service_account:
        cmd.append(f"--service-account={service_account}")
    if spot:
        cmd.extend([
            "--provisioning-model=SPOT",
            f"--instance-termination-action={preempt_action}",
            "--no-restart-on-failure",
        ])
    return cmd


def run_cmd(cmd: list[str], *, dry_run: bool = False) -> int:
    if dry_run:
        print("DRY RUN:", " ".join(cmd))
        return 0
    return subprocess.call(cmd)


def cmd_sync_resources(args: argparse.Namespace) -> int:
    resources = validate_resources_dir(args.resources)
    bucket = normalize_bucket(args.bucket)
    project = resolve_gcp_project(args.project)
    dest = f"{bucket}/{args.prefix.strip('/')}"

    if args.create_bucket:
        check_cmd = ["gcloud", "storage", "buckets", "describe", bucket]
        if project:
            check_cmd.append(f"--project={project}")
        exists = (not args.dry_run) and (
            subprocess.call(check_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0
        )
        if not exists:
            create_cmd = [
                "gcloud", "storage", "buckets", "create", bucket,
                f"--location={args.location}",
                "--uniform-bucket-level-access",
            ]
            if project:
                create_cmd.append(f"--project={project}")
            rc = run_cmd(create_cmd, dry_run=args.dry_run)
            if rc != 0:
                return rc

    rsync_cmd = ["gcloud", "storage", "rsync", "-r", str(resources), dest]
    if project:
        rsync_cmd.append(f"--project={project}")
    print(f"同步游戏资源: {resources} -> {dest}")
    return run_cmd(rsync_cmd, dry_run=args.dry_run)


def cmd_launch(args: argparse.Namespace, extra_args: list[str]) -> int:
    repo_url, head_sha = resolve_git_context()
    repo_url = args.repo or repo_url
    git_ref = args.ref or head_sha
    project = resolve_gcp_project(args.project)
    bucket = normalize_bucket(args.bucket) if args.bucket else None

    timestamp = time.strftime("%Y%m%d-%H%M%S", time.gmtime())
    job_id = args.job_id or f"{args.experiment}-{timestamp}"
    instance_name = sanitize_instance_name(args.name or f"kart-{job_id}")

    resources_gcs = args.resources_gcs
    if not resources_gcs and bucket and not args.use_lfs_resources:
        resources_gcs = f"{bucket}/resources/p3553"

    seed_gcs = args.seed_gcs
    if args.seed:
        seed_path = args.seed.resolve()
        if not seed_path.is_file():
            raise ValueError(f"找不到种子文件：{seed_path}")
        if not bucket:
            raise ValueError("上传本地 --seed 需要同时指定 --bucket（或直接使用 --seed-gcs）。")
        seed_gcs = f"{bucket}/seeds/{job_id}-{seed_path.name}"
        cp_cmd = ["gcloud", "storage", "cp", str(seed_path), seed_gcs]
        if project:
            cp_cmd.append(f"--project={project}")
        print(f"上传种子轨迹: {seed_path} -> {seed_gcs}")
        rc = run_cmd(cp_cmd, dry_run=args.dry_run)
        if rc != 0:
            return rc

    if args.experiment == "pulse-seeded" and not seed_gcs:
        raise ValueError("pulse-seeded 实验需要通过 --seed 或 --seed-gcs 提供种子指法。")

    cmd = build_create_instance_command(
        instance_name=instance_name,
        zone=args.zone,
        machine_type=args.machine_type,
        disk_size_gb=args.disk_size_gb,
        spot=not args.no_spot,
        preempt_action=args.preempt_action,
        project=project,
        service_account=args.service_account,
        job_id=job_id,
        repo_url=repo_url,
        git_ref=git_ref,
        experiment=args.experiment,
        extra_args=extra_args,
        bucket=bucket,
        resources_gcs=resources_gcs,
        seed_gcs=seed_gcs,
        wandb_mode=args.wandb,
        wandb_secret=args.wandb_secret,
        wandb_project=args.wandb_project or os.environ.get("WANDB_PROJECT"),
        wandb_entity=args.wandb_entity or os.environ.get("WANDB_ENTITY"),
        sync_interval=args.sync_interval,
        auto_shutdown=args.auto_shutdown,
    )

    print(f"任务 ID: {job_id}")
    print(f"实例名: {instance_name} ({args.machine_type}, {args.zone}, {'SPOT' if not args.no_spot else 'ON-DEMAND'})")
    print(f"代码版本: {repo_url} @ {git_ref}")
    if bucket:
        print(f"产物目录: {bucket}/runs/{job_id}/")
    rc = run_cmd(cmd, dry_run=args.dry_run)
    if rc == 0 and not args.dry_run:
        print("\n后续常用命令：")
        print(f"  查看日志: scripts/gcp-job.sh logs {instance_name} --zone {args.zone}")
        if bucket:
            print(f"  拉取产物: scripts/gcp-job.sh pull {job_id} --bucket {bucket}")
        print(f"  销毁实例: scripts/gcp-job.sh delete {instance_name} --zone {args.zone}")
    return rc


def cmd_status(args: argparse.Namespace) -> int:
    project = resolve_gcp_project(args.project)
    cmd = [
        "gcloud", "compute", "instances", "list",
        "--format=table(name,zone.basename(),machineType.basename(),scheduling.provisioningModel,status,labels.experiment)",
    ]
    if not args.all:
        cmd.append("--filter=labels.app=kart-search-lab")
    if project:
        cmd.append(f"--project={project}")
    return run_cmd(cmd, dry_run=args.dry_run)


def cmd_logs(args: argparse.Namespace) -> int:
    project = resolve_gcp_project(args.project)
    if args.gcs:
        if not args.bucket:
            raise ValueError("--gcs 模式需要指定 --bucket。")
        bucket = normalize_bucket(args.bucket)
        cmd = ["gcloud", "storage", "cat", f"{bucket}/runs/{args.target}/worker.log"]
    else:
        cmd = [
            "gcloud", "compute", "instances", "get-serial-port-output", args.target,
            f"--zone={args.zone}",
        ]
    if project:
        cmd.append(f"--project={project}")
    return run_cmd(cmd, dry_run=args.dry_run)


def cmd_pull(args: argparse.Namespace) -> int:
    bucket = normalize_bucket(args.bucket)
    project = resolve_gcp_project(args.project)
    dest = (args.out_dir or (ROOT / "runs" / "gcp" / args.job_id)).resolve()
    if not args.dry_run:
        dest.mkdir(parents=True, exist_ok=True)
    src = f"{bucket}/runs/{args.job_id}"
    cmd = ["gcloud", "storage", "rsync", "-r", src, str(dest)]
    if project:
        cmd.append(f"--project={project}")
    print(f"拉取产物: {src} -> {dest}")
    return run_cmd(cmd, dry_run=args.dry_run)


def cmd_lifecycle(args: argparse.Namespace, action: str) -> int:
    project = resolve_gcp_project(args.project)
    cmd = [
        "gcloud", "compute", "instances", action, args.instance,
        f"--zone={args.zone}",
    ]
    if args.quiet:
        cmd.append("--quiet")
    if project:
        cmd.append(f"--project={project}")
    return run_cmd(cmd, dry_run=args.dry_run)


def build_parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(description=__doc__)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--project", default=os.environ.get("GCP_PROJECT"), help="GCP Project ID（默认读取 gcloud 配置）")
    common.add_argument("--zone", default=os.environ.get("GCP_ZONE", "us-central1-a"), help="GCE 可用区（默认 us-central1-a）")
    common.add_argument("--dry-run", action="store_true", help="仅打印 gcloud 命令，不实际执行")

    sub = root.add_subparsers(dest="command", required=True)

    sync = sub.add_parser("sync-resources", parents=[common], help="上传本地 p3553 游戏资源镜像到 GCS")
    sync.add_argument("--resources", type=Path, required=True, help="含 p3553 和 __p3553 的本地资源目录")
    sync.add_argument("--bucket", default=os.environ.get("KART_GCP_BUCKET"), required=not os.environ.get("KART_GCP_BUCKET"),
                      help="目标 GCS bucket，例如 gs://my-kart-bucket")
    sync.add_argument("--prefix", default="resources/p3553", help="GCS 桶内路径前缀（默认 resources/p3553）")
    sync.add_argument("--location", default=os.environ.get("GCP_REGION", "us-central1"), help="新建 bucket 的区域")
    sync.add_argument("--create-bucket", action="store_true", help="bucket 不存在时自动创建")

    launch = sub.add_parser("launch", parents=[common], help="拉起 GCE VM 自动跑实验、同步产物并自动关机/销毁")
    launch.add_argument("experiment", choices=EXPERIMENTS, help="要运行的 experiments.py 实验类型")
    launch.add_argument("--bucket", default=os.environ.get("KART_GCP_BUCKET"), help="用于回传产物和读取资源的 GCS bucket")
    launch.add_argument("--resources-gcs", default=os.environ.get("KART_RESOURCES_GCS"),
                        help="GCS 资源路径（默认 <bucket>/resources/p3553）")
    launch.add_argument("--use-lfs-resources", action="store_true", help="不从 GCS 同步，改从 Git LFS 拉取游戏资源")
    launch.add_argument("--seed", type=Path, help="本地种子指法 JSON（自动上传至 GCS 后供 pulse-seeded 使用）")
    launch.add_argument("--seed-gcs", help="已在 GCS 上的种子指法路径（gs://...）")
    launch.add_argument("--machine-type", default=os.environ.get("KART_GCP_MACHINE_TYPE", "c2d-highcpu-32"),
                        help="GCE 机型（默认 c2d-highcpu-32）")
    launch.add_argument("--disk-size-gb", type=int, default=50, help="系统盘大小 GB（默认 50）")
    launch.add_argument("--no-spot", action="store_true", help="使用按需实例而非 Spot 抢占式实例")
    launch.add_argument("--preempt-action", choices=("STOP", "DELETE"), default="STOP",
                        help="Spot 被抢占时的动作（默认 STOP）")
    launch.add_argument("--auto-shutdown", choices=("delete", "stop", "keep"), default="delete",
                        help="任务结束后的 VM 处理策略（默认 delete）")
    launch.add_argument("--sync-interval", type=int, default=120, help="周期性向 GCS 同步检查点的秒数（默认 120）")
    launch.add_argument("--wandb", choices=("off", "offline", "online"), default="online",
                        help="W&B 上报模式（云端默认 online）")
    launch.add_argument("--wandb-secret", default=os.environ.get("KART_WANDB_SECRET", "wandb-api-key"),
                        help="Secret Manager 中的 W&B 密钥名（默认 wandb-api-key）")
    launch.add_argument("--wandb-project", help="覆盖 WANDB_PROJECT")
    launch.add_argument("--wandb-entity", help="覆盖 WANDB_ENTITY")
    launch.add_argument("--repo", help="覆盖 Git 仓库 URL（默认当前 origin）")
    launch.add_argument("--ref", help="覆盖 Git 分支或 commit SHA（默认当前 HEAD）")
    launch.add_argument("--job-id", help="自定义任务 ID（默认 <experiment>-<UTC时间戳>）")
    launch.add_argument("--name", help="自定义 GCE 实例名")
    launch.add_argument("--service-account", help="指定 VM 绑定的 GCP Service Account")

    status = sub.add_parser("status", parents=[common], help="查看 kart-search-lab 的 GCE 实例状态")
    status.add_argument("--all", action="store_true", help="列出项目内所有 GCE 实例而非仅带 app=kart-search-lab 标签的实例")

    logs = sub.add_parser("logs", parents=[common], help="查看 GCE 串口日志或 GCS 上的 worker.log")
    logs.add_argument("target", help="实例名（默认）或 job-id（配合 --gcs）")
    logs.add_argument("--gcs", action="store_true", help="从 GCS 读取 worker.log 而非 GCE 串口输出")
    logs.add_argument("--bucket", default=os.environ.get("KART_GCP_BUCKET"), help="GCS bucket（--gcs 时必填）")

    pull = sub.add_parser("pull", parents=[common], help="从 GCS 拉取任务产物到本地 runs/gcp/<job-id>")
    pull.add_argument("job_id", help="任务 ID")
    pull.add_argument("--bucket", default=os.environ.get("KART_GCP_BUCKET"), required=not os.environ.get("KART_GCP_BUCKET"),
                      help="GCS bucket")
    pull.add_argument("--out-dir", type=Path, help="本地输出目录")

    for action, desc in (("stop", "停止 GCE 实例"), ("delete", "删除 GCE 实例")):
        p = sub.add_parser(action, parents=[common], help=desc)
        p.add_argument("instance", help="GCE 实例名")
        p.add_argument("--quiet", action="store_true", help="跳过交互确认")

    return root


def parse_argv(argv: list[str] | None = None) -> tuple[argparse.Namespace, list[str]]:
    tokens = list(sys.argv[1:] if argv is None else argv)
    if "--" in tokens:
        sep = tokens.index("--")
        head, tail = tokens[:sep], tokens[sep + 1:]
    else:
        head, tail = tokens, []
    args = build_parser().parse_args(head)
    if tail and args.command != "launch":
        raise ValueError("只有 launch 命令支持使用 -- 透传实验附加参数。")
    return args, tail


def main(argv: list[str] | None = None) -> int:
    try:
        args, extra_args = parse_argv(argv)
        if args.command == "sync-resources":
            return cmd_sync_resources(args)
        if args.command == "launch":
            return cmd_launch(args, extra_args)
        if args.command == "status":
            return cmd_status(args)
        if args.command == "logs":
            return cmd_logs(args)
        if args.command == "pull":
            return cmd_pull(args)
        if args.command in ("stop", "delete"):
            return cmd_lifecycle(args, args.command)
        raise ValueError(f"未知命令：{args.command}")
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"kart-search-lab gcp: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
