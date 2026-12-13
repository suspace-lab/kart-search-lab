// Independent JS replay of a search export, in the same trace layout as kart-native-env --replay.
import { readFileSync, writeFileSync } from "node:fs";
import { KartEnv } from "./kartenv";
import { loadRailRegistry } from "./rail-config";
import { driveByEdges, parseTrajectory } from "./live-trajectory";

const [source, track, output] = process.argv.slice(2);
if (!source || !track || !output) throw new Error("usage: search-replay <fingering.json> <track.1s> <states.txt>");
const trajectory = parseTrajectory(JSON.parse(readFileSync(source, "utf8")));
if (trajectory.dualBoostAuto) throw new Error("the search replay requires explicit dual-booster taps");
const env = new KartEnv({ track, trackId: trajectory.track, param: "practiceV1-param.xml",
  laps: trajectory.laps, tickMs: trajectory.tickMs, kartItemId: trajectory.kart,
  speedGrade: trajectory.speed, version: trajectory.region, booster: trajectory.booster === 1, dualBoost: "keys",
  railConfig: await loadRailRegistry(track),
  allowRouteSurfaces: (process.env.KART_EXPERIMENTAL_ROUTE_SURFACES ?? "").split(",").filter(Boolean) });
env.reset();
const drive = driveByEdges(env);
const buffer = Buffer.alloc(8);
const hex = (value: number) => {
  buffer.writeDoubleBE(value);
  return buffer.toString("hex");
};
const doneCode = { "": 0, finished: 1, fell: 2, stuck: 3 };
const lines: string[] = [];
for (const { edges } of trajectory.ticks) {
  if (env.done) break;
  drive.edges = edges!;
  env.step(drive.held);
  const v = env.v, p = v.body.position, u = v.body.linearVelocity;
  const state = [p.x, p.y, p.z, u.x, u.y, u.z, v.state.boostGauge, v.state.nitro,
    v.runtime.physicsState, v.runtime.animationSlot, doneCode[env.done], 0];
  lines.push("S " + state.map(hex).join(" "));
}
lines.push(`E ${lines.length} ${doneCode[env.done]} ${env.raceMs} ${env.taps} ${env.rescues}`);
writeFileSync(output, lines.join("\n") + "\n");
