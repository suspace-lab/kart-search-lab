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

## 搜索

```sh
python3 scripts/run_search.py --resources /path/to/resource-mirror -- \
  --algorithm archive-scale --from-scratch --track village_R01 --kart 1587 \
  --threads 10 --max-ticks 640000000 \
  --out runs/archive/best.json --metrics runs/archive/metrics.json
```

先验证环境时可用 `--max-ticks 10000000`。完整预算会连续搜索，在 10M、20M、40M、80M、160M、320M、640M 拍导出已核验的 `best-<ticks>.json`。指法、逐档统计和最终最佳保留在指定输出目录。严格剪枝使用经过时间下界，离散三维测地距离用于排序。

需要显式种子分叉时，选择 `--algorithm pulse --seed /path/to/standard-fingering.json` 并用 `--budget-seconds`。地面条件、车型和格式由种子配置核对。

## Weights & Biases

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r requirements-wandb.txt
```

将新的 `WANDB_API_KEY` 保存在云主机的 Secret Manager 或密码管理器，由运行任务在启动时注入。交互式主机也可以用 `wandb login` 的登录提示。可用 `WANDB_ENTITY` 和 `WANDB_PROJECT` 选择归属，项目默认名为 `kart-search-lab`。在 GitHub Actions 中运行时可用 Actions secret `WANDB_API_KEY`。密钥无需进入 Git 提交、搜索参数或日志。

在 `--` 之前加 `--wandb online` 启用上传。使用 `--wandb offline` 时在本机保存 W&B run，稍后可运行 `wandb sync <offline-run-directory>`。默认通过 `--wandb off` 执行本地搜索。

W&B 使用模拟拍数作为横轴，记录吞吐进度、历史最佳及经过双引擎验证的检查点。指标来自搜索器，包括活跃归档格、剪枝、动作粒度、圈速、3D 距离、加速和碰墙。W&B 进程只接收允许的标量指标，核验指法和完整 JSON 仍写在本机；构建、模拟和重放子进程的环境不含 W&B 密钥。
