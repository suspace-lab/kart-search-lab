"""Search standard 16 ms keyboard trajectories using the native race engine."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile

import fingering
import fingering_sim
import native_engine

config = fingering_sim.config
DEFAULT_TRACK = "village_R01"
DEFAULT_KART = 1587
SEED_PREFIX = config.BENCH / "dual-boost-keys.json"
CLIENT = config.CLIENT
STATE_NAMES = ("x", "y", "z", "vx", "vy", "vz", "boostGauge", "nitro", "physicsState", "animationSlot",
               "done", "assistedTaps")


@dataclass(frozen=True)
class Race:
    track: str = DEFAULT_TRACK
    kart: int = DEFAULT_KART
    laps: int = 2
    region: str = "国服"
    speed: int = 7
    personal_nitro: bool = True
    start_slot: int = 0

    @classmethod
    def from_seed(cls, data):
        conf = data["conversion"]["sourceConfiguration"]
        return cls(data["race"]["trackId"], conf["kart"], data["race"]["laps"], conf["region"], conf["speed"],
                   conf["personalNitro"], conf["startSlot"])

    def configuration(self):
        return dict(track=self.track, kart=self.kart, region=self.region, speed=self.speed, resourceVersion=fingering.RESOURCE,
                    personalNitro=self.personal_nitro, startSlot=self.start_slot)

    def scene_args(self, track_file):
        args = [""] * 36
        for index, value in {0: track_file, 1: "practiceV1-param.xml", 2: 1, 3: 0, 4: "eval",
                             8: self.laps, 13: self.kart, 28: int(not self.personal_nitro),
                             29: self.speed, 30: self.region}.items():
            args[index] = str(value)
        return args


@dataclass(frozen=True)
class Replay:
    ticks: int
    done: int
    clock_ms: int
    taps: int
    rescues: int
    states: list[tuple[str, ...]]

    @property
    def race_ms(self):
        # The headless clock advances before tick zero. Use the same official time as replay-check.mjs.
        return self.clock_ms - fingering.TICK_MS if self.done == 1 else None

    def require_finish(self, ms, ticks):
        if (self.done, self.rescues, self.race_ms, self.ticks) != (1, 0, ms, ticks):
            raise ValueError(f"重放不一致：预期 {ms} ms / {ticks} 拍完赛，实际 {self.race_ms} ms / {self.ticks} 拍"
                             f"（状态 {self.done}，救援 {self.rescues}）")
        if self.clock_ms != self.ticks * fingering.TICK_MS:
            raise ValueError("物理时钟与已执行帧数不一致。")


@dataclass(frozen=True)
class Finish:
    race_ms: int
    ticks: int
    continuous_ms: float

    @classmethod
    def parse(cls, fields):
        result = cls(int(fields[0]), int(fields[1]), float(fields[2]))
        if (result.race_ms != (result.ticks - 1) * fingering.TICK_MS or
                not result.race_ms <= result.continuous_ms <= result.race_ms + fingering.TICK_MS):
            raise ValueError("连续冲线时间与整数完赛时间或帧数不一致。")
        return result

    def improves(self, other):
        return self.continuous_ms < other.continuous_ms


def input_hash(race, ticks, tick_ms=fingering.TICK_MS):
    """Same ordered key digest and race identity as server-go's airuns.InputHash."""
    keys = hashlib.sha256()
    if tick_ms != fingering.TICK_MS:
        keys.update(f"tickMs {tick_ms}\n".encode("ascii"))
    for tick in ticks:
        edges = tick["edges"]
        keys.update(bytes([len(edges), *(edge["action"] | (0x80 if edge["down"] else 0) for edge in edges)]))
    header = (f"kart-ai-input-v1\n{race.track.lower()}\n"
              f"{race.kart} {race.laps} {race.speed} {int(not race.personal_nitro)} {race.start_slot}\n")
    return hashlib.sha256(header.encode("ascii") + keys.digest()).hexdigest()


def load_seed(path):
    data = json.loads(path.read_text("utf-8-sig"))
    problems = fingering.standard_problems(data)
    if problems:
        raise ValueError("；".join(problems))
    race = data["race"]
    if fingering.tick_ms(data) != 16:
        raise ValueError("搜索使用 16 ms 物理帧。8 ms 指法不能换算为 16 ms。")
    if data["conversion"]["sourceConfiguration"]["resourceVersion"] != fingering.RESOURCE:
        raise ValueError("本地场景使用 p3553 资源。")
    if race.get("build") or race.get("trainingMap") or race.get("flyingPet"):
        raise ValueError("AI 榜搜索需要原厂车辆和标准赛道。")
    if any(edge["action"] == 11 and edge["down"] for tick in data["ticks"] for edge in tick["edges"]):
        raise ValueError("本地训练环境无法重放手动复位键。")
    return data


def iter_seeds(directory, race):
    configuration = {**race.configuration(), "track": race.track.lower()}
    for path in sorted(directory.rglob("*.json")):
        try:
            data = load_seed(path)
        except (ValueError, OSError):
            continue
        candidate = Race.from_seed(data)
        if {**candidate.configuration(), "track": candidate.track.lower()} == configuration and candidate.laps == race.laps:
            yield path, data


def encode_edges(ticks):
    """Whitespace format shared with the native --replay. The event order is significant."""
    rows = [str(len(ticks))]
    for tick in ticks:
        row = [str(len(tick["edges"]))]
        for edge in tick["edges"]:
            row.extend((str(edge["action"]), str(int(edge["down"]))))
        rows.append(" ".join(row))
    return "\n".join(rows) + "\n"


def decode_edges(text):
    lines = text.splitlines()
    if not lines:
        raise ValueError("搜索输出缺少帧数。")
    count = int(lines[0])
    if count != len(lines) - 1 or not 1 <= count <= fingering.MAX_TICKS:
        raise ValueError("搜索输出帧数不合法。")
    ticks = []
    for i, line in enumerate(lines[1:]):
        row = list(map(int, line.split()))
        if not row or not 0 <= row[0] <= fingering.MAX_EDGES or len(row) != 1 + 2 * row[0]:
            raise ValueError(f"第 {i} 拍边沿数不合法。")
        edges = []
        for action, down in zip(row[1::2], row[2::2]):
            if action not in fingering.ACTIONS or down not in (0, 1) or action == 11 and down:
                raise ValueError(f"第 {i} 拍包含不支持的按键。")
            edges.append(dict(action=action, down=bool(down)))
        ticks.append(dict(tick=i, timeMs=i * fingering.TICK_MS, edges=edges))
    return ticks


def parse_replay(path):
    lines = path.read_text("ascii").splitlines()
    if not lines:
        raise ValueError("重放输出为空。")
    end = lines.pop().split()
    if len(end) != 6 or end[0] != "E":
        raise ValueError("重放缺少最终状态。")
    ticks, done, ms, taps, rescues = map(int, end[1:])
    rows = [line.split() for line in lines]
    if ticks != len(rows) or any(len(row) != 1 + len(STATE_NAMES) or row[0] != "S" for row in rows):
        raise ValueError("重放状态行与帧数不一致。")
    return Replay(ticks, done, ms, taps, rescues, [tuple(row[1:]) for row in rows])


def compare_replays(native, js):
    if (native.ticks, native.done, native.clock_ms, native.rescues, native.taps) != (
            js.ticks, js.done, js.clock_ms, js.rescues, js.taps):
        raise ValueError("C++ 与 JS 的完赛状态、帧数、时间、救援次数或自动代按次数不同。")
    for i, (a, b) in enumerate(zip(native.states, js.states)):
        for name, na, jb in zip(STATE_NAMES, a, b):
            if na != jb:
                raise ValueError(f"C++ 与 JS 在第 {i} 拍的 {name} 不同（{na} / {jb}）。")


def export_data(race, ticks, ms):
    data = dict(format=fingering.FORMAT, source="trajectory-search", timing={"tickMs": fingering.TICK_MS},
                conversion={"sourceConfiguration": race.configuration()},
                race=dict(trackId=race.track, kart={"itemId": race.kart}, laps=race.laps, dualBoostAuto=False,
                          state="finished", raceMs=ms, ticks=len(ticks), tickMs=fingering.TICK_MS, rescues=0), ticks=ticks)
    problems = fingering.standard_problems(data)
    if problems:
        raise ValueError("；".join(problems))
    return data


def command(parts, cwd, timeout=300):
    result = native_engine._run(parts, cwd=cwd, timeout=timeout)
    if result.returncode != 0:
        raise RuntimeError((result.stderr or result.stdout).strip()[-3000:] or f"{parts[0]} 执行失败")
    return result.stdout


def bundle(client, entry, dependencies):
    out = client / entry.with_suffix(".mjs").name
    for source in (entry, *dependencies):
        target = client / source.name
        if not target.is_file() or target.read_bytes() != source.read_bytes():
            shutil.copyfile(source, target)
    newest = max((client / source.name).stat().st_mtime for source in (entry, *dependencies))
    if not out.is_file() or out.stat().st_mtime < newest:
        command([fingering_sim.node(), "esbuild-bench.mjs", entry.name, out.name], client)
    return out


def prepare(race, program):
    """Prepare only the bench programs needed to load real game resources and generate a KNS scene."""
    import setup_env

    if not fingering_sim.node():
        raise RuntimeError("找不到 Node.js。")
    if not (CLIENT / "esbuild-bench.mjs").is_file():
        if not setup_env.upstream() or not setup_env.placed():
            raise RuntimeError("无法准备训练环境的客户端构建副本。")
    if not (CLIENT / "node_modules" / "esbuild").is_dir() and not setup_env.npm_packages():
        raise RuntimeError("无法安装客户端回放依赖。")
    if not config.SITE.exists():
        mirror = config.ROOT.parent / "mirror"
        sample = mirror / "p3553" / f"track_{race.track}.rho"
        if sample.is_file() and not sample.read_bytes().startswith(b"version https://git-lfs.github.com/spec/v1"):
            config.SITE.symlink_to(mirror, target_is_directory=True)
        else:
            raise RuntimeError(f"缺少 p3553 实体资源（{config.SITE}）。请先安装项目资源镜像。")
    track = f"{race.track}-track.1s"
    profiles = CLIENT / "kart-profiles.json"
    exporter = bundle(CLIENT, config.BENCH / "kart-profiles.ts", ())
    profile_inputs = (exporter, config.SITE / "__p3553" / "resources", config.SITE / "__p3553" / "archive-index")
    if not profiles.is_file() or profiles.stat().st_mtime < max(p.stat().st_mtime for p in profile_inputs):
        print(command([fingering_sim.node(), exporter, profiles.name], CLIENT).strip(), flush=True)
    if not (CLIENT / track).is_file():
        extractor = bundle(CLIENT, config.BENCH / "rho-extract.ts", ())
        print(command([fingering_sim.node(), extractor, race.track, "track.1s", track], CLIENT).strip().split(";")[0],
              flush=True)
    deps = [config.BENCH / name for name in fingering_sim.BENCH_SOURCES if name != "fingering-dual-boost.ts"]
    deps.extend((config.LIVE / "live-trajectory.ts", config.BENCH / "kartrl.ts", config.BENCH / "ksv-reference.ts",
                 config.BENCH / "ksv.ts", config.BENCH / "exceed-reward.ts", config.BENCH / "reverse-guard.ts",
                 config.BENCH / "ray-grid.ts", config.BENCH / "weak-spots.ts", config.BENCH / "race-telemetry.ts",
                 config.WEBCLONE / "race" / "race-format.mjs"))
    replay = bundle(CLIENT, config.BENCH / "search-replay.ts", deps)
    changed = native_engine.changed_sources(CLIENT)
    if changed:
        raise RuntimeError("JS 与 C++ 物理移植版本不同：" + "、".join(changed))
    dump = native_engine.dumper(CLIENT, replay.stat().st_mtime)
    if not dump:
        raise RuntimeError("无法打包 native-dump.mjs。")
    scene, reason = native_engine.scene(CLIENT, race.scene_args(track), program, dump)
    if scene is None:
        raise RuntimeError(reason)
    return CLIENT / track, scene, replay


def recorded_automatic_dual(ticks):
    """A recorded dual booster had no booster-key press while its first stage was burning."""
    previous = None
    saw_press = False
    for tick in ticks:
        state = tick.get("state")
        mode = state[8] if isinstance(state, list) and len(state) > 8 else None
        if previous in (3, 4):
            saw_press |= any(edge["action"] == 5 and edge["down"] for edge in tick["edges"])
            if mode == 10 and not saw_press:
                return True
        if mode not in (3, 4, 10):
            saw_press = False
        previous = mode
    return False


def explicit_seed(data):
    if data["race"].get("dualBoostAuto") is None and recorded_automatic_dual(data["ticks"]):
        data = {**data, "race": {**data["race"], "dualBoostAuto": True}}
    if fingering.dual_boost_auto(data):
        data, summary = fingering_sim.dual_boost_taps(data)
        print(f"显式双喷转换：{summary.get('taps', 0)} 次氮气键点按，原始与代按模拟逐帧一致。", flush=True)
    return data


def replay_native(program, scene, edges, trace):
    command([program, "--replay", scene, edges, trace, "keys"], CLIENT)
    return parse_replay(trace)


def verify_js(bundle_path, source, track, trace, native):
    command([fingering_sim.node(), bundle_path, source, track, trace], CLIENT)
    js = parse_replay(trace)
    js.require_finish(native.race_ms, native.ticks)
    compare_replays(native, js)


def choose_seed(race, explicit, path, native, scene, scratch):
    if explicit is not None:
        return path, explicit_seed(explicit)
    quickest = None
    for path, data in iter_seeds(config.LOCAL, race):
        try:
            data = explicit_seed(data)
            edges, trace = scratch / "preflight.edges", scratch / "preflight.trace"
            edges.write_text(encode_edges(data["ticks"]), "ascii")
            result = replay_native(native, scene, edges, trace)
            if result.race_ms is not None and result.rescues == 0 and (quickest is None or result.race_ms < quickest[0]):
                quickest = (result.race_ms, path, data)
        except (ValueError, RuntimeError) as error:
            print(f"跳过 {path.name}：{error}", file=sys.stderr)
    if quickest:
        return quickest[1], quickest[2]
    return None, None


def write_atomic(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=path.name + ".", delete=False) as file:
        temporary = Path(file.name)
    try:
        temporary.write_bytes(fingering.encode(data))
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def print_telemetry(label, stats):
    laps = " / ".join(f"{ms:.3f}" for ms in stats["lapMs"])
    mean = stats["distanceMetres"] * 3600 / stats["continuousFinishMs"]
    print(f"{label} {stats['raceMs']} ms / {stats['ticks']} 拍，连续冲线 {stats['continuousFinishMs']:.6f} ms，"
          f"全程均速 {mean:.2f} km/h，各圈 {laps} ms", flush=True)
    print("里程    累计到达 ms    分段耗时 ms    分段均速 km/h", flush=True)
    for sector in stats["segments"]:
        print(f"{sector['pct']:3}% {sector['arrivalMs']:14.3f} {sector['durationMs']:14.3f} {sector['meanKmh']:15.2f}",
              flush=True)
    print(f"获得氮气 {stats['nitroGained']}，释放氮气 {stats['nitroReleased']}，"
          f"超越 {stats['exceedReleased']}，松漂双喷点按 {stats['driftTaps']}，"
          f"氮气二段点按 {stats['dualNitroTaps']}，Nitro Uptime {stats['nitroUptimePct']:.2f}%，"
          f"碰墙 {stats['wallTicks']} 拍", flush=True)
    if "driftPct" in stats:
        corner = stats["minimumCornerKmh"]
        minimum = f"{corner:.2f} km/h" if corner is not None else "无弯道样本"
        print(f"漂移 {stats['driftPct']:.2f}%，硬碰墙 {stats['hardWallTicks']} 拍，最低过弯速度 {minimum}", flush=True)
    if "tailMiniTaps" in stats:
        print(f"氮气尾切小喷 {stats['tailMiniTaps']} 次，全轨迹越界氮气松油门（含种子前缀）{stats['unsafeNitroForwardUps']} 次", flush=True)
    elif "liveNitroForwardUps" in stats:
        print(f"氮气剩余超过 32 ms 时松油门 {stats['liveNitroForwardUps']} 次", flush=True)
    if "actual3DMetersAtFinish" in stats:
        ticks = stats["ticks"]
        dual = stats["physicsStateTicks"].get("10", 0)
        print(f"实际 3D 路程 {stats['actual3DMetersAtFinish']:.2f} m，3D 均速 {stats['actual3DMeanKmh']:.2f} km/h，"
              f"二段实际驻留 {100 * dual / ticks:.2f}%，双键 {100 * stats['bothDirectionTicks'] / ticks:.2f}%，"
              f"主动漂移 {100 * stats['activeDriftTicks'] / ticks:.2f}%，"
              f"抓地转向 {100 * stats['ordinarySteerTicks'] / ticks:.2f}%，"
              f"CWW {stats['cwwWithinThreeTicks']} 次，二段低速锁 {stats['dualSpeedLocks']} 次", flush=True)
        if "postLaunchCoastTicks" in stats:
            print(f"起跑 1.92 秒以后 state 0 驻留 {stats['postLaunchCoastTicks']} 拍", flush=True)


def first_changed_tick(previous, regenerated, start):
    if len(previous) < start or previous[:start] != regenerated[:start]:
        raise ValueError("分叉结果改变了快照之前的指法。")
    for i, (old, new) in enumerate(zip(previous[start:], regenerated[start:]), start):
        if old != new:
            return i
    if len(previous) != len(regenerated):
        return min(len(previous), len(regenerated))
    raise ValueError("分叉结果没有产生新的后续指法。")


def search_event(kind, record):
    if os.environ.get("KART_SEARCH_EVENTS") != "1":
        return
    payload = dict(record)
    if "physicsStateTicks" in payload and payload.get("ticks"):
        payload["state2Pct"] = 100 * payload["physicsStateTicks"].get("2", 0) / payload["ticks"]
        payload["bothDirectionPct"] = 100 * payload["bothDirectionTicks"] / payload["ticks"]
    print("KART_SEARCH_EVENT " + json.dumps({"kind": kind, "data": payload}), flush=True)


def scaling_ticks(limit):
    step = min(10_000_000, limit)
    while step:
        yield step
        if step == limit:
            break
        step = min(2 * step, limit)


def checkpoint_path(output, ticks):
    return output.with_name(f"{output.stem}-{ticks}{output.suffix}")


def verified_checkpoint(record, best, race, native, search, scene, track, js, scratch, trace, js_trace, target):
    edges = scratch / record.pop("edgesFile")
    finish = Finish(record["raceMs"], record["ticks"], record["continuousFinishMs"])
    if best != finish:
        raise ValueError("检查点成绩与原生搜索已验证的历史最优不一致。")
    data = export_data(race, decode_edges(edges.read_text("ascii")), finish.race_ms)
    data["race"]["continuousFinishMs"] = finish.continuous_ms
    errors = fingering.standard_problems(data)
    if errors:
        raise ValueError("；".join(errors))
    checked = replay_native(native, scene, edges, trace)
    checked.require_finish(finish.race_ms, finish.ticks)
    candidate = scratch / "checkpoint.json"
    candidate.write_bytes(fingering.encode(data))
    verify_js(js, candidate, track, js_trace, checked)

    # Only the verification process observes engine boost state and event timing.
    diagnostic = command([search, scene, edges, scratch, "1", "1", "--telemetry-only"], CLIENT)
    label = "TELEMETRY baseline "
    report = next((json.loads(row[len(label):]) for row in diagnostic.splitlines() if row.startswith(label)), None)
    if report is None or report["continuousFinishMs"] != finish.continuous_ms:
        raise ValueError("检查点诊断重放与原生搜索成绩不一致。")
    write_atomic(target, data)
    edges.unlink()
    return dict(path=str(target), **report, bitExact=True, standardErrors=0, assistedTaps=checked.taps)


def run(args):
    archive = args.algorithm == "archive-scale"
    checkpoints = tuple(scaling_ticks(args.max_ticks)) if archive else ()
    explicit = load_seed(args.seed) if args.seed else None
    inferred = Race.from_seed(explicit) if explicit else Race()
    race = Race(**{name: getattr(args, name) if getattr(args, name) is not None else value
                   for name, value in vars(inferred).items()})
    if explicit and race != inferred:
        raise ValueError("命令行比赛配置与种子不一致。请用给定配置录制种子。")
    if race.start_slot != 0:
        raise ValueError("原有 kart-native-env --replay 使用 0 号起步位，搜索输出也使用这个起步位。")
    search_event("configuration", dict(algorithm=args.algorithm, track=race.track, kart=race.kart, laps=race.laps,
                                       threads=args.threads, maxTicks=args.max_ticks, rngSeed=args.rng_seed,
                                       saveState=bool(args.save_state), resumeState=bool(args.resume_state),
                                       budgetSeconds=None if archive else args.budget_seconds))
    search = native_engine.binary(build=True, search=True)
    native = native_engine.binary()
    if not search or not native:
        raise RuntimeError("未找到可运行的 C++ 搜索或重放程序。")
    track, scene, js = prepare(race, native)
    if args.prepare_only:
        return
    with tempfile.TemporaryDirectory(prefix="kart-search-") as directory:
        scratch = Path(directory)
        source, data = (None, None) if args.from_scratch else choose_seed(
            race, explicit, args.seed, native, scene, scratch)
        targets = [p for p in (source, args.out, args.metrics) if p is not None]
        if args.diverse_dir:
            targets.extend((args.diverse_dir / f"trajectory-{i:02d}.json").resolve() for i in range(1, 17))
        targets.extend(checkpoint_path(args.out, value) for value in checkpoints)
        if len(set(targets)) != len(targets):
            raise ValueError("种子、输出、遥测或多样轨迹的路径冲突。")
        best, final = None, None
        best_ticks = []
        trace = scratch / "native.trace"
        js_trace = scratch / "js.trace"
        candidate = scratch / "candidate.json"
        original_hash, seed_hash, seed_replay = None, None, None
        if data is not None:
            print(f"种子 {source}（{len(data['ticks'])} 拍）", flush=True)
            seed = scratch / "seed.edges"
            seed.write_text(encode_edges(data["ticks"]), "ascii")
            original_hash = input_hash(race, (explicit or data)["ticks"])
            seed_hash = input_hash(race, data["ticks"])
            seed_replay = replay_native(native, scene, seed, trace)
            seed_replay.require_finish(seed_replay.race_ms, len(data["ticks"]))
            candidate.write_bytes(fingering.encode(data))
            verify_js(js, candidate, track, js_trace, seed_replay)
            print(f"种子重放 finished，救援 0，C++ / JS {seed_replay.ticks} 拍逐位一致。", flush=True)
            print(f"种子 input_hash {original_hash}", flush=True)
        else:
            print("从 Gate 0、tick 0 空白起跑。", flush=True)
        command_line = [search, scene, str(seed) if data is not None else "--from-scratch",
                        scratch, str(args.budget_seconds), str(args.threads)]
        if archive:
            command_line.extend(("--algorithm", "archive-scale", "--max-ticks", str(args.max_ticks)))
            if args.allow_no_finish:
                command_line.append("--allow-no-finish")
            if args.save_state:
                command_line.extend(("--save-state", str(args.save_state)))
            if args.save_state_interval:
                command_line.extend(("--save-state-interval", str(args.save_state_interval)))
            if args.resume_state:
                command_line.extend(("--resume-state", str(args.resume_state)))
        if args.diverse_dir:
            command_line.append("--diverse")
        if args.rng_seed is not None:
            command_line.extend(("--rng-seed", str(args.rng_seed)))
        metrics = {"seed": str(source) if source else None, "seedInputHash": original_hash,
                   "explicitSeedInputHash": seed_hash, "threads": args.threads, "rngSeed": args.rng_seed,
                   "budgetSeconds": args.budget_seconds, "improvements": [], "diverse": [], "rounds": []}
        if archive:
            metrics.update(algorithm="archive-scale", budgetSeconds=None, maxTicks=args.max_ticks, checkpoints=[])
        round_info = {}
        no_finish_ticks = None
        interrupted_ticks = None
        native_usage = {}
        loss = {}
        diverse_hashes = set()
        previous_sigterm = None
        if args.save_state and hasattr(signal, "SIGTERM"):
            def _handle_sigterm(signum, frame):
                raise KeyboardInterrupt()
            previous_sigterm = signal.signal(signal.SIGTERM, _handle_sigterm)
        with subprocess.Popen(command_line, cwd=CLIENT, stdout=subprocess.PIPE, encoding="utf-8",
                              creationflags=fingering_sim.QUIET) as process:
            try:
                for line in process.stdout:
                    if line.startswith("CHECKPOINT "):
                        summary = json.loads(line.split(maxsplit=1)[1])
                        tick_count = summary["simulatedTicks"]
                        index = len(metrics["checkpoints"])
                        if index >= len(checkpoints) or checkpoints[index] != tick_count:
                            raise ValueError("搜索未按精确拍数产生检查点。")
                        if "edgesFile" in summary:
                            report = verified_checkpoint(summary, best, race, native, search, scene, track, js,
                                                         scratch, trace, js_trace, checkpoint_path(args.out, tick_count))
                            summary.update(report)
                        metrics["checkpoints"].append(summary)
                        search_event("checkpoint", summary)
                        if args.metrics:
                            write_atomic(args.metrics, metrics)
                        result = f"{summary['continuousFinishMs']:.3f} ms" if "path" in summary else "暂无完赛"
                        print(f"检查点 {tick_count:,} 拍，{summary['activeCells']:,} 活跃格，{result}", flush=True)
                        continue
                    if line.startswith("TELEMETRY "):
                        _, label, payload = line.split(maxsplit=2)
                        stats = json.loads(payload)
                        metrics[label] = stats
                        print_telemetry({"baseline": "基线", "firstRound": "首个完赛轮", "optimized": "优化后"}[label], stats)
                        continue
                    if line.startswith("FORK "):
                        loss = json.loads(line.split(maxsplit=1)[1])
                        continue
                    if line.startswith("ROUND_BEGIN "):
                        round_info = json.loads(line.split(maxsplit=1)[1])
                        if round_info["mode"] == "fork":
                            round_info.update(loss)
                        print(f"第 {round_info['round']} 轮 {round_info['mode']}，"
                              f"Gate {round_info['startGate']} / {round_info['gates']}，"
                              f"tick {round_info['startTick']}，束宽 {round_info['beamWidth']}", flush=True)
                        continue
                    if line.startswith("ROUND_END "):
                        stats = {**round_info, **json.loads(line.split(maxsplit=1)[1])}
                        metrics["rounds"].append(stats)
                        fitted = "无样本" if stats["rmseMs"] is None else f"{stats['rmseMs']:.2f} ms"
                        predictive = stats["newSamplesPreFitRmseMs"]
                        held_out = "无新样本" if predictive is None else f"{predictive:.2f} ms"
                        elite = stats.get("newElitePreFitRmseMs")
                        elite = "无新样本" if elite is None else f"{elite:.2f} ms"
                        print(f"第 {stats['round']} 轮到达 Gate {stats['reachedGate']}，完赛 {stats['finishes']} 条，"
                              f"精英拟合 RMSE {fitted}，全部新样本拟合前 RMSE {held_out}，"
                              f"新精英拟合前 RMSE {elite}", flush=True)
                        if "coveredGates" in stats:
                            print(f"精英样本覆盖 {stats['coveredGates']}/{stats['totalGates']} 道门，"
                                  f"本轮 iCEM 滚动 {stats['lookaheadDecisions']} 次", flush=True)
                        continue
                    tag, *fields = line.split()
                    if tag == "ARCHIVE_PROGRESS":
                        total, cells, gate, elapsed = fields
                        search_event("progress", dict(simulatedTicks=int(total), activeCells=int(cells),
                                                      furthestGate=int(gate), elapsedSeconds=float(elapsed)))
                        print(line.rstrip(), flush=True)
                        continue
                    if tag == "RESUMED":
                        r_ticks, r_elapsed, r_cells, r_gate, r_nodes, r_ms = fields
                        r_ticks = int(r_ticks)
                        checkpoints = tuple(t for t in checkpoints if t > r_ticks)
                        metrics["resumedFrom"] = dict(
                            path=str(args.resume_state), simulatedTicks=r_ticks,
                            elapsedSeconds=float(r_elapsed), activeCells=int(r_cells),
                            furthestGate=int(r_gate), dagNodes=int(r_nodes), loadMs=float(r_ms),
                        )
                        print(f"已从检查点恢复：{r_ticks:,} 拍，{int(r_cells):,} 活跃格，"
                              f"DAG {int(r_nodes):,} 节点，重建耗时 {float(r_ms):.1f} ms", flush=True)
                        continue
                    if tag == "STATE_SAVED":
                        s_ticks, s_bytes, s_ms, *s_path = fields
                        metrics["lastStateCheckpoint"] = dict(
                            simulatedTicks=int(s_ticks), bytes=int(s_bytes),
                            saveMs=float(s_ms), path=" ".join(s_path),
                        )
                        print(f"状态检查点已保存：{int(s_ticks):,} 拍，{int(s_bytes) / 1048576:.2f} MB，"
                              f"耗时 {float(s_ms):.1f} ms", flush=True)
                        continue
                    if tag == "INTERRUPTED":
                        interrupted_ticks = int(fields[0])
                        print(f"收到中断信号，已在 {interrupted_ticks:,} 拍安全保存状态检查点。", flush=True)
                        continue
                    if tag == "SEARCH_USAGE":
                        native_usage = json.loads(line.split(maxsplit=1)[1])
                        continue
                    if tag == "ARCHIVE_NO_FINISH":
                        no_finish_ticks = int(fields[0])
                        continue
                    if tag == "GEODESIC":
                        geometry = json.loads(line.split(maxsplit=1)[1])
                        metrics["geodesic"] = geometry
                        print(f"测地距离场 {geometry['layers']} 层 × {geometry['lanes']} 档，"
                              f"{geometry['fallbackNodes']} 个回退，"
                              f"终圈 {geometry['lapMetres']:.2f} m，全程 {geometry['totalMetres']:.2f} m，"
                              f"建表 {geometry['buildMs']:.1f} ms", flush=True)
                        continue
                    if tag in ("BEST", "DIVERSE"):
                        finish = Finish.parse(fields)
                        ms, ticks, continuous = finish.race_ms, finish.ticks, finish.continuous_ms
                        name, *detail = fields[3:]
                        source_edges = scratch / name
                        trajectory = export_data(race, decode_edges(source_edges.read_text("ascii")), ms)
                        trajectory["race"]["continuousFinishMs"] = continuous
                        key_hash = input_hash(race, trajectory["ticks"])
                        if len(trajectory["ticks"]) != ticks:
                            raise ValueError("搜索输出的事件数与日志帧数不一致。")
                        result = replay_native(native, scene, source_edges, trace)
                        result.require_finish(ms, ticks)
                        source_edges.unlink()
                        candidate.write_bytes(fingering.encode(trajectory))
                        verify_js(js, candidate, track, js_trace, result)
                        if tag == "BEST":
                            phase, lo, hi, section, gain = detail[:5]
                            if best is None and seed_replay and (phase != "seed" or key_hash != seed_hash or
                                                               (ms, ticks) != (seed_replay.race_ms, seed_replay.ticks)):
                                raise ValueError("原生搜索没有以已验证的显式种子作为初始最优。")
                            if best is not None and (not finish.improves(best) or key_hash in (seed_hash, original_hash)):
                                raise ValueError("搜索试图提交重复或非严格改进的最佳指法。")
                            lo, hi = int(lo), int(hi)
                            changed = None
                            if phase in ("fork", "global"):
                                if not 0 <= lo < hi == ticks or lo != round_info.get("startTick"):
                                    raise ValueError("前向搜索拍段与当前轮的起点或终点不一致。")
                                if phase == "fork":
                                    changed = first_changed_tick(best_ticks, trajectory["ticks"], lo)
                            write_atomic(args.out, trajectory)
                            best, best_ticks = finish, trajectory["ticks"]
                            metrics["improvements"].append(
                                dict(phase=phase, raceMs=ms, ticks=ticks, continuousFinishMs=continuous,
                                     round=round_info.get("round"), startGate=round_info.get("startGate", 0),
                                     window=[lo, hi], firstChangedTick=changed, section=int(section), inputHash=key_hash))
                            if archive and len(detail) == 7:
                                count, elapsed = detail[5:]
                                stats = dict(simulatedTicks=int(count), elapsedSeconds=float(elapsed),
                                             raceMs=ms, continuousFinishMs=continuous)
                                metrics["improvements"][-1].update(stats)
                                search_event("incumbent", stats)
                            print(f"{phase} 最佳 {ms} ms / {ticks} 拍，连续冲线 {continuous:.6f} ms，"
                                  f"搜索拍段 [{lo}, {hi})，路段 {section}，提速 {float(gain):.6f} ms",
                                  flush=True)
                        else:
                            out = args.diverse_dir / f"trajectory-{int(detail[0]):02d}.json"
                            best_hash = metrics["improvements"][-1]["inputHash"]
                            if key_hash in diverse_hashes or key_hash in (seed_hash, original_hash, best_hash):
                                raise ValueError("多样轨迹 input_hash 重复。")
                            diverse_hashes.add(key_hash)
                            write_atomic(out, trajectory)
                            metrics["diverse"].append(dict(path=str(out), raceMs=ms, ticks=ticks,
                                                           continuousFinishMs=continuous, inputHash=key_hash))
                            print(f"多样轨迹 {out.name}，{ms} ms / {ticks} 拍，救援 0，C++ / JS 逐位一致", flush=True)
                    elif tag == "FINAL":
                        final = Finish.parse(fields)
                    elif tag == "RATE":
                        phase, rate, avg, total, progress, evaluated, passed, finished, elapsed = fields
                        search_event("progress", dict(simulatedTicks=int(total), elapsedSeconds=float(elapsed)))
                        if phase == "final":
                            metrics["search"] = dict(ticks=int(total), ticksPerSecond=int(avg), candidates=int(evaluated),
                                                     passedGate=int(passed), finishedCandidates=int(finished),
                                                     elapsedSeconds=float(elapsed))
                            print(f"累计推演 {total} 拍，平均 {avg} ticks/s，评估 {evaluated} 次，"
                                  f"候选过门 {passed} 次，候选完赛 {finished} 次", flush=True)
                        else:
                            print(f"{phase} {rate} ticks/s，累计均值 {avg} ticks/s，推演 {total} 拍，进度 {progress} m", flush=True)
                    else:
                        print(line.rstrip(), flush=True)
            except BaseException:
                if process.poll() is None:
                    if args.save_state:
                        process.terminate()
                        try:
                            process.wait(timeout=15)
                        except subprocess.TimeoutExpired:
                            process.kill()
                    else:
                        process.kill()
                raise
            finally:
                if previous_sigterm is not None:
                    signal.signal(signal.SIGTERM, previous_sigterm)
        if interrupted_ticks is not None:
            metrics["status"] = "interrupted_with_checkpoint"
            metrics["interruptedTicks"] = interrupted_ticks
            if args.metrics:
                write_atomic(args.metrics, metrics)
            return
        if process.returncode:
            raise RuntimeError("原生搜索未正常结束。")
        if archive:
            if len(metrics["checkpoints"]) != len(checkpoints):
                raise RuntimeError("搜索缺少最终算力检查点。")
            last_checkpoint = metrics["checkpoints"][-1]
            metrics["search"] = dict(ticks=checkpoints[-1], elapsedSeconds=last_checkpoint["elapsedSeconds"])
            metrics["nativeUsage"] = {key: last_checkpoint[key] for key in (
                "workerThreads", "workerBatches", "workerDispatchSeconds", "nativeTicksPerSecond",
                "workerTicks", "nativeCpuSeconds", "nativeAvgCpuCores",
            ) if key in last_checkpoint}
            if args.allow_no_finish and best is None and no_finish_ticks == checkpoints[-1] and "path" not in last_checkpoint:
                metrics["status"] = "budget_complete_without_finish"
                if args.metrics:
                    write_atomic(args.metrics, metrics)
                print(f"吞吐测试完成 {no_finish_ticks:,} 拍，没有完赛指法。", flush=True)
                return
            if "path" not in last_checkpoint:
                raise RuntimeError("搜索缺少已经验证的最终算力检查点。")
            metrics["optimized"] = last_checkpoint
        if best is None or best != final:
            raise RuntimeError("搜索结束时缺少已验证的完赛结果。")
        if native_usage:
            metrics["nativeUsage"] = native_usage
        result = json.loads(args.out.read_text("utf-8"))
        standard = fingering.standard_problems(result)
        if standard:
            raise ValueError("；".join(standard))
        edges = scratch / "final.edges"
        edges.write_text(encode_edges(result["ticks"]), "ascii")
        native_result = replay_native(native, scene, edges, trace)
        native_result.require_finish(best.race_ms, best.ticks)
        verify_js(js, args.out, track, js_trace, native_result)
        print(f"终验 finished，救援 0，格式 0 项错误，C++ / JS {best.ticks} 拍逐位一致，{best.race_ms} ms。", flush=True)
        metrics["optimizedInputHash"] = input_hash(race, result["ticks"])
        metrics["verification"] = dict(ticks=best.ticks, done="finished", rescues=0, bitExact=True,
                                       assistedTaps=native_result.taps, standardErrors=0)
        if args.metrics:
            write_atomic(args.metrics, metrics)
        search_event("final", {**metrics.get("optimized", {}), **metrics.get("nativeUsage", {}),
                               "simulatedTicks": metrics["search"]["ticks"],
                               "elapsedSeconds": metrics["search"]["elapsedSeconds"]})
        print(f"最佳 input_hash {metrics['optimizedInputHash']}", flush=True)
        print(f"最佳指法 {args.out}", flush=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--seed", type=lambda name: Path(name).resolve())
    mode.add_argument("--from-scratch", action="store_true", help="从第 0 拍空白起跑，不读取种子")
    parser.add_argument("--track", help=f"默认 {DEFAULT_TRACK}，或显式种子的配置")
    parser.add_argument("--kart", type=int, metavar="0..65535", help=f"默认 {DEFAULT_KART}")
    parser.add_argument("--laps", type=int, choices=range(1, 10), default=None)
    parser.add_argument("--region")
    parser.add_argument("--speed", type=int, choices=range(10))
    parser.add_argument("--personal-nitro", action=argparse.BooleanOptionalAction)
    parser.add_argument("--start-slot", type=int, choices=(0,))
    parser.add_argument("--algorithm", choices=("pulse", "archive-scale"), default="pulse")
    parser.add_argument("--max-ticks", type=int, help="archive-scale 的精确搜索物理拍数")
    parser.add_argument("--save-state", type=lambda name: Path(name).resolve(),
                        help="保存 archive-scale 完整二进制状态检查点（供断点续跑）")
    parser.add_argument("--save-state-interval", type=float, default=0.0,
                        help="定期保存状态检查点的间隔秒数（0 表示仅在倍增检查点和中断时保存）")
    parser.add_argument("--resume-state", type=lambda name: Path(name).resolve(),
                        help="从已保存的 archive-scale 状态检查点断点续跑")
    parser.add_argument("--allow-no-finish", action="store_true", help="仅吞吐测试可在无完赛的情况下交付精确预算指标")
    parser.add_argument("--prepare-only", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--rng-seed", type=int, help="仅控制搜索随机数，不读取种子指法")
    parser.add_argument("--budget-seconds", type=float, default=120)
    parser.add_argument("--threads", type=int, default=os.cpu_count() or 1)
    parser.add_argument("--out", type=lambda name: Path(name).resolve(), default=config.LOCAL / "search-best.json")
    parser.add_argument("--diverse-dir", type=lambda name: Path(name).resolve())
    parser.add_argument("--metrics", type=lambda name: Path(name).resolve(), help="保存分段遥测、搜索统计与 input_hash")
    args = parser.parse_args(argv)
    if args.algorithm == "archive-scale":
        if not args.from_scratch or args.diverse_dir or not args.max_ticks or not 0 < args.max_ticks < 2**64:
            parser.error("archive-scale 需要 --from-scratch 和正整数 --max-ticks，不能同时指定 --diverse-dir。")
        if not math.isfinite(args.save_state_interval) or not 0 <= args.save_state_interval <= 86400:
            parser.error("--save-state-interval 应为 0–86400 秒。")
        if args.resume_state is not None and not args.resume_state.is_file():
            parser.error(f"找不到状态检查点文件：{args.resume_state}")
    elif args.max_ticks is not None or args.allow_no_finish or args.save_state or args.resume_state or args.save_state_interval:
        parser.error("--max-ticks、--allow-no-finish 及状态检查点参数仅用于 archive-scale。")
    if not math.isfinite(args.budget_seconds) or not 0 < args.budget_seconds <= 86400 or not 1 <= args.threads <= 256:
        parser.error("搜索预算应为 0–86400 秒之间的正数，线程数应为 1–256。")
    if args.rng_seed is not None and not 0 <= args.rng_seed < 2**32:
        parser.error("搜索随机数种子应为 0–4294967295。")
    if args.track is not None and not fingering.TRACK.fullmatch(args.track):
        parser.error("赛道编号只允许字母、数字及下划线（最多 64 字符）。")
    if args.kart is not None and not 0 <= args.kart <= 65535:
        parser.error("车型编号应为 0–65535。")
    try:
        run(args)
    except (OSError, ValueError, RuntimeError) as error:
        parser.exit(1, f"搜索失败：{error}\n")


if __name__ == "__main__":
    main()
