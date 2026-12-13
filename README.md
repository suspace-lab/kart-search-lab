# Kart Search Lab

用于 KartSim 的独立指法搜索实验。默认可以完全零种子运行持久归档搜索，也保留脉冲搜索、显式种子分叉和物理重放分析。输入是原生按键事件。完赛轨迹和精确拍数检查点由 C++ 与 JS 双引擎重放核验。

## 安装

需要 Git、Python 3.12+、Node.js 22+、npm 和支持 C++17 的编译器。Windows 也可通过 Visual Studio Build Tools 或 clang++ 编译。上游通过 `upstream/kartsim` submodule 固定到 [KartSim 6c631c8c](https://github.com/kbl13350/KartSim/tree/6c631c8ca1c8ad5986823602b1b5da181052a9e4)。

```sh
GIT_LFS_SKIP_SMUDGE=1 git clone --recurse-submodules https://github.com/suspace-lab/kart-search-lab.git
cd kart-search-lab
```

运行时从固定的 Git 树在 `.build/` 下生成构建副本，只对副本应用搜索编译及遥测补丁。游戏资源用现有的 p3553 镜像，目录应含 `p3553/`、`__p3553/resources` 和 `__p3553/archive-index`。没有现成镜像时，安装 Git LFS 后可从上游获取资源，再省略 `--resources`。

```sh
git -C upstream/kartsim lfs pull --include='mirror/p3553/*,mirror/__p3553/*'
```

零种子不需要指法文件。可选的种子轨迹、原版资源与生成数据由各自的来源提供。测试使用已固定在 submodule 中的上游测试样本。

## 从云主机启动实验

资源已经通过 submodule 的 Git LFS 准备好时，可以省略 `--resources`。下面以已有的游戏资源镜像为例。启动器会读取当前任务可用的 CPU 数，按实验类型分配进程和 C++ 工作线程。零种子赛道配置默认是 `village_R01`、光明骑士 `1587`、两圈。

```sh
RESOURCES=/path/to/resource-mirror

scripts/archive-smoke.sh --resources "$RESOURCES"
scripts/archive-scale.sh --resources "$RESOURCES" --out-dir runs/scale-640m
scripts/archive-ensemble.sh --resources "$RESOURCES" --max-ticks 20000000
scripts/pulse-scratch.sh --resources "$RESOURCES" --budget-seconds 240
scripts/pulse-seeded.sh --resources "$RESOURCES" --budget-seconds 240 --seed /path/to/slow-seed.json

scripts/bench-cpu.sh --resources "$RESOURCES" --repeat 3
scripts/compare.sh --resources "$RESOURCES" runs/scale-640m/best.json /path/to/reference.json
```

| 启动脚本 | 默认预算与产物 |
| --- | --- |
| `archive-smoke.sh` | 从零运行 1,000 万拍，验证环境和首个归档检查点 |
| `archive-scale.sh` | 从零连续运行 6.4 亿拍，在 10M、20M、40M、80M、160M、320M、640M 拍记录检查点。已有完赛时同时导出经过核验的当时最佳指法 |
| `archive-ensemble.sh` | 多个独立零种子归档，每进程默认 1,000 万拍，汇总最快的已核验完赛 |
| `pulse-scratch.sh` | 从零运行脉冲搜索，默认 240 秒 |
| `pulse-seeded.sh` | 从 `--seed` 提供的标准指法分叉自由重搜，默认 240 秒。赛道、车和圈数从种子读取，显式配置须与种子一致 |
| `bench-cpu.sh` | 按线程数逐个运行固定拍数，默认每次 300 万拍。输出 `cpu.csv`、`cpu-config.json` 与每次运行的日志和指标 |
| `compare.sh` | 双引擎重放两份已完赛指法，生成带 3D 路程、真实均速、加速状态和 10 个赛段差值的 `comparison.json` |

搜索产物包括 `best.json` 和 `metrics.json`，归档检查点的指法写成 `best-<ticks>.json`。启动器默认在 `runs/<实验名>/` 下新建独立目录。用 `--out-dir` 指定输出时，请给一个空目录。归档模式使用 `--max-ticks` 覆盖预算，脉冲模式使用 `--budget-seconds`。零种子可用 `--track`、`--kart`、`--laps` 改配置。各启动器的 `--help` 列出全部选项，Windows 或不具备 POSIX shell 时可用 `python scripts/experiments.py <脚本名去掉 .sh> --help`。已有同版本客户端 Node 依赖时可用 `--node-modules` 复用。

归档模式的模拟拍数预算只计搜索工作线程推进的物理拍，双引擎重放属于独立的验收开销。正常搜索需要交付无救援、通过双引擎验证的完赛指法。CPU 基准以及多进程归档中的单个进程允许在未完赛时交付精确拍数和吞吐数据。多进程搜索的最终最佳需要至少一份已核验完赛。严格剪枝使用经过时间下界，离散三维测地距离用于排序。

## 多核使用与吞吐测量

物理推演由 C++ 工作线程执行，每个线程有自己的模拟器和场景副本。Python 负责启动进程、验收和记录指标。一个搜索进程内的候选生成、归档更新和检查点包含串行工作，加核收益取决于批大小、搜索阶段和主机负载。

启动器取系统和进程可用 CPU 数、CPU 亲和性、Linux cgroup 配额以及 `SLURM_CPUS_PER_TASK` 中有效的最小值，分数配额向上取整，至多使用 256 个工作线程。这样在 Docker、Kubernetes 和 Slurm 里也按当前任务的 CPU 限额分配。 [Python CPU affinity](https://docs.python.org/3/library/os.html#os.process_cpu_count) · [Linux cgroup v2 CPU controller](https://docs.kernel.org/admin-guide/cgroup-v2.html#cpu)

`archive-ensemble.sh`、`pulse-scratch.sh` 和 `pulse-seeded.sh` 默认使用 `--processes auto --threads auto`。通常每 8 个可用 CPU 分一个搜索进程，默认最多 8 个进程，余下的 CPU 均匀分配给各进程。小于 16 核时默认开一个进程。

| 当前任务可用 CPU | 默认并行搜索布局 |
| ---: | --- |
| 16 | 2 进程 × 8 C++ 工作线程 |
| 32 | 4 进程 × 8 C++ 工作线程 |
| 64 | 8 进程 × 8 C++ 工作线程 |

可用 `--processes 4 --threads 4` 固定布局，或用 `--processes 1` 使用单进程。`archive-smoke.sh` 和 `archive-scale.sh` 始终使用单进程，`--threads auto` 默认为当前任务可用 CPU 数。复现 10 线程的连续 Scaling 曲线时，在 `archive-scale.sh` 上明确传 `--threads 10`。

多个进程独立搜索，分别维护归档、分配内存和写日志。各进程使用不同的 `--rng-seed`，它是随机数序列编号，零种子模式无需读取任何指法。每进程都获得整个 `--max-ticks` 或 `--budget-seconds`，例如 4 进程各 2,000 万拍的总预算为 8,000 万拍。多进程结果包含 `process-*/search.log`、各自的指标和指法、`ensemble.json` 与顶层获胜指法 `best.json`。只有通过双引擎重放的无救援完赛参与最终比较。

CPU 基准缺省测试不超过自动探测值的 1、2、4、8 等次幂和可用上限，也可以用 `--workers 1,2,4,8,10` 固定测试组。比较吞吐时主要看 `ticks_per_second`（精确搜索拍数除以原生搜索墙钟时间）和 `native_avg_cpu_cores`（原生进程累计 CPU 秒除以原生墙钟秒）。`worker_busy_count` 和每线程最少、最多拍数反映任务分布，原始分布在各次运行的 `metrics.json`。如果关心首次构建、场景准备和验收的成本，再看 `end_to_end_seconds`。

### 本地基准样例

10 核混合架构 macOS 主机上的一次零种子测试。每组为同一赛道、同一车辆和 300 万拍，主机同时有其他负载。

| 工作线程 | 原生用时（秒） | 吞吐（拍/秒） | 平均占用核数 |
| ---: | ---: | ---: | ---: |
| 1 | 45.55 | 65,866 | 0.59 |
| 2 | 18.78 | 159,759 | 1.42 |
| 4 | 8.58 | 349,575 | 3.08 |
| 8 | 6.02 | 498,602 | 4.36 |
| 10 | 6.64 | 452,044 | 3.93 |

该样例覆盖冷启动波前。换到云主机后，可在实际容器配额下用 `--repeat 3` 复测，再提高 `--max-ticks` 验证归档建立后的吞吐。

## 直接调用底层入口

需要自定义参数时，资源和 W&B 配置放在 `--` 前，原生搜索参数放在其后。直接调用时建议显式设置 `--threads`。

```sh
python3 scripts/run_search.py --resources "$RESOURCES" -- \
  --algorithm archive-scale --from-scratch --track village_R01 --kart 1587 \
  --threads 10 --max-ticks 640000000 \
  --out runs/archive/best.json --metrics runs/archive/metrics.json
```

## Weights & Biases

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r requirements-wandb.txt
```

将新的 `WANDB_API_KEY` 保存在云主机的 Secret Manager 或密码管理器，由运行任务在启动时注入。交互式主机也可以用 `wandb login` 的登录提示。可用 `WANDB_ENTITY` 和 `WANDB_PROJECT` 选择归属，项目默认名为 `kart-search-lab`。在 GitHub Actions 中运行时可用 Actions secret `WANDB_API_KEY`。密钥无需进入 Git 提交、搜索参数或日志。

在搜索启动脚本上加 `--wandb online` 启用上传。直接调用 `run_search.py` 时把该选项放在 `--` 前。使用 `--wandb offline` 时在本机保存 W&B run，稍后可运行 `wandb sync <offline-run-directory>`。默认以 `--wandb off` 执行本地搜索。

多进程搜索会把各进程记录到同一 W&B group。W&B 使用模拟拍数作为横轴，记录吞吐进度、历史最佳及经过双引擎验证的检查点。指标来自搜索器，包括活跃归档格、剪枝、动作粒度、圈速、3D 距离、加速、碰墙，以及启用的工作线程数、原生吞吐和平均 CPU 核数。W&B 进程只接收允许的标量指标，核验指法和完整 JSON 仍写在本机；构建、模拟和重放子进程的环境不含 W&B 密钥。

## Antigravity 云端环境（Remote Agents）

仓库根目录包含 [`.agents/environment.json`](.agents/environment.json)、[`scripts/remote-setup.sh`](scripts/remote-setup.sh) 和 [`AGENTS.md`](AGENTS.md)。在 `antigravity.google` 创建 Remote 项目并关联 `suspace-lab/kart-search-lab` 后，云端沙盒启动时会自动执行 `bash scripts/remote-setup.sh`：

1. 以 `GIT_LFS_SKIP_SMUDGE=1` 初始化 `upstream/kartsim` submodule，避免首次启动阻塞在 3.5 GB Git LFS 下载上；
2. 创建 `.venv` 并安装 `requirements-wandb.txt`；
3. 如果项目环境变量配置了 `KART_RESOURCES_GCS`（例如 `gs://<bucket>/resources/p3553`）且已登录 `gcloud`，自动从 GCS 秒级同步 p3553 资源；也可设置 `KART_PULL_LFS=1` 走 Git LFS；
4. 运行 `unittest` 校验工作区状态。

推荐在 Antigravity **Project Settings → Environment** 中按需配置：

- **Environment Variables**：`GCP_PROJECT`、`GCP_ZONE`（默认 `us-central1-a`）、`KART_GCP_BUCKET`、`KART_RESOURCES_GCS`、`WANDB_PROJECT`；
- **Network Secrets / Secret Manager**：切勿将 `WANDB_API_KEY` 或 GCP Service Account 密钥写入仓库。

## GCP 算力自动化（GCE Spot VM + GCS + Secret Manager）

[`scripts/gcp-job.sh`](scripts/gcp-job.sh)（底层 [`scripts/gcp_compute.py`](scripts/gcp_compute.py) + [`scripts/gcp-worker-entrypoint.sh`](scripts/gcp-worker-entrypoint.sh)）用于把高核搜索任务一键派发到 GCP Compute Engine（默认 `c2d-highcpu-32` Spot 抢占式实例、Ubuntu 24.04 LTS），在运行期间定时向 GCS 同步检查点，并在抢占、失败或完成后自动回传日志与产物并销毁/关机实例。

```sh
# 1. 首次将本地 p3553 资源镜像同步到 GCS（后续云端 VM 走内网秒级拉取）
scripts/gcp-job.sh sync-resources \
  --resources /path/to/resource-mirror \
  --bucket gs://<your-bucket> \
  --create-bucket

# 2. 预演命令（不实际创建 VM）
scripts/gcp-job.sh launch archive-ensemble \
  --bucket gs://<your-bucket> \
  --machine-type c2d-highcpu-32 \
  --dry-run -- --max-ticks 20000000

# 3. 正式提交 Spot 算力任务（运行时自动从 Secret Manager 的 wandb-api-key 注入 W&B，结束后自动删除 VM）
scripts/gcp-job.sh launch archive-scale \
  --bucket gs://<your-bucket> \
  --machine-type c2d-highcpu-32 \
  --wandb online \
  -- --max-ticks 640000000

# 4. 查看运行状态、日志或拉回产物
scripts/gcp-job.sh status
scripts/gcp-job.sh logs <instance-name>
scripts/gcp-job.sh pull <job-id> --bucket gs://<your-bucket>
```

主要选项：

- `--no-spot`：使用按需实例替代 Spot 实例；
- `--auto-shutdown delete|stop|keep`：任务结束后自动删除（默认 `delete`）、关机（`stop`）或保留（`keep`）实例；
- `--wandb-secret`：Secret Manager 中的密钥名称（默认 `wandb-api-key`，仅注入到进程内存，不写入实例元数据、磁盘或日志）；
- `--seed /path/to/seed.json`：`pulse-seeded` 实验会自动把本地种子先上传到 GCS 再传给云端 worker。
