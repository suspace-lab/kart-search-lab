"""Replay two trajectories and decompose their finish-time difference in 3D."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import tempfile

import fingering
import native_engine
import search_trajectory as search


def decompose(left_metres, left_ms, right_metres, right_ms):
    """Split T = S/v symmetrically, so the two contributions add to the observed gap."""
    left_pace, right_pace = left_ms / left_metres, right_ms / right_metres
    return {
        "distanceMs": (left_metres - right_metres) * (left_pace + right_pace) / 2,
        "speedMs": (left_pace - right_pace) * (left_metres + right_metres) / 2,
    }


def compare(left, right):
    result = decompose(left["actual3DMetersAtFinish"], left["continuousFinishMs"],
                       right["actual3DMetersAtFinish"], right["continuousFinishMs"])
    result["timeGapMs"] = left["continuousFinishMs"] - right["continuousFinishMs"]
    result["distanceGapMetres"] = left["actual3DMetersAtFinish"] - right["actual3DMetersAtFinish"]
    result["segments"] = [
        {
            "endPct": a["pct"],
            "leftMs": a["durationMs"], "rightMs": b["durationMs"],
            "leftMetres": a["actual3DMeters"], "rightMetres": b["actual3DMeters"],
            "timeGapMs": a["durationMs"] - b["durationMs"],
            "distanceGapMetres": a["actual3DMeters"] - b["actual3DMeters"],
        }
        for a, b in zip(left["segments"], right["segments"])
    ]
    return result


def diagnose(paths):
    data = [search.explicit_seed(search.load_seed(path)) for path in paths]
    race = search.Race.from_seed(data[0])
    if any(search.Race.from_seed(entry) != race for entry in data[1:]):
        raise ValueError("两份指法必须使用相同的赛道、车型和比赛配置。")
    program = native_engine.binary(build=True, search=True)
    native = native_engine.binary()
    if not program or not native:
        raise RuntimeError("需要原生搜索和重放程序。")
    track, scene, js = search.prepare(race, native)
    reports = []
    with tempfile.TemporaryDirectory(prefix="kart-physics-") as directory:
        tmp = Path(directory)
        for path, entry in zip(paths, data):
            edges, candidate = tmp / "diag.edges", tmp / "diag.json"
            edges.write_text(search.encode_edges(entry["ticks"]), "ascii")
            candidate.write_bytes(fingering.encode(entry))
            raw = search.command([program, scene, edges, tmp, "1", "1", "--telemetry-only"], search.CLIENT)
            line = next((line for line in raw.splitlines() if line.startswith("TELEMETRY baseline ")), None)
            if not line:
                raise RuntimeError("诊断未返回原生物理遥测。")
            stats = json.loads(line.split(maxsplit=2)[2])
            result = search.replay_native(native, scene, edges, tmp / "native.trace")
            result.require_finish(stats["raceMs"], len(entry["ticks"]))
            search.verify_js(js, candidate, track, tmp / "js.trace", result)
            stats.update(path=str(path), replayBitExact=True, rescues=result.rescues)
            reports.append(stats)
    return {"left": reports[0], "right": reports[1], **compare(*reports)}


def print_report(report):
    for side in ("left", "right"):
        stats = report[side]
        ticks = stats["ticks"]
        states = "、".join(f"{state} {100 * n / ticks:.2f}%（{n} 拍）"
                           for state, n in stats["physicsStateTicks"].items())
        print(f"{side} {stats['path']}，连续冲线 {stats['continuousFinishMs']:.3f} ms")
        print(f"3D 路程 {stats['actual3DMetersAtFinish']:.3f} m，整拍累计 {stats['actual3DMeters']:.3f} m，"
              f"3D 均速 {stats['actual3DMeanKmh']:.3f} km/h")
        print(f"物理状态 {states}")
        print(f"双方向键 {100 * stats['bothDirectionTicks'] / ticks:.2f}%，"
              f"主动漂移 {100 * stats['activeDriftTicks'] / ticks:.2f}%，"
              f"抓地转向 {100 * stats['ordinarySteerTicks'] / ticks:.2f}%，"
              f"CWW ≤3 拍 {stats['cwwWithinThreeTicks']} 次，二段低速锁 {stats['dualSpeedLocks']} 次")
    print(f"总差 {report['timeGapMs']:+.3f} ms，距离贡献 {report['distanceMs']:+.3f} ms，"
          f"速度贡献 {report['speedMs']:+.3f} ms")
    print("赛段     左时间 ms    右时间 ms     差值 ms       左路程 m    右路程 m    差值 m")
    for row in report["segments"]:
        end = row["endPct"]
        print(f"{end-10:>2}–{end:<3}% {row['leftMs']:>11.3f} {row['rightMs']:>11.3f} {row['timeGapMs']:>+11.3f}"
              f" {row['leftMetres']:>12.3f} {row['rightMetres']:>11.3f} {row['distanceGapMetres']:>+10.3f}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("left", type=Path)
    parser.add_argument("right", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args(argv)
    try:
        paths = [args.left.resolve(), args.right.resolve()]
        if args.out and args.out.resolve() in paths:
            raise ValueError("遥测输出路径与指法输入冲突。")
        report = diagnose(paths)
        if args.out:
            search.write_atomic(args.out, report)
        print_report(report)
    except (OSError, ValueError, RuntimeError) as error:
        parser.exit(1, f"诊断失败：{error}\n")


if __name__ == "__main__":
    main()
