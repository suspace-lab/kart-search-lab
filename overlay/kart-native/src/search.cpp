// Standalone search. It drives the production headless race through ordered key events.
#include "env.h"
#include "search_telemetry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kart {
thread_local SearchTickProbe* searchTickProbe = nullptr;
// The search never attaches a trainer trace.
void traceRaceTick(void*, int, const void*) {}
}  // namespace kart

namespace {
using namespace kart;
using namespace DrivingAction;
using Clock = std::chrono::steady_clock;
using Edges = std::vector<InputEvent>;
using Timeline = std::vector<Edges>;
constexpr int MaxTicks = 37500;
constexpr int TickMs = 16;
constexpr int MaxTailMs = 224;
constexpr int GateMetres = 27;
constexpr int LineHashMetres = 28;
constexpr int ArchiveSize = 16;

bool validAction(int a, int down) {
  return ((a >= 0 && a <= 6) || a == 8 || (a == 11 && down == 0)) && (down == 0 || down == 1);
}

Timeline readTimeline(std::istream& in) {
  int size;
  if (!(in >> size) || size < 1 || size > MaxTicks) throw std::runtime_error("invalid trajectory length");
  Timeline timeline(size);
  for (auto& edges : timeline) {
    int count;
    if (!(in >> count) || count < 0 || count > 64) throw std::runtime_error("invalid edge count");
    for (int i = 0; i < count; ++i) {
      int action, down;
      if (!(in >> action >> down) || !validAction(action, down)) throw std::runtime_error("invalid key edge");
      edges.push_back({action, down != 0});
    }
  }
  std::string extra;
  if (in >> extra) throw std::runtime_error("unexpected data after the trajectory");
  return timeline;
}

void writeTimeline(std::ostream& out, const Timeline& timeline) {
  out << timeline.size() << '\n';
  for (const auto& edges : timeline) {
    out << edges.size();
    for (auto e : edges) out << ' ' << e.action << ' ' << e.down;
    out << '\n';
  }
  if (!out) throw std::runtime_error("writing trajectory failed");
}

constexpr std::pair<int, bool Keys::*> keyOrder[] = {
  {Forward, &Keys::up}, {Reverse, &Keys::down}, {SteerLeft, &Keys::left}, {SteerRight, &Keys::right},
  {Drift, &Keys::drift}, {UseItemOrBooster, &Keys::boost}, {GaugeState, &Keys::exceed},
};

void align(Edges& edges, Keys from, Keys to) {
  for (auto [action, field] : keyOrder)
    if (from.*field != to.*field) edges.push_back({action, to.*field});
}

void pulse(Edges& edges, int action, bool held) {
  if (edges.size() <= 62) {
    edges.push_back({action, !held});
    edges.push_back({action, held});
  }
}

// A pair of opposite edges in a tick is a pulse. Other edges either bound a held interval
// or stand alone, including redundant edges. Their original order is part of the encoding.
struct Switch {
  int tick;
  int order;
  InputEvent first;
  std::vector<std::pair<int, InputEvent>> rest;
  int intervalEnd = -1;
};

std::vector<Switch> encodeSwitches(const Timeline& timeline, int start, int end) {
  std::vector<Switch> switches;
  int open[12];
  std::fill(std::begin(open), std::end(open), -1);
  for (int tick = start; tick < end; ++tick) {
    int last[12];
    std::fill(std::begin(last), std::end(last), -1);
    for (int order = 0; order < static_cast<int>(timeline[tick].size()); ++order) {
      const auto edge = timeline[tick][order];
      int& previous = last[edge.action];
      if (previous >= 0) {
        switches[previous].rest.emplace_back(order, edge);
        continue;
      }
      previous = static_cast<int>(switches.size());
      switches.push_back({tick, order, edge, {}, -1});
    }
    for (int id : last) {
      if (id < 0 || !switches[id].rest.empty()) continue;
      const auto edge = switches[id].first;
      int& down = open[edge.action];
      if (!edge.down && down >= 0) switches[down].intervalEnd = id;
      down = edge.down ? id : -1;
    }
  }
  return switches;
}

Timeline compileSwitches(const std::vector<Switch>& switches, int start, int end) {
  using Ordered = std::pair<std::pair<int, int>, InputEvent>;
  std::vector<std::vector<Ordered>> frames(end - start);
  for (const auto& s : switches) {
    auto& frame = frames[s.tick - start];
    frame.push_back({{s.order, s.first.action}, s.first});
    for (auto [order, edge] : s.rest) frame.push_back({{order, edge.action}, edge});
  }
  Timeline out(end - start);
  for (size_t i = 0; i < frames.size(); ++i) {
    auto& frame = frames[i];
    std::stable_sort(frame.begin(), frame.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& item : frame) out[i].push_back(item.second);
  }
  return out;
}

const RoadDesc* descriptor(const RoadDesc* value, const Scene& scene) {
  return value ? &scene.descriptors.at(value->id) : nullptr;
}

double remaining(const KartEnv& env) {
  const auto& route = env.track.route;
  if (route.lap > env.laps) return 0;
  const auto& info = env.scene->info;
  const bool last = route.lap == env.laps;
  const double regular = info.finishRegular[info.finishFirst];
  const double current = (last ? info.finishFinal : info.finishRegular)[route.section] - route.localDistance;
  const double distance = last ? current : current + std::max(0.0, env.laps - route.lap - 1) * regular
                                                    + info.finishFinal[info.finishFirst];
  return std::isfinite(distance) ? std::max(0.0, distance)
    : (std::isfinite(regular) ? std::max(0.0, regular) : 0.0) * std::max(1.0, env.laps - route.lap + 1);
}

double crossingTime(int tick, double remainingMetres, double advanceMetres) {
  return (tick - 1) * TickMs + TickMs * remainingMetres / std::max(remainingMetres, advanceMetres);
}

// Use the actual gate plane. The route's distance is clamped at the section end
// and resets on finishing, so subtracting the two route projections loses overshoot.
double lapCrossing(int tick, const Scene& scene, RouteState before, RouteState after, Vec3 p, Vec3 q, int laps) {
  double fraction = 2;
  auto examine = [&](const RouteEdge& edge) {
    if (edge.section != scene.firstSection && !(edge.gate.final && before.lap == laps)) return;
    if (edge.section != after.section && before.lap != laps) return;
    for (const auto& tri : edge.gate.triangles) {
      const Vec3& a = tri[0];
      const Vec3 u = vec(tri[1].x - a.x, tri[1].y - a.y, tri[1].z - a.z);
      const Vec3 v = vec(tri[2].x - a.x, tri[2].y - a.y, tri[2].z - a.z);
      const Vec3 n = vec(u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x);
      auto dot = [](Vec3 x, Vec3 y) { return x.x * y.x + x.y * y.y + x.z * y.z; };
      const double rem = dot(n, vec(a.x - p.x, a.y - p.y, a.z - p.z));
      const double advance = dot(n, vec(q.x - p.x, q.y - p.y, q.z - p.z));
      if (advance == 0) continue;
      const double f = rem / advance;
      if (f < -1e-5 || f > 1 + 1e-5) continue;
      const Vec3 at = vec(p.x + f * (q.x - p.x) - a.x, p.y + f * (q.y - p.y) - a.y, p.z + f * (q.z - p.z) - a.z);
      const double uu = dot(u, u), vv = dot(v, v), uv = dot(u, v);
      const double det = uu * vv - uv * uv;
      if (det <= 0) continue;
      const double x = (dot(at, u) * vv - dot(at, v) * uv) / det;
      const double y = (dot(at, v) * uu - dot(at, u) * uv) / det;
      if (x >= -1e-5 && y >= -1e-5 && x + y <= 1 + 1e-5) fraction = std::min(fraction, f);
    }
  };
  const auto& outgoing = scene.sections[before.section].outgoing;
  for (const auto& edge : outgoing) examine(edge);
  // Track::updateRoute can advance through two adjacent gates in a single tick.
  if (fraction > 1 + 1e-5)
    for (const auto& edge : outgoing)
      for (const auto& next : scene.sections[edge.section].outgoing) examine(next);
  if (fraction > 1 + 1e-5) return std::numeric_limits<double>::quiet_NaN();
  return crossingTime(tick, std::clamp(fraction, 0.0, 1.0), 1.0);
}

struct Finish {
  int ms = 0;
  double continuous = 0;

  bool improves(Finish other) const {
    return continuous < other.continuous;
  }
  auto order() const { return std::make_pair(ms, continuous); }
};

// An intentional cut is only legal in the finite tail with a live mini window.
bool legalNitroTail(const Runtime& runtime) {
  return runtime.driftLifecycleB50 > 0 && runtime.stateRemainingMs > 0 &&
      runtime.stateRemainingMs <= MaxTailMs;
}

struct Snapshot {
  KartEnv env;
  Keys fileHeld;
  double seenRescues = 0, progressMetres = 0;
  int tick = 0;
  bool wall = false;
  int walls = 0, hardWalls = 0, liveNitroForwardUps = 0, unsafeNitroForwardUps = 0, coastTicks = 0;
  double crossedAt = 0;
  uint64_t lineHash = 14695981039346656037ull;
  int nextCheckpoint = LineHashMetres;
  uint64_t trace = 14695981039346656037ull;

  Snapshot() = default;
  Snapshot(const Snapshot& other)
      : env(other.env), fileHeld(other.fileHeld), seenRescues(other.seenRescues),
        progressMetres(other.progressMetres), tick(other.tick), wall(other.wall),
        walls(other.walls), hardWalls(other.hardWalls), liveNitroForwardUps(other.liveNitroForwardUps),
        unsafeNitroForwardUps(other.unsafeNitroForwardUps), coastTicks(other.coastTicks),
        crossedAt(other.crossedAt), lineHash(other.lineHash), nextCheckpoint(other.nextCheckpoint), trace(other.trace) {
    if (env.obstacles.surface) env.obstacles.surface = std::make_shared<ObstacleSurface>(*env.obstacles.surface);
  }
  Snapshot& operator=(const Snapshot& other) {
    if (this != &other) *this = Snapshot(other);
    return *this;
  }
  Snapshot(Snapshot&&) = default;
  Snapshot& operator=(Snapshot&&) = default;

  double speed() const { return env.displaySpeedKmh(); }
  double gauge() const { return env.v.state.boostGauge; }
  double nitro() const { return env.v.state.nitro; }
  bool valid() const { return env.rescues == 0 && (env.done == Done::Running || finished()); }
  bool finished() const { return env.done == Done::Finished; }
  Finish finish() const { return {static_cast<int>(env.raceMs) - TickMs, crossedAt}; }

  // Rebind engine pointers before stepping a copied snapshot on another worker.
  void bind(Scene& scene) {
    env.scene = env.track.scene = env.obstacles.scene = &scene;
    env.animation.clips = scene.clipMs;
    env.track.hit.roadDescriptor = descriptor(env.track.hit.roadDescriptor, scene);
    env.track.obstacleRayHit.roadDescriptor = descriptor(env.track.obstacleRayHit.roadDescriptor, scene);
    env.v.wheels.roadDescriptor = descriptor(env.v.wheels.roadDescriptor, scene);
    env.v.wheels.railContactDescriptor = descriptor(env.v.wheels.railContactDescriptor, scene);
    scene.obstacleSurface = env.obstacles.surface;
  }
};

double planarSpeedKmh(Vec3 velocity) {
  return std::hypot(velocity.x, velocity.z) * 3.6;
}

bool hardWallImpact(double before, double after) {
  return before >= 120 && before - after >= std::max(45., 0.20 * before);
}

struct Simulator {
  Scene scene;
  uint64_t ticks = 0;

  explicit Simulator(const Scene& source) : scene(source) {
    scene.obstacleSurface.reset();
    for (auto& triangle : scene.triangles) triangle.roadDescriptor = descriptor(triangle.roadDescriptor, scene);
  }

  Snapshot start() {
    scene.obstacleSurface.reset();
    Snapshot s;
    s.env.attach(scene, DualBoost::Keys);
    s.env.reset();
    return s;
  }

  template <bool LegacyDiagnostics = true>
  void step(Snapshot& s, const Edges& edges, double total) {
    const auto before = s.env.track.route;
    const Vec3 position = s.env.v.body.position;
    const Vec3 velocity = s.env.v.body.linearVelocity;
    const double previousProgress = s.progressMetres;
    if constexpr (LegacyDiagnostics) {
      const auto& runtime = s.env.v.runtime;
      const auto mode = runtime.physicsState;
      if ((mode == 3 || mode == 4 || mode == 10) && runtime.stateRemainingMs > TickMs) {
        bool released = false, tapped = false;
        for (auto edge : edges) {
          if (edge.action != Forward) continue;
          tapped |= released && edge.down;
          released |= !edge.down;
        }
        if (released) {
          s.liveNitroForwardUps += runtime.stateRemainingMs > 32;
          s.unsafeNitroForwardUps += !tapped || !legalNitroTail(runtime);
        }
      }
    }
    const auto result = s.env.stepEdges(edges.data(), static_cast<int>(edges.size()), s.fileHeld, s.seenRescues);
    if constexpr (LegacyDiagnostics)
      s.coastTicks = s.env.v.runtime.physicsState == 0 ? s.coastTicks + 1 : 0;
    s.wall = result.wall;
    s.walls += result.wall;
    if (result.wall && hardWallImpact(planarSpeedKmh(velocity), planarSpeedKmh(s.env.v.body.linearVelocity)))
      ++s.hardWalls;
    if (s.env.track.route.lap > before.lap && before.lap >= 1)
      s.crossedAt = lapCrossing(s.tick + 1, scene, before, s.env.track.route, position, s.env.v.body.position, s.env.laps);
    // A reverse movement or a shorter route at a fork can change the raw projection in either direction.
    // The high-water mark makes the index nondecreasing, including at rest.
    s.progressMetres = std::max(s.progressMetres, total - remaining(s.env));
    const auto& env = s.env;
    const auto& v = env.v;
    for (; s.nextCheckpoint < total && s.progressMetres >= s.nextCheckpoint; s.nextCheckpoint += LineHashMetres) {
      const double f = (s.nextCheckpoint - previousProgress) / (s.progressMetres - previousProgress);
      const auto& p = v.body.position;
      for (double sample : {position.x + f * (p.x - position.x), position.z + f * (p.z - position.z)})
        s.lineHash = (s.lineHash ^ static_cast<uint64_t>(std::llround(sample * 10))) * 1099511628211ull;
    }
    for (double d : {v.body.position.x, v.body.position.y, v.body.position.z, v.body.linearVelocity.x,
         v.body.linearVelocity.y, v.body.linearVelocity.z, v.state.boostGauge, v.state.nitro,
         v.runtime.physicsState, v.runtime.animationSlot, s.progressMetres, env.rescues,
         static_cast<double>(env.done)}) {
      s.trace = (s.trace ^ js::bitsOf(d)) * 1099511628211ull;
    }
    for (auto [action, field] : keyOrder) s.trace = (s.trace ^ (action * 2 + s.fileHeld.*field)) * 1099511628211ull;
    ++ticks;
    ++s.tick;
  }
};

std::optional<double> processCpuSeconds() {
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return std::nullopt;
  ULARGE_INTEGER systemTicks{}, userTicks{};
  systemTicks.LowPart = kernel.dwLowDateTime;
  systemTicks.HighPart = kernel.dwHighDateTime;
  userTicks.LowPart = user.dwLowDateTime;
  userTicks.HighPart = user.dwHighDateTime;
  return (systemTicks.QuadPart + userTicks.QuadPart) / 10000000.;
#else
  const auto value = std::clock();
  if (value == static_cast<std::clock_t>(-1)) return std::nullopt;
  return static_cast<double>(value) / CLOCKS_PER_SEC;
#endif
}

class Workers {
 public:
  Workers(const Scene& source, int count) {
    for (int i = 0; i < count; ++i) engines.push_back(std::make_unique<Simulator>(source));
    try {
      for (const auto& engine : engines) threads.emplace_back([this, sim = engine.get()] { work(*sim); });
    } catch (...) {
      shutdown();
      throw;
    }
  }
  ~Workers() { shutdown(); }

  void run(size_t size, std::function<void(Simulator&, size_t)> job) {
    if (!size) return;
    const auto started = Clock::now();
    std::unique_lock<std::mutex> lock(mutex);
    task = std::move(job);
    limit = size;
    next = 0;
    failure = nullptr;
    pending = threads.size();
    ++generation;
    ready.notify_all();
    complete.wait(lock, [this] { return pending == 0; });
    dispatchSeconds += std::chrono::duration<double>(Clock::now() - started).count();
    ++batches;
    if (failure) std::rethrow_exception(failure);
  }

  uint64_t ticks() const {
    uint64_t result = 0;
    for (const auto& sim : engines) result += sim->ticks;
    return result;
  }

  void resetStats() {
    for (auto& sim : engines) sim->ticks = 0;
    batches = 0;
    dispatchSeconds = 0;
  }

  // Called after a batch has finished, so the coordinator can read the
  // per-worker counters without atomics in the physics loop.
  void writeUsage(std::ostream& out, double elapsed, std::optional<double> cpuStart) const {
    out << R"(,"workerThreads":)" << threads.size() << R"(,"workerBatches":)" << batches
        << R"(,"workerDispatchSeconds":)" << dispatchSeconds
        << R"(,"nativeTicksPerSecond":)" << ticks() / std::max(elapsed, .001)
        << R"(,"workerTicks":[)";
    for (size_t i = 0; i < engines.size(); ++i) {
      if (i) out << ',';
      out << engines[i]->ticks;
    }
    out << ']';
    const auto cpuEnd = processCpuSeconds();
    if (cpuStart && cpuEnd && *cpuEnd >= *cpuStart) {
      const double cpu = *cpuEnd - *cpuStart;
      out << R"(,"nativeCpuSeconds":)" << cpu << R"(,"nativeAvgCpuCores":)" << cpu / std::max(elapsed, .001);
    }
  }

 private:
  std::vector<std::unique_ptr<Simulator>> engines;
  std::vector<std::thread> threads;
  std::mutex mutex;
  std::condition_variable ready, complete;
  std::function<void(Simulator&, size_t)> task;
  std::exception_ptr failure;
  std::atomic<size_t> next{0};
  size_t limit = 0, pending = 0, generation = 0, batches = 0;
  double dispatchSeconds = 0;
  bool stop = false;

  void shutdown() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop = true;
    }
    ready.notify_all();
    for (auto& thread : threads) thread.join();
  }

  void work(Simulator& sim) {
    size_t seen = 0;
    std::unique_lock<std::mutex> lock(mutex);
    for (;;) {
      ready.wait(lock, [&] { return stop || generation != seen; });
      if (stop) return;
      seen = generation;
      lock.unlock();
      try {
        for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < limit;) task(sim, i);
      } catch (...) {
        lock.lock();
        if (!failure) failure = std::current_exception();
        lock.unlock();
      }
      lock.lock();
      if (--pending == 0) complete.notify_one();
    }
  }
};

bool nitroBurning(const Snapshot& s) {
  const auto mode = s.env.v.runtime.physicsState;
  return mode == 3 || mode == 4 || mode == 10;
}

bool exceedReady(const Vehicle& v) {
  return v.tuning.instAccelGaugeLength > 0 && !v.runtime.instantAccelerationActive &&
         v.runtime.instantGauge >= v.tuning.instAccelGaugeMinUsable;
}

double angle(Vec3 from, Vec3 to) {
  return std::atan2(to.x * from.z - to.z * from.x, to.x * from.x + to.z * from.z);
}

Vec3 gateCenter(const RouteGate& gate) {
  Vec3 center;
  for (const auto& triangle : gate.triangles)
    for (const auto& point : triangle) {
      center.x += point.x / 6;
      center.y += point.y / 6;
      center.z += point.z / 6;
    }
  return center;
}

// Mark curvature in the same remaining-distance coordinates used by the simulation.
class GateLayout {
 public:
  void build(const Scene& scene, double total) {
    curve.assign(static_cast<size_t>(std::ceil(total / Cell)) + 1, 0);
    metres = {0};
    const auto& info = scene.info;
    const double lapLength = info.finishRegular[info.finishFirst];
    const double finalLength = info.finishFinal[info.finishFirst];
    auto mark = [&](double localFrom, double localTo, size_t section, unsigned char severity) {
      // The launch connector can have lap 0. Its projected progress uses the regular distance table.
      for (int lap = 0; lap <= scene.laps; ++lap) {
        const bool final = lap == scene.laps;
        const auto& distance = final ? info.finishFinal : info.finishRegular;
        if (!std::isfinite(distance[section])) continue;
        const double offset = final ? 0 : std::max(0., scene.laps - lap - 1) * lapLength + finalLength;
        const double from = total - offset - distance[section] + localFrom;
        const double to = total - offset - distance[section] + localTo;
        if (!std::isfinite(from) || !std::isfinite(to) || from > total || to < 0) continue;
        for (size_t cell = index(std::max(0., from)); cell <= index(std::min(total, to)); ++cell)
          curve[cell] = std::max(curve[cell], severity);
      }
    };
    for (size_t i = 0; i < scene.sections.size(); ++i) {
      const auto& section = scene.sections[i];
      if (section.frames.empty()) continue;
      Vec3 previous = section.frames.front().forward;
      double at = 0;
      for (double next = std::min(Cell, section.length); next > at; next = std::min(next + Cell, section.length)) {
        const auto sample = sampleRouteOf(scene.sections, static_cast<int>(i), next, 0, 0);
        const Vec3 tangent = sample.sampled ? sample.direction : section.frames.back().forward;
        const double curvature = std::abs(angle(previous, tangent)) / (next - at);
        if (curvature >= 0.0055) mark(at - 10, next + 4, i, curvature >= 0.009 ? 2 : 1);
        previous = tangent;
        at = next;
      }
      for (const auto& exit : section.outgoing) {
        const auto& next = scene.sections[exit.section].frames;
        const auto center = gateCenter(exit.gate);
        const auto end = section.frames.back().position;
        if ((!next.empty() && std::abs(angle(previous, next.front().forward)) > 0.14) ||
            std::hypot(center.x - end.x, center.z - end.z) > 12)
          mark(section.length - 21, section.length + 6, i, 2);
      }
    }
    while (metres.back() < total) metres.push_back(std::min(total, metres.back() + GateMetres));
  }

  bool corner(double progress) const { return curve[index(std::max(0., progress))] != 0; }

  double at(int gate) const { return metres[gate]; }
  int last() const { return static_cast<int>(metres.size()) - 1; }

 private:
  static constexpr double Cell = 4.;
  std::vector<unsigned char> curve;
  std::vector<double> metres;

  size_t index(double metres) const {
    return std::min(curve.size() - 1, static_cast<size_t>(metres / Cell));
  }
};

class Geodesic {
 public:
  struct Sample {
    double cost, lateral, offset, outside;
    Vec3 tangent;
  };

  void build(const Snapshot& initial, double total) {
    const auto start = Clock::now();
    const auto& scene = *initial.env.scene;
    const auto& info = scene.info;
    struct Span { double at; int section; };
    std::vector<Span> spans;
    int section = initial.env.track.route.section, lap = static_cast<int>(initial.env.track.route.lap);
    RouteSample finish;
    for (size_t i = 0; i < scene.sections.size() * (scene.laps + 2) && lap <= scene.laps; ++i) {
      const bool finalLap = lap == scene.laps;
      const auto& distances = finalLap ? info.finishFinal : info.finishRegular;
      if (!std::isfinite(distances[section])) break;
      const double extra = finalLap ? 0 : info.finishFinal[info.finishFirst] +
          std::max(0., scene.laps - lap - 1) * info.finishRegular[info.finishFirst];
      spans.push_back({total - extra - distances[section], section});
      const auto& edges = scene.sections[section].outgoing;
      if (edges.empty()) break;
      const RouteEdge* next = &edges.front();
      for (const auto& edge : edges) {
        if (finalLap && edge.gate.final) { next = &edge; break; }
        if (edge.section == info.next[section]) next = &edge;
      }
      if (next->section == scene.firstSection || (finalLap && next->gate.final)) {
        if (lap == 1 && scene.laps > 1) firstLapAt = total - extra;
        ++lap;
      }
      section = next->section;
      if (lap > scene.laps) {
        finish = {true, gateCenter(next->gate), next->gate.normal, vec(0, 1, 0)};
        break;
      }
    }
    if (!finish.sampled) throw std::runtime_error("geodesic could not locate the finish portal");
    std::stable_sort(spans.begin(), spans.end(), [](auto a, auto b) { return a.at < b.at; });
    size_t span = 0;
    for (double progress = 0; progress < total; progress += Step) {
      while (span + 1 < spans.size() && spans[span + 1].at <= progress) ++span;
      const auto leg = spans[span];
      const auto& route = scene.sections[leg.section];
      if (route.frames.empty()) continue;
      const double local = std::max(0., progress - leg.at);
      const double at = std::min(local, route.length);
      auto road = sampleRouteOf(scene.sections, leg.section, at, 0, 0);
      if (!road.sampled) {
        const auto& frame = at == 0 ? route.frames.front() : route.frames.back();
        road = {true, frame.position, frame.forward, frame.up};
      }
      if (local > route.length && span + 1 < spans.size()) {
        const auto& next = scene.sections[spans[span + 1].section].frames;
        if (!next.empty()) {
          const auto& a = route.frames.back();
          const double fraction = (local - route.length) / (spans[span + 1].at - leg.at - route.length);
          road.point = mix(a.position, next.front().position, fraction);
          road.direction = mix(a.forward, next.front().forward, fraction);
        }
      }
      appendWithPortal(scene, road, progress);
    }
    if (!layers.empty()) finish.point.y = layers.back().center.y;
    appendWithPortal(scene, finish, total);
    if (layers.empty() || layers.back().progress != total)
      throw std::runtime_error("finish portal has no drivable surface");
    for (auto& lane : layers.back().lanes) if (lane.valid) lane.cost = 0;
    for (size_t i = layers.size() - 1; i-- > 0;) {
      auto& from = layers[i];
      const auto& to = layers[i + 1];
      for (size_t j = 0; j < LaneCount; ++j) {
        auto& a = from.lanes[j];
        if (!a.valid) continue;
        for (size_t k = 0; k < LaneCount; ++k) {
          const auto& b = to.lanes[k];
          const double length = distance(a.p, b.p);
          if (length + b.cost >= a.cost || !connected(scene, a.p, b.p, to.progress - from.progress)) continue;
          a.cost = length + b.cost;
        }
        if (!std::isfinite(a.cost)) ++disconnected;
      }
      if (std::none_of(from.lanes.begin(), from.lanes.end(), [](const auto& lane) { return std::isfinite(lane.cost); })) {
        std::ostringstream message;
        message << "geodesic disconnected at " << from.progress << "m -> " << to.progress << "m"
                << " [" << from.center.x << ',' << from.center.y << ',' << from.center.z << "] -> ["
                << to.center.x << ',' << to.center.y << ',' << to.center.z << ']';
        throw std::runtime_error(message.str());
      }
      centreLength += distance(from.center, to.center);
    }
    finishDistance = atLayer(layers.front(), initial.env.v.body.position).cost;
    const auto startLayer = std::lower_bound(layers.begin(), layers.end(), firstLapAt,
        [](const Layer& layer, double at) { return layer.progress < at; });
    lapDistance = scene.laps == 1 ? finishDistance :
        std::min_element(startLayer->lanes.begin(), startLayer->lanes.end(),
            [](const Lane& a, const Lane& b) { return a.cost < b.cost; })->cost;
    std::cout << "GEODESIC {\"layers\":" << layers.size() << ",\"lanes\":" << LaneCount
              << ",\"fallbackNodes\":0,\"unsupportedSlices\":" << unsupported << ",\"disconnectedNodes\":" << disconnected
              << ",\"lapMetres\":" << lapDistance << ",\"totalMetres\":" << finishDistance
              << ",\"centerMetres\":" << centreLength << ",\"buildMs\":"
              << std::chrono::duration<double, std::milli>(Clock::now() - start).count() << '}' << std::endl;
  }

  Sample query(const Snapshot& state, double total) const {
    if (layers.empty()) return {std::max(0., total - state.progressMetres), 0, 0, 0, state.env.v.body.forward};
    const double at = std::clamp(total - ::remaining(state.env), 0., total);
    auto hi = std::upper_bound(layers.begin(), layers.end(), at,
        [](double progress, const Layer& layer) { return progress < layer.progress; });
    hi = std::clamp(hi, layers.begin() + 1, layers.end() - 1);
    const auto p = state.env.v.body.position;
    auto lo = hi - 1;
    double t = std::clamp((at - lo->progress) / (hi->progress - lo->progress), 0., 1.);
    if (distance(p, mix(lo->center, hi->center, t)) > 9) {
      const auto from = std::lower_bound(layers.begin(), lo, at - 12,
          [](const Layer& layer, double progress) { return layer.progress < progress; });
      double best = std::numeric_limits<double>::infinity();
      for (auto it = from; it + 1 != layers.end() && it->progress < at + 12; ++it) {
        const auto a = it->center, b = (it + 1)->center;
        const double dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
        const double f = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy + (p.z - a.z) * dz) /
                                    std::max(.001, dx * dx + dy * dy + dz * dz), 0., 1.);
        const double error = distance(p, mix(a, b, f));
        if (error < best) {
          best = error;
          lo = it;
          hi = it + 1;
          t = f;
        }
      }
    }
    const auto a = atLayer(*lo, p), b = atLayer(*hi, p);
    return {lerp(a.cost, b.cost, t), lerp(a.lateral, b.lateral, t), lerp(a.offset, b.offset, t),
            lerp(a.outside, b.outside, t), mix(lo->tangent, hi->tangent, t)};
  }

  void verify() const {
    if (layers.size() < 2 || unsupported != 0 || !(finishDistance > 0 && finishDistance < centreLength) ||
        !(lapDistance > 0 && lapDistance <= finishDistance))
      throw std::runtime_error("geodesic distance is not shorter than its 3D centre trace");
    for (size_t i = 1; i < layers.size(); ++i)
      if (!(layers[i].progress > layers[i - 1].progress) ||
          std::none_of(layers[i].lanes.begin(), layers[i].lanes.end(),
                       [](const Lane& lane) { return lane.valid && std::isfinite(lane.cost); }))
        throw std::runtime_error("geodesic layer contains no reachable surface samples");
  }

 private:
  static constexpr size_t LaneCount = 23;
  static constexpr double Step = 4;
  struct Lane { Vec3 p; double offset = 0, cost = std::numeric_limits<double>::infinity(); bool valid = false; };
  struct Layer {
    Vec3 center, tangent, right;
    double progress, low, high;
    std::array<Lane, LaneCount> lanes{};
  };
  std::vector<Layer> layers;
  double finishDistance = 0, firstLapAt = 0, lapDistance = 0, centreLength = 0;
  size_t unsupported = 0, disconnected = 0;

  static double lerp(double a, double b, double t) { return a + t * (b - a); }
  static Vec3 mix(Vec3 a, Vec3 b, double t) { return vec(lerp(a.x,b.x,t), lerp(a.y,b.y,t), lerp(a.z,b.z,t)); }
  static double distance(Vec3 a, Vec3 b) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z); }

  static bool floor(const Scene& scene, Vec3 p, double height, Vec3& out) {
    int hit;
    const double t = scene.queryBest(vec(p.x, p.y + height, p.z), vec(0, -2 * height, 0), false, &hit);
    if (!std::isfinite(t)) return false;
    const auto& tri = scene.triangles[hit];
    if (tri.normal.y < .35 || surfaceIs(tri.roadDescriptor, u"reset") ||
        surfaceIs(tri.roadDescriptor, u"fall") || surfaceIs(tri.roadDescriptor, u"wall")) return false;
    out = vec(p.x, p.y + height * (1 - 2 * t), p.z);
    return true;
  }

  static bool barrier(const Scene& scene, Vec3 from, Vec3 to) {
    int hit;
    const double t = scene.queryBest(from, vec(to.x - from.x, to.y - from.y, to.z - from.z), true, &hit);
    return std::isfinite(t) && scene.triangles[hit].normal.y < .35;
  }

  static bool connected(const Scene& scene, Vec3 from, Vec3 to, double step) {
    const double planar = std::hypot(from.x - to.x, from.z - to.z);
    if (planar > std::max(8., step + 4) || std::abs(from.y - to.y) > planar * .8 + .8) return false;
    const auto middle = mix(from, to, .5);
    Vec3 surface;
    if (!floor(scene, middle, .85, surface)) return false;
    from.y += .38;
    to.y += .38;
    return !barrier(scene, from, to);
  }

  void appendWithPortal(const Scene& scene, const RouteSample& road, double progress) {
    if (!layers.empty()) {
      const auto previous = layers.back();
      const double length = distance(previous.center, road.point);
      if (length > 2 * Step) {
        const int count = static_cast<int>(std::ceil(length / Step));
        for (int i = 1; i < count; ++i) {
          const double t = double(i) / count;
          const auto tangent = mix(previous.tangent, road.direction, t);
          append(scene, {true, mix(previous.center, road.point, t), tangent, road.up},
                 lerp(previous.progress, progress, t));
        }
      }
    }
    append(scene, road, progress);
  }

  void append(const Scene& scene, const RouteSample& road, double progress) {
    const double planar = std::hypot(road.direction.x, road.direction.z);
    if (planar < .1) { ++unsupported; return; }
    const Vec3 tangent = vec(road.direction.x / planar, 0, road.direction.z / planar);
    const Vec3 right = vec(tangent.z, 0, -tangent.x);
    const double slope = road.up.y > .4 ?
        std::clamp(-(road.up.x * right.x + road.up.z * right.z) / road.up.y, -.75, .75) : 0;
    auto lateralPoint = [&](Vec3 base, double offset) {
      return vec(base.x + right.x * offset, base.y + slope * offset, base.z + right.z * offset);
    };
    Vec3 center;
    if (!floor(scene, road.point, 2.8, center)) {
      ++unsupported;
      return;
    }
    const double margin = std::max(.65, scene.rawHalfWidth * scene.scaleX) + .15;
    Layer layer{center, tangent, right, progress, 0, 0};
    for (int side : {-1, 1}) {
      double edge = 0;
      auto last = center;
      for (double width = 1.; width <= 23.; width += 1.) {
        Vec3 point;
        if (!floor(scene, lateralPoint(center, side * width), 1.5, point)) break;
        if (barrier(scene, vec(last.x, last.y + .55, last.z), vec(point.x, point.y + .55, point.z))) break;
        edge = width;
        last = point;
      }
      const double limit = side * std::max(0., edge - margin);
      if (side < 0) layer.low = limit;
      else layer.high = limit;
    }
    for (size_t i = 0; i < LaneCount; ++i) {
      auto& lane = layer.lanes[i];
      lane.offset = lerp(layer.low, layer.high, double(i) / (LaneCount - 1));
      lane.valid = floor(scene, lateralPoint(center, lane.offset), 1.55, lane.p);
    }
    layers.push_back(layer);
  }

  static Sample atLayer(const Layer& layer, Vec3 p) {
    const double lateral = (p.x - layer.center.x) * layer.right.x + (p.z - layer.center.z) * layer.right.z;
    const Lane *lo = nullptr, *hi = nullptr, *best = nullptr;
    for (const auto& lane : layer.lanes) {
      if (!std::isfinite(lane.cost)) continue;
      if (!best || lane.cost < best->cost) best = &lane;
      if (lane.offset <= lateral) lo = &lane;
      if (!hi && lane.offset >= lateral) hi = &lane;
    }
    if (!lo) lo = hi;
    if (!hi) hi = lo;
    const double fraction = hi->offset > lo->offset ? (lateral - lo->offset) / (hi->offset - lo->offset) : 0;
    const double excess = std::abs(lateral - std::clamp(lateral, lo->offset, hi->offset));
    // Short horizon states can be airborne at a crest. Only lateral deviation is penalized here.
    return {lerp(lo->cost, hi->cost, fraction) + excess, lateral, lateral - best->offset,
            excess, layer.tangent};
  }
};

bool miniReady(const Runtime& runtime, int tailMs) {
  if (runtime.driftLifecycleB50 <= 0) return false;
  if (runtime.physicsState == 0) return true;
  const bool nitro = runtime.physicsState == 3 || runtime.physicsState == 4 || runtime.physicsState == 10;
  return nitro && legalNitroTail(runtime) && runtime.stateRemainingMs <= tailMs &&
      (runtime.stateRemainingMs <= TickMs || runtime.driftLifecycleB50 <= .032);
}

bool canChainSmallBoost(const Vehicle& v, bool forwardHeld) {
  const auto& runtime = v.runtime;
  if (!forwardHeld || runtime.physicsState != 2 || runtime.driftLifecycleB44 <= 0 || v.state.nitro < 1) return false;
  if (runtime.driftLifecycleB44 <= .048) return true;
  if (v.state.nitro < 2 || runtime.speedSlotCount == 0) return false;
  const auto end = runtime.speedSlots + runtime.speedSlotCount;
  return std::find(runtime.speedSlots, end, -1) == end &&
      runtime.committedGauge + runtime.pendingGauge >= .98 * v.tuning.driftMaxGauge;
}

double effectiveNitros(const Vehicle& v) {
  const double maximum = v.tuning.driftMaxGauge;
  return v.state.nitro + (maximum > 0 ?
      std::clamp((v.runtime.committedGauge + v.runtime.pendingGauge) / maximum, 0., 1.) : 0);
}

enum Control : uint8_t { Left = 1, Right = 2, Shift = 4 };
constexpr int CommitTicks = 16, Horizon = 152, MaxTailTicks = MaxTailMs / TickMs;

struct PulseInterval {
  int steer = 0, start = 0, stop = 0, driftStart = 0, driftStop = 0;
  auto key() const { return std::tuple{start, stop, steer, driftStart, driftStop}; }

  uint8_t at(int tick) const {
    return (tick >= start && tick < stop ? steer : 0) |
           (tick >= driftStart && tick < driftStop ? Shift : 0);
  }

  void normalize() {
    start = std::clamp(start, 0, Horizon);
    stop = std::clamp(stop, start, Horizon);
    driftStart = std::clamp(driftStart, start, stop);
    driftStop = std::clamp(driftStop, driftStart, stop);
    if (!steer || stop == start) { *this = {}; return; }
    if (driftStop == driftStart) driftStart = driftStop = start;
  }

  void shift(int ticks) {
    start -= ticks; stop -= ticks; driftStart -= ticks; driftStop -= ticks;
    normalize();
  }
};

struct Plan {
  std::array<PulseInterval, 2> pulses{};
  int tailTicks = 8;
  uint8_t at(int tick) const { return pulses[0].at(tick) | pulses[1].at(tick); }

  void normalize() {
    for (auto& pulse : pulses) pulse.normalize();
    if (pulses[1].stop && (!pulses[0].stop || pulses[1].key() < pulses[0].key()))
      std::swap(pulses[0], pulses[1]);
    tailTicks = std::clamp(tailTicks, 1, MaxTailTicks);
  }

  Plan advance() const {
    auto next = *this;
    for (auto& pulse : next.pulses) pulse.shift(CommitTicks);
    next.normalize();
    return next;
  }

  auto key() const { return std::tuple{pulses[0].key(), pulses[1].key(), tailTicks}; }
};

void controlEdges(const Snapshot& s, uint8_t control, int tailMs, Edges& edges) {
  edges.clear();
  const auto& rt = s.env.v.runtime;
  const auto& v = s.env.v;
  const Keys held = s.fileHeld;
  Keys target = held;
  target.up = true;
  target.down = false;
  target.left = control & Left;
  target.right = control & Right;
  target.drift = control & Shift;
  target.exceed = false;
  align(edges, held, target);
  if ((rt.physicsState == 3 || rt.physicsState == 4) && rt.dualBoosterState == 8) {
    pulse(edges, UseItemOrBooster, held.boost);
    return;
  }
  if (miniReady(rt, tailMs)) {
    if (held.up) pulse(edges, Forward, true);
    return;
  }
  const bool chain = canChainSmallBoost(v, held.up);
  if (s.nitro() >= 1 && (chain || rt.physicsState == 0)) {
    if (chain) pulse(edges, Forward, true);
    if (held.boost) edges.push_back({UseItemOrBooster, false});
    pulse(edges, UseItemOrBooster, false);
  }
  if (exceedReady(v) && rt.instantGauge >= .97 * v.tuning.instAccelGaugeLength)
    pulse(edges, GaugeState, false);
}

using Features = std::array<double, 4>;
using Bucket = std::array<int, 6>;

struct Observation {
  Features features{};
  double time = 0, prior = 0;
  Bucket label{};
};

struct GateState {
  Observation sample;
  Bucket bucket;
  double outside, yaw;
};

GateState observe(const Snapshot& s, double total, const Geodesic& geo) {
  const auto& v = s.env.v;
  const auto& rt = v.runtime;
  const auto surface = geo.query(s, total);
  const double yaw = angle(surface.tangent, v.body.forward);
  const double projected = surface.tangent.x * v.body.linearVelocity.x + surface.tangent.z * v.body.linearVelocity.z;
  const double accelerationMs = nitroBurning(s) ? std::max(0., rt.stateRemainingMs) : 0;
  const double miniMs = rt.physicsState == 2 ? std::max(0., rt.driftLifecycleB44 * 1000) : 0;
  const double fuel = effectiveNitros(v);
  const double base = surface.cost * 1000 / 72;
  const double remainingBurn = std::min(base, accelerationMs + miniMs);
  const double reserve = 625 * std::min(fuel, 1.) + 365 * std::max(0., fuel - 1.);
  const double fuelCredit = reserve * std::clamp((base - remainingBurn) / 3500, 0., 1.);
  const double velocity = std::clamp(projected, 0., 105.);
  const double kineticCredit = .11 * (velocity * velocity - 73 * 73) * std::min(1., base / 900);
  const double miniWindowMs = rt.driftLifecycleB50 * 1000;
  const double bridgeCredit = miniWindowMs > 0 && rt.physicsState != 2 && accelerationMs <= miniWindowMs + MaxTailMs
      ? 190 * std::clamp(1 - accelerationMs / (miniWindowMs + MaxTailMs), .4, 1.) * std::min(1., base / 500) : 0;
  const double prior = std::max(.35 * base, base - .29 * remainingBurn - fuelCredit - kineticCredit - bridgeCredit);
  const double time = s.finished() ? s.crossedAt : s.tick * TickMs;
  const Bucket label{static_cast<int>(std::floor(fuel * 4)), static_cast<int>(std::floor(surface.offset / 1.5)),
                     rt.activeDrift, static_cast<int>(std::floor(projected / 6)), rt.physicsState == 10,
                     static_cast<int>(std::floor(yaw / .12))};
  const double slipLoss = std::abs(v.state.lateralSpeed);
  return {{{fuel, projected, accelerationMs + miniMs, slipLoss}, time, s.finished() ? 0 : prior, label},
          label, surface.outside, yaw};
}

using Predictors = std::array<double, std::tuple_size<Features>::value + 1>;
using Matrix = std::array<Predictors, std::tuple_size<Predictors>::value>;

constexpr double EliteWindowMs = 2500;
constexpr double CleanWindowMetres = 80;
constexpr size_t MaxEliteCount = 256;
constexpr double ResidualLimitMs = 250;
constexpr double UncertaintyMs = 12;

struct Experience {
  Observation state;
  double finish;
  uint64_t prefix = 0;
  unsigned round = 0;
};

bool localClean(double at, double nextImpact) {
  return nextImpact > at + CleanWindowMetres;
}

void selectElite(std::vector<Experience>& samples, double best) {
  // A slow finish can bootstrap an otherwise uncovered gate. Do not fill buckets
  // with slow labels once a finish in the elite window has reached that gate.
  const double cutoff = best + EliteWindowMs;
  const bool hasFreshElite = std::any_of(samples.begin(), samples.end(), [=](const auto& row) {
    return row.round != 0 && row.finish <= cutoff;
  });
  if (hasFreshElite)
    samples.erase(std::remove_if(samples.begin(), samples.end(), [=](const auto& row) {
      return row.round == 0 && row.finish > cutoff;
    }), samples.end());
  const auto first = samples.begin();
  std::stable_sort(first, samples.end(), [](const auto& a, const auto& b) {
    return std::tuple{a.state.label, a.finish - a.state.time} <
           std::tuple{b.state.label, b.finish - b.state.time};
  });
  samples.erase(std::unique(first, samples.end(), [](const auto& a, const auto& b) {
    return a.state.label == b.state.label;
  }), samples.end());
  std::stable_sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return a.finish < b.finish; });
  const auto afterFloor = samples.begin() + std::min<size_t>(samples.size(), 1);
  samples.erase(std::remove_if(afterFloor, samples.end(), [=](const auto& row) {
    return row.finish > cutoff;
  }), samples.end());
  if (samples.size() > MaxEliteCount) samples.resize(MaxEliteCount);
}

class Ridge {
 public:
  std::vector<Experience> samples;

  double estimate(const Observation& s) const {
    return trained ? boundedEstimate(s.prior, standardize(s.features)) : s.prior;
  }

  double predict(const Observation& s) const {
    if (!trained) return s.prior;
    const auto x = standardize(s.features);
    return boundedEstimate(s.prior, x) + UncertaintyMs * uncertainty(x);
  }

  void fit() {
    trained = !samples.empty();
    if (!trained) return;
    double best = samples.front().finish;
    for (const auto& row : samples) best = std::min(best, row.finish);
    std::vector<double> importance;
    importance.reserve(samples.size());
    double mass = 0;
    mean = {};
    scale = {};
    for (const auto& row : samples) {
      const double w = std::exp(-(row.finish - best) / 1000);
      importance.push_back(w);
      mass += w;
      for (size_t i = 0; i < mean.size(); ++i) mean[i] += w * row.state.features[i];
    }
    for (auto& value : mean) value /= mass;
    for (size_t n = 0; n < samples.size(); ++n)
      for (size_t i = 0; i < mean.size(); ++i) {
        const double d = samples[n].state.features[i] - mean[i];
        scale[i] += importance[n] * d * d;
      }
    constexpr Features MinScale{.65, 10, 650, 8};
    for (size_t i = 0; i < mean.size(); ++i) scale[i] = std::max(MinScale[i], std::sqrt(scale[i] / mass));

    // Many finishers share a prefix. Cap their total weight so repeats cannot erase uncertainty.
    const double normalize = std::min(1., 64 / mass);
    std::vector<Predictors> design;
    std::vector<double> targets;
    for (const auto& row : samples) {
      design.push_back(standardize(row.state.features));
      targets.push_back(row.finish - row.state.time - row.state.prior);
    }
    // Start at the unconditional lower expectile so a large common pace correction
    // does not put every sample on the same side on the first IRLS step.
    weights = {};
    weights[0] = *std::min_element(targets.begin(), targets.end());
    Matrix lower{};
    Predictors rhs{};
    for (int iteration = 0; iteration < 5; ++iteration) {
      lower = {};
      rhs = {};
      for (size_t n = 0; n < design.size(); ++n) {
        const auto& x = design[n];
        const double e = targets[n] - dot(x, weights);
        const double w = normalize * importance[n] * (e < 0 ? .90 : .10);
        for (size_t i = 0; i < x.size(); ++i) {
          const double weighted = w * x[i];
          rhs[i] += weighted * targets[n];
          for (size_t j = 0; j <= i; ++j) lower[i][j] += weighted * x[j];
        }
      }
      // A separately calibrated intercept is common to all candidates at a gate.
      for (size_t i = 0; i < rhs.size(); ++i) {
        lower[i][i] += i == 0 ? .000001 : 8;
        for (size_t j = 0; j <= i; ++j) {
          double value = lower[i][j];
          for (size_t k = 0; k < j; ++k) value -= lower[i][k] * lower[j][k];
          lower[i][j] = i == j ? std::sqrt(value) : value / lower[j][j];
        }
      }
      weights = solve(lower, rhs);
    }
    for (size_t i = 0; i < rhs.size(); ++i) {
      Predictors unit{};
      unit[i] = 1;
      inverse[i] = solve(lower, unit);
    }
  }

  double squaredError(const Experience& row) const {
    const double error = estimate(row.state) - (row.finish - row.state.time);
    return error * error;
  }

 private:
  bool trained = false;
  Features mean{};
  Features scale{};
  Predictors weights{};
  Matrix inverse{};

  Predictors standardize(const Features& features) const {
    Predictors x{1};
    for (size_t i = 0; i < features.size(); ++i) x[i + 1] = (features[i] - mean[i]) / scale[i];
    return x;
  }

  static double dot(const Predictors& a, const Predictors& b) {
    double result = 0;
    for (size_t i = 0; i < a.size(); ++i) result += a[i] * b[i];
    return result;
  }

  double boundedEstimate(double prior, const Predictors& x) const {
    const double residual = dot(x, weights) - weights[0];
    return std::max(0., prior + weights[0] + std::clamp(residual, -ResidualLimitMs, ResidualLimitMs));
  }

  double uncertainty(const Predictors& x) const {
    double variance = 0;
    for (size_t i = 0; i < x.size(); ++i) {
      double row = 0;
      for (size_t j = 0; j < x.size(); ++j) row += inverse[i][j] * x[j];
      variance += x[i] * row;
    }
    return std::sqrt(std::max(0., variance));
  }

  static Predictors solve(const Matrix& lower, Predictors rhs) {
    for (size_t i = 0; i < rhs.size(); ++i) {
      for (size_t j = 0; j < i; ++j) rhs[i] -= lower[i][j] * rhs[j];
      rhs[i] /= lower[i][i];
    }
    for (size_t i = rhs.size(); i-- > 0;) {
      for (size_t j = i + 1; j < rhs.size(); ++j) rhs[i] -= lower[j][i] * rhs[j];
      rhs[i] /= lower[i][i];
    }
    return rhs;
  }
};

void testRidge() {
  Ridge model;
  const Observation baseline{{}, 20, 2000};
  if (model.predict(baseline) != 2000) throw std::runtime_error("empty model changed the prior");
  // Equal finish times isolate expectile weighting from the finish-time elite weight.
  auto slower = baseline;
  slower.time = -80;
  for (int i = 0; i < 10; ++i) {
    model.samples.push_back({baseline, 2020});
    model.samples.push_back({slower, 2020});
  }
  model.fit();
  if (std::abs(model.estimate(baseline) - 2010) > .01)
    throw std::runtime_error("expectile did not fit the analytic lower envelope");
  auto outside = baseline;
  outside.features[0] = 100;
  if (model.predict(outside) - model.estimate(outside) < model.predict(baseline) - model.estimate(baseline) + 100)
    throw std::runtime_error("out-of-support fuel escaped LCB");
  std::vector<Experience> rows{{baseline, 2200, 1}, {slower, 2220, 2}, {baseline, 2100, 3}};
  selectElite(rows, 2100);
  if (rows.size() != 1 || rows.front().prefix != 3) throw std::runtime_error("dominated labels survived");
  if (!localClean(0, 81) || localClean(1, 81)) throw std::runtime_error("local impact window failed");
  auto later = baseline;
  later.time += 200;
  rows = {{baseline, 2100, 1}, {later, 2110, 2}};
  selectElite(rows, 2100);
  if (rows.size() != 1 || rows.front().prefix != 2) throw std::runtime_error("dominance used absolute finish time");
  later.label[0] = 2;
  rows = {{baseline, 2100, 1}, {later, 5200, 2}};
  selectElite(rows, 2100);
  if (rows.size() != 1 || rows.front().prefix != 1) throw std::runtime_error("slow finish polluted an elite gate");
}

void testControls() {
  Plan intervals;
  intervals.pulses = {PulseInterval{Left, 0, 28, 6, 28}, PulseInterval{Right, 19, 32, 19, 25}};
  intervals.tailTicks = 50;
  intervals.normalize();
  if (Horizon != 152 || intervals.at(5) != Left || intervals.at(6) != (Left | Shift) ||
      intervals.at(19) != (Left | Right | Shift) || intervals.at(27) != (Left | Right | Shift) ||
      intervals.at(28) != Right || intervals.at(32) || intervals.tailTicks * TickMs != MaxTailMs)
    throw std::runtime_error("pulse intervals leaked or lost a chord edge");
  const auto shifted = intervals.advance();
  for (int i = 0; i < Horizon; ++i)
    if (shifted.at(i) != intervals.at(i + CommitTicks))
      throw std::runtime_error("pulse edges changed when advancing the horizon");
  Snapshot s;
  auto& v = s.env.v;
  auto& rt = v.runtime;
  s.fileHeld.up = true;
  s.fileHeld.right = true;
  s.fileHeld.drift = true;
  Edges edges;
  rt.physicsState = 10;
  rt.stateRemainingMs = 17;
  rt.driftLifecycleB50 = .1;
  controlEdges(s, Left | Right | Shift, MaxTailMs, edges);
  if (edges.size() != 1 || edges.front().action != SteerLeft || !edges.front().down)
    throw std::runtime_error("chord failed to preserve live nitro and held drift");
  rt.stateRemainingMs = 16;
  controlEdges(s, 0, TickMs, edges);
  if (edges.size() != 4 || edges[2].action != Forward || edges[2].down || !edges[3].down)
    throw std::runtime_error("mini boost did not trigger at the valid deadline");
  rt.stateRemainingMs = 144;
  rt.driftLifecycleB50 = .024;
  controlEdges(s, Right | Shift, 128, edges);
  if (!edges.empty()) throw std::runtime_error("tail cut used more time than the sampled budget");
  controlEdges(s, Right | Shift, 144, edges);
  if (edges.size() != 2 || edges[0].action != Forward || edges[0].down || !edges[1].down)
    throw std::runtime_error("an expiring mini window did not cut a valid nitro tail");
  rt.stateRemainingMs = MaxTailMs + 1;
  controlEdges(s, Right | Shift, MaxTailMs, edges);
  if (!edges.empty()) throw std::runtime_error("tail cut exceeded the hard cap");
  rt.physicsState = 3;
  rt.dualBoosterState = 8;
  rt.stateRemainingMs = 900;
  controlEdges(s, Right | Shift, MaxTailMs, edges);
  if (edges.size() != 2 || edges[0].action != UseItemOrBooster || !edges[0].down || edges[1].down)
    throw std::runtime_error("armed second-stage did not emit an ordered tap");
  rt.physicsState = 2;
  rt.driftLifecycleB44 = .45;
  v.state.nitro = 1;
  v.tuning.driftMaxGauge = 1000;
  rt.committedGauge = 200;
  rt.pendingGauge = 500;
  if (std::abs(effectiveNitros(v) - 1.7) > 1e-7) throw std::runtime_error("pending drift charge was not valued");
  controlEdges(s, Right | Shift, MaxTailMs, edges);
  if (!edges.empty()) throw std::runtime_error("active mini boost released its slot prematurely");
  rt.driftLifecycleB44 = .048;
  controlEdges(s, Right | Shift, MaxTailMs, edges);
  if (edges.size() != 4 || edges[0].action != Forward || edges[2].action != UseItemOrBooster)
    throw std::runtime_error("mini boost did not chain at the deadline");
}

struct History {
  std::shared_ptr<const History> prefix;
  Timeline edges;
  Observation atGate;
  int gate;
  double firstImpact = std::numeric_limits<double>::infinity();
  uint64_t stateHash = 0;
};

struct Branch {
  Snapshot state;
  std::shared_ptr<const History> history;
  Branch(Snapshot snapshot, std::shared_ptr<const History> node)
      : state(std::move(snapshot)), history(std::move(node)) {}
  Plan plan{};
  Timeline pending;
  double firstImpact = std::numeric_limits<double>::infinity();
};

Timeline unwind(const Branch& branch) {
  std::vector<const History*> spans;
  for (auto part = branch.history.get(); part; part = part->prefix.get()) spans.push_back(part);
  Timeline edges;
  edges.reserve(branch.state.tick);
  for (auto it = spans.rbegin(); it != spans.rend(); ++it)
    edges.insert(edges.end(), (*it)->edges.begin(), (*it)->edges.end());
  return edges;
}

bool forwardTap(const Edges& row) {
  bool released = false;
  for (auto edge : row) {
    if (edge.action != Forward) continue;
    if (edge.down && released) return true;
    released |= !edge.down;
  }
  return false;
}

struct Telemetry {
  std::vector<double> laps;
  int gained = 0, nitro = 0, exceed = 0, driftTaps = 0, dualTaps = 0, nitroTicks = 0, driftTicks = 0;
  int bothDirections = 0, activeDriftTicks = 0, ordinarySteerTicks = 0, cww = 0, dualSpeedLocks = 0;
  int dualActivations = 0, launchExceed = 0;
  int mostRecentMini = -100, postLaunchCoastTicks = 0, tailMiniTaps = 0;
  std::map<int, int> physicsTicks;
  double minimumCornerKmh = std::numeric_limits<double>::infinity();

  void observePhysics(const Snapshot& state, const SearchTickProbe& probe) {
    const auto& runtime = state.env.v.runtime;
    bothDirections += state.fileHeld.left && state.fileHeld.right;
    activeDriftTicks += runtime.activeDrift;
    ordinarySteerTicks += probe.ordinarySteering;
    ++physicsTicks[static_cast<int>(runtime.physicsState)];
    postLaunchCoastTicks += state.tick >= 120 && runtime.physicsState == 0;
    for (int i = 0; i < probe.boostCount; ++i) {
      if (probe.boostEvents[i] == SearchBoostEvent::Mini) mostRecentMini = state.tick;
      else if (state.tick - mostRecentMini <= 3) {
        ++cww;
        mostRecentMini = -100;
      }
    }
  }
};

struct Line {
  Timeline edges;
  std::vector<Branch> gates;
  std::vector<double> progress, pathMetres;
  std::vector<uint8_t> heldControls;
  std::vector<Vec3> phasePositions;
  Telemetry telemetry;

  const Snapshot& end() const { return gates.back().state; }

  double distanceAtFinish() const {
    const double previous = pathMetres[pathMetres.size() - 2];
    const double fraction = (end().crossedAt - end().finish().ms) / TickMs;
    return previous + std::clamp(fraction, 0., 1.) * (pathMetres.back() - previous);
  }

  std::pair<double, double> atProgress(double metres) const {
    const auto at = std::lower_bound(progress.begin(), progress.end(), metres);
    if (at == progress.begin()) return {0, 0};
    const int tick = static_cast<int>(at - progress.begin());
    const bool terminal = at + 1 == progress.end();
    const double fraction = (metres - at[-1]) / (*at - at[-1]);
    const double previousMs = (tick - 1) * TickMs;
    const double previousMetres = pathMetres[tick - 1];
    return {previousMs + fraction * (terminal ? end().crossedAt - previousMs : TickMs),
            previousMetres + fraction * ((terminal ? distanceAtFinish() : pathMetres[tick]) - previousMetres)};
  }
};

struct ArchiveEntry {
  Timeline edges;
  Finish finish;
  uint64_t line, input;
};

class Search {
 public:
  Search(const Scene& scene, int count, double seconds, std::filesystem::path output, bool diverse, uint32_t rngSeed)
      : main(scene), workers(scene, count), output(std::move(output)), diverse(diverse), start(Clock::now()),
        deadline(start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds))),
        rngSeed(rngSeed) {}

  void run(const std::optional<Timeline>& seed, bool telemetryOnly = false) {
    std::cout << std::setprecision(17);
    auto initial = main.start();
    total = remaining(initial.env);
    if (!(total > 0) || !std::isfinite(total)) throw std::runtime_error("scene has no finite finish distance");
    layout.build(main.scene, total);
    if (!telemetryOnly) {
      geo.build(initial, total);
    }
    lastGate = layout.last();
    values.resize(lastGate + 1);
    visits.resize(lastGate + 1);
    const Branch origin{initial, std::make_shared<History>(History{nullptr, {}, observe(initial, total, geo).sample, 0,
                                                                  NoImpact, initial.trace})};

    if (seed) {
      best = replay(*seed, origin);
      if (!best.end().finished() || !best.end().valid())
        throw std::runtime_error("the explicit seed did not finish with zero rescues");
      if (best.edges.size() != seed->size())
        throw std::runtime_error("the explicit seed contains frames after the finish");
      checkFinish(best.end());
      seedInput = inputKey(best.edges);
      telemetry("baseline", best);
      if (telemetryOnly) return;
      std::vector<ErrorSum> fresh(values.size());
      collect(best.gates.back(), fresh, 0);
      for (int gate = 0; gate < lastGate; ++gate) values[gate].fit();
      publish(best.edges, "BEST", best.end().finish(), "seed 0 0 0 0");
    }

    bool fork = seed.has_value();
    for (unsigned round = 0; Clock::now() < deadline; ++round) {
      const int from = fork && !best.edges.empty() && lastGate >= 4 ? forkGate() : 0;
      auto root = from ? best.gates[from] : origin;
      const auto& rootState = root.state;
      const uint64_t before = evaluatedFinishes;
      const unsigned width = 10;
      std::cout << "ROUND_BEGIN {\"round\":" << round + 1 << ",\"mode\":\"" << (from ? "fork" : "global")
                << "\",\"startGate\":" << from << ",\"startTick\":" << rootState.tick << ",\"gates\":" << lastGate
                << ",\"beamWidth\":" << width << ",\"horizonTicks\":" << Horizon << ",\"pulseParameters\":11}" << std::endl;
      auto result = forward(root, width, round, from != 0);
      const auto fastest = result.finishers.empty() ? std::nullopt :
          std::optional<Finish>(result.finishers.front().state.finish());
      for (const auto& finisher : result.finishers)
        accept(finisher, origin, root, from ? "fork" : "global");
      evaluatedFinishes += result.finishers.size();
      std::vector<ErrorSum> fresh(values.size());
      for (const auto& finisher : result.finishers) collect(finisher, fresh, round + 1);
      fitAndReport(round + 1, result.gate, evaluatedFinishes - before, fastest, fresh);
      if (before == 0 && fastest) {
        if (!seed || fastest->continuous == best.end().crossedAt) telemetry("firstRound", best);
        else telemetry("firstRound", replay(unwind(result.finishers.front()), origin));
      }
      fork = seed.has_value() || !fork;
    }
    if (best.edges.empty()) throw std::runtime_error("forward search found no rescue-free finish within the budget");
    if (diverse) publishArchive();
    report("final", best.end().progressMetres, true);
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    std::cout << R"(SEARCH_USAGE {"simulatedTicks":)" << workers.ticks() << R"(,"elapsedSeconds":)" << elapsed;
    workers.writeUsage(std::cout, elapsed, cpuStart);
    std::cout << '}' << std::endl;
    telemetry("optimized", best);
    const auto finish = best.end().finish();
    std::cout << "FINAL " << finish.ms << ' ' << best.edges.size() << ' ' << finish.continuous << std::endl;
  }

 private:
  Simulator main;
  Workers workers;
  std::filesystem::path output;
  bool diverse;
  Clock::time_point start, deadline, lastReport = start;
  const std::optional<double> cpuStart = processCpuSeconds();
  const uint32_t rngSeed;
  uint64_t lastTicks = 0, candidates = 0, throughGate = 0, evaluatedFinishes = 0, seedInput = 0;
  int lookaheadDecisions = 0, hotCandidates = 0;
  unsigned serial = 0;
  int lastGate = 0;
  double total = 0;
  GateLayout layout;
  Geodesic geo;
  Line best;
  std::vector<Ridge> values;
  std::vector<unsigned> visits;
  std::vector<ArchiveEntry> archive;

  static constexpr double NoImpact = std::numeric_limits<double>::infinity();

  static void checkFinish(const Snapshot& s) {
    if (!std::isfinite(s.crossedAt) || s.crossedAt < s.finish().ms || s.crossedAt > s.finish().ms + TickMs)
      throw std::runtime_error("replay finished without a measurable finish-line crossing");
  }

  bool reached(const Snapshot& s, int gate) const {
    return gate == lastGate ? s.finished() : s.progressMetres >= layout.at(gate);
  }

  static uint64_t inputKey(const Timeline& edges) {
    uint64_t hash = 14695981039346656037ull;
    for (const auto& row : edges) {
      hash = (hash ^ row.size()) * 1099511628211ull;
      for (auto edge : row) hash = (hash ^ (edge.action * 2 + edge.down)) * 1099511628211ull;
    }
    return hash;
  }

  Line replay(const Timeline& edges, const Branch& origin) {
    auto s = origin.state;
    s.bind(main.scene);
    Line line;
    line.gates.push_back(origin);
    line.progress.push_back(0);
    line.pathMetres.push_back(0);
    Timeline span;
    double firstImpact = NoImpact;
    for (const auto& row : edges) {
      if (!s.valid() || s.finished()) break;
      const auto before = s.env.v.runtime;
      const auto nitro = s.nitro(), lap = s.env.track.route.lap;
      const int hardBefore = s.hardWalls;
      const Vec3 position = s.env.v.body.position;
      SearchTickProbe probe;
      struct ProbeScope {
        explicit ProbeScope(SearchTickProbe& probe) { searchTickProbe = &probe; }
        ~ProbeScope() { searchTickProbe = nullptr; }
      };
      {
        const ProbeScope trace(probe);
        main.step(s, row, total);
      }
      const auto& at = s.env.v.body.position;
      line.pathMetres.push_back(line.pathMetres.back() + std::hypot(at.x - position.x, at.y - position.y, at.z - position.z));
      if (s.hardWalls > hardBefore) firstImpact = std::min(firstImpact, s.progressMetres);
      const auto& after = s.env.v.runtime;
      const int released = static_cast<int>(after.resultBoosterCount - before.resultBoosterCount);
      auto& stats = line.telemetry;
      stats.observePhysics(s, probe);
      stats.dualSpeedLocks += after.dualActiveSpeedLocked && !before.dualActiveSpeedLocked;
      stats.gained += std::max(0, released + static_cast<int>(s.nitro() - nitro));
      stats.nitro += released;
      const bool exceed = after.instantAccelerationActive && !before.instantAccelerationActive;
      stats.exceed += exceed;
      stats.launchExceed += exceed && s.tick <= 10;
      stats.dualActivations += after.physicsState == 10 && before.physicsState != 10;
      const bool forwardMini = forwardTap(row) && before.driftLifecycleB50 > 0;
      stats.driftTaps += forwardMini && after.driftLifecycleB50 == 0;
      const bool miniTap = forwardMini && after.physicsState == 2;
      stats.tailMiniTaps += miniTap && before.stateRemainingMs > TickMs &&
          (before.physicsState == 3 || before.physicsState == 4 || before.physicsState == 10);
      stats.dualTaps += before.dualBoosterState == 8 && (after.dualBoosterState == 6 || after.physicsState == 10);
      stats.nitroTicks += nitroBurning(s);
      stats.driftTicks += s.env.v.state.drifting;
      // Exclude the standing start from the rolling corner-speed minimum.
      if (s.progressMetres >= 32 && layout.corner(s.progressMetres))
        stats.minimumCornerKmh = std::min(stats.minimumCornerKmh, s.speed());
      if (s.env.track.route.lap > lap && lap >= 1) stats.laps.push_back(s.crossedAt);
      line.edges.push_back(row);
      line.phasePositions.push_back(position);
      line.heldControls.push_back((s.fileHeld.left ? Left : 0) | (s.fileHeld.right ? Right : 0) |
                                  (s.fileHeld.drift ? Shift : 0));
      line.progress.push_back(s.progressMetres);
      span.push_back(row);
      for (int gate = static_cast<int>(line.gates.size()); gate <= lastGate && reached(s, gate); ++gate) {
        auto node = std::make_shared<History>(History{line.gates.back().history, std::move(span),
                                                       observe(s, total, geo).sample, gate, firstImpact, s.trace});
        line.gates.push_back({s, std::move(node)});
        span.clear();
        firstImpact = NoImpact;
      }
    }
    // An incomplete seed may stop between two gates. Leave its exact terminal state available to validation.
    if (!s.finished()) line.gates.push_back({std::move(s), {}});
    return line;
  }

  struct ErrorSum {
    size_t allCount = 0, eliteCount = 0;
    double allSquared = 0, eliteSquared = 0;
  };

  void collect(const Branch& finisher, std::vector<ErrorSum>& fresh, unsigned round) {
    const double time = finisher.state.crossedAt;
    double nextImpact = NoImpact;
    for (auto node = finisher.history.get(); node; node = node->prefix.get()) {
      auto& model = values[node->gate];
      auto& stats = fresh[node->gate];
      const Experience row{node->atGate, time, node->stateHash, round};
      stats.allSquared += model.squaredError(row);
      ++stats.allCount;
      if (localClean(layout.at(node->gate), nextImpact)) model.samples.push_back(row);
      nextImpact = std::min(nextImpact, node->firstImpact);
    }
  }

  static void printRmse(double squared, size_t count) {
    if (count) std::cout << std::sqrt(squared / count);
    else std::cout << "null";
  }

  void fitAndReport(unsigned round, int reachedGate, uint64_t finishes, const std::optional<Finish>& fastest,
                    std::vector<ErrorSum>& fresh) {
    ErrorSum combined;
    double squared = 0;
    size_t n = 0;
    int covered = 0;
    std::cout << "ROUND_END {\"round\":" << round << ",\"reachedGate\":" << reachedGate
              << ",\"finishes\":" << finishes << ",\"lookaheadDecisions\":" << lookaheadDecisions
              << ",\"hotCandidates\":" << hotCandidates
              << ",\"fastestContinuousMs\":";
    if (fastest) std::cout << fastest->continuous;
    else std::cout << "null";
    std::cout << ",\"gates\":[";
    for (int i = 0; i <= lastGate; ++i) {
      auto& model = values[i];
      auto& samples = model.samples;
      auto& stats = fresh[i];
      if (finishes) {
        selectElite(samples, best.end().crossedAt);
        for (const auto& row : samples)
          if (row.round == round) {
            stats.eliteSquared += model.squaredError(row);
            ++stats.eliteCount;
          }
        if (i != lastGate) model.fit();
      }
      covered += !samples.empty();
      double gateSquared = 0;
      for (const auto& row : samples) gateSquared += model.squaredError(row);
      squared += gateSquared;
      n += samples.size();
      combined.allSquared += stats.allSquared;
      combined.allCount += stats.allCount;
      combined.eliteSquared += stats.eliteSquared;
      combined.eliteCount += stats.eliteCount;
      if (i) std::cout << ',';
      std::cout << "{\"gate\":" << i << ",\"progressMetres\":" << layout.at(i)
                << ",\"samples\":" << samples.size() << ",\"newEliteSamples\":" << stats.eliteCount << ",\"rmseMs\":";
      printRmse(gateSquared, samples.size());
      std::cout << ",\"newSamplesPreFitRmseMs\":";
      printRmse(stats.allSquared, stats.allCount);
      std::cout << ",\"newElitePreFitRmseMs\":";
      printRmse(stats.eliteSquared, stats.eliteCount);
      std::cout << '}';
    }
    std::cout << "],\"rmseMs\":";
    printRmse(squared, n);
    std::cout << ",\"newSamplesPreFitRmseMs\":";
    printRmse(combined.allSquared, combined.allCount);
    std::cout << ",\"newElitePreFitRmseMs\":";
    printRmse(combined.eliteSquared, combined.eliteCount);
    std::cout << ",\"eliteSamples\":" << n << ",\"newEliteSamples\":" << combined.eliteCount
              << ",\"coveredGates\":" << covered << ",\"totalGates\":" << lastGate + 1 << '}' << std::endl;
  }

  int forkGate() {
    int chosen = 1, lossGate = 1;
    double highest = -std::numeric_limits<double>::infinity(), largest = 0;
    // Measure pace loss over four gates after accounting for the actual 3D geometry.
    // Keep the fork three gates upstream so new pulses can prepare the entry.
    for (int gate = 8; gate <= lastGate - 9; ++gate) {
      const int root = gate - 7;
      const auto& begin = best.gates[gate - 4].history->atGate;
      const auto& end = best.gates[gate].history->atGate;
      const auto& beginState = best.gates[gate - 4].state;
      const auto& endState = best.gates[gate].state;
      const double distance = std::max(0., geo.query(beginState, total).cost - geo.query(endState, total).cost);
      const double loss = end.time - begin.time - distance * 1000 / 82;
      const double score = loss - 220 * visits[root];
      if (score > highest) {
        highest = score;
        largest = loss;
        chosen = root;
        lossGate = gate;
      }
    }
    for (int gate = std::max(1, chosen - 6); gate <= std::min(lastGate - 1, chosen + 6); ++gate) ++visits[gate];
    std::cout << "FORK {\"lossGate\":" << lossGate << ",\"lossMs\":" << largest << '}' << std::endl;
    return chosen;
  }

  struct Candidate {
    Plan plan;
    size_t parent;
    double score = std::numeric_limits<double>::infinity();
    double prefixProgress = 0;
    uint64_t prefix = 0;
    Bucket bucket{};
    bool committed = false;
  };

  struct RoundResult {
    int gate;
    std::vector<Branch> finishers;
  };

  static constexpr int Iterations = 3;
  static constexpr int EliteCount = 5;

  static PulseInterval pulseAt(int steer, int start, int duration, int driftDelay = 0, int driftDuration = 0) {
    PulseInterval pulse{steer, start, start + duration, start + driftDelay, start + driftDelay + driftDuration};
    pulse.normalize();
    return pulse;
  }

  static Plan wave(int index) {
    Plan plan;
    if (!index) return plan;
    const int style = (index - 1) % 8;
    const int side = style % 2 ? Left : Right;
    const int block = (index - 1) / 8;
    const int start = block % 4 * 12;
    const int duration = 9 + block % 6 * 6;
    plan.pulses[0] = pulseAt(side, start, duration, 0, style >= 2 ? 8 + block % 4 * 4 : 0);
    if (style >= 4) {
      const bool chord = style < 6;
      plan.pulses[1] = pulseAt(chord ? Left | Right : side ^ (Left | Right),
          chord ? start + duration / 2 : start + duration + 12, 8 + block % 4 * 6,
          0, chord ? 12 : 0);
    }
    plan.tailTicks = 4 + block % 11;
    plan.normalize();
    return plan;
  }

  static int randomInt(std::mt19937& rng, int lo, int hi) {
    return std::uniform_int_distribution<int>(lo, hi)(rng);
  }

  static PulseInterval randomPulse(std::mt19937& rng, int anchor, bool wide) {
    const int side = randomInt(rng, 1, 7) == 1 ? Left | Right : randomInt(rng, 1, 2);
    const int start = std::clamp(anchor + randomInt(rng, -14, wide ? 64 : 28), 0, Horizon - 3);
    const int duration = randomInt(rng, 3, wide ? 56 : 29);
    const int drift = randomInt(rng, 0, 2) ? randomInt(rng, 6, 24) : 0;
    return pulseAt(side, start, duration, randomInt(rng, 0, 6), drift);
  }

  static Plan mutate(Plan plan, std::mt19937& rng, int scale, bool wide) {
    const int index = randomInt(rng, 0, 1);
    auto& pulse = plan.pulses[index];
    const auto& other = plan.pulses[1 - index];
    const int action = randomInt(rng, 0, wide ? 10 : 9);
    const int delta = randomInt(rng, -scale, scale);
    if (!pulse.stop || action == 10) {
      const int anchor = other.stop ? (randomInt(rng, 0, 2) ? other.stop : other.start - 16) : 0;
      pulse = randomPulse(rng, anchor, wide);
    } else {
      switch (action) {
        case 0: pulse.start += delta; break;
        case 1: pulse.stop += delta; break;
        case 2:
          pulse.start += delta; pulse.stop += delta;
          pulse.driftStart += delta; pulse.driftStop += delta;
          break;
        case 3: pulse.driftStart += delta; break;
        case 4: pulse.driftStop += delta; break;
        case 5: {
          const bool drifting = pulse.driftStop > pulse.driftStart;
          pulse.driftStart = pulse.start;
          pulse.driftStop = drifting ? pulse.start : pulse.start + randomInt(rng, 6, 20);
          break;
        }
        case 6:
          pulse.steer = randomInt(rng, 1, 3);
          break;
        case 7:
          if (wide && randomInt(rng, 0, 2) == 0) pulse = {};
          else pulse.stop += delta;
          break;
        case 8:
          plan.tailTicks += delta;
          break;
        case 9:
          pulse.driftStop += delta;
          pulse.stop += delta;
          break;
      }
    }
    plan.normalize();
    return plan;
  }

  static Plan bridgeSample(Plan plan, const Snapshot& state, int variant) {
    const auto& runtime = state.env.v.runtime;
    const int burn = static_cast<int>(std::ceil(runtime.stateRemainingMs / TickMs));
    const int drift = 8 + (variant / 2 % 4) * 3;
    const int start = std::clamp(burn - drift - (5 + variant / 2 % 4 * 6), 0, Horizon - drift);
    const int side = variant % 2 ? Left : Right;
    // Preserve the earlier turn when adding a short pulse near the end of the burn.
    const auto& earlier = plan.pulses[0];
    const auto slot = !earlier.stop || start + drift < earlier.start ? 0 : 1;
    plan.pulses[slot] = pulseAt(side, start, drift, 0, drift);
    plan.tailTicks = std::max(plan.tailTicks, 9 + variant % 6);
    plan.normalize();
    return plan;
  }

  static Plan polish(Plan plan, int index) {
    auto& pulse = plan.pulses[index / 8 % 2];
    const int delta = index % 2 ? 1 : -1;
    switch (index / 2 % 4) {
      case 0: pulse.start += delta; break;
      case 1: pulse.stop += delta; break;
      case 2: pulse.driftStart += delta; break;
      case 3: pulse.driftStop += delta; break;
    }
    plan.normalize();
    return plan;
  }

  static Plan refit(const std::vector<Candidate>& elite) {
    auto plan = elite.front().plan;
    for (size_t i = 0; i < plan.pulses.size(); ++i) {
      auto& pulse = plan.pulses[i];
      if (!pulse.stop) continue;
      int n = 0, start = 0, stop = 0, driftStart = 0, driftStop = 0;
      for (const auto& candidate : elite) {
        const auto& p = candidate.plan.pulses[i];
        if (p.steer != pulse.steer || std::abs(p.start - pulse.start) > 24 ||
            (p.driftStart == p.driftStop) != (pulse.driftStart == pulse.driftStop)) continue;
        ++n;
        start += p.start; stop += p.stop; driftStart += p.driftStart; driftStop += p.driftStop;
      }
      pulse.start = (start + n / 2) / n;
      pulse.stop = (stop + n / 2) / n;
      pulse.driftStart = (driftStart + n / 2) / n;
      pulse.driftStop = (driftStop + n / 2) / n;
    }
    const int totalTail = std::accumulate(elite.begin(), elite.end(), 0,
        [](int n, const Candidate& c) { return n + c.plan.tailTicks; });
    plan.tailTicks = (totalTail + elite.size() / 2) / elite.size();
    plan.normalize();
    return plan;
  }

  std::array<Plan, 2> hotPlans(const Snapshot& state) const {
    std::array<Plan, 2> plans{};
    if (best.heldControls.empty()) return plans;
    const double progress = total - remaining(state.env);
    const int lower = static_cast<int>(std::lower_bound(best.progress.begin(), best.progress.end(),
                                                        progress - .6) - best.progress.begin());
    const int upper = static_cast<int>(std::upper_bound(best.progress.begin(), best.progress.end(),
                                                        progress + .6) - best.progress.begin());
    int phase = std::clamp(lower, 0, static_cast<int>(best.phasePositions.size()) - 1);
    const auto at = state.env.v.body.position;
    double nearest = std::numeric_limits<double>::infinity();
    for (int tick = std::max(0, lower - 9);
         tick < std::min(upper + 9, static_cast<int>(best.phasePositions.size())); ++tick) {
      const auto p = best.phasePositions[tick];
      const double dx = at.x - p.x, dy = at.y - p.y, dz = at.z - p.z;
      const double distance = dx * dx + dy * dy + dz * dz;
      if (distance < nearest) { nearest = distance; phase = tick; }
    }
    for (size_t variant = 0; variant < plans.size(); ++variant) {
      const int offset = std::clamp(phase + (variant != 0 ? 4 : 0), 0, static_cast<int>(best.heldControls.size()));
      std::vector<PulseInterval> runs;
      for (int t = 0; t < Horizon && offset + t < static_cast<int>(best.heldControls.size());) {
        const int mode = best.heldControls[offset + t] & (Left | Right);
        const int from = t++;
        if (!mode) continue;
        int driftStart = from, driftEnd = from;
        int open = -1;
        for (int i = from; ; ++i) {
          const bool end = i == Horizon || offset + i == static_cast<int>(best.heldControls.size()) ||
              (best.heldControls[offset + i] & (Left | Right)) != mode;
          const bool shift = !end && (best.heldControls[offset + i] & Shift);
          if (shift && open < 0) open = i;
          if (!shift && open >= 0) {
            if (i - open > driftEnd - driftStart) { driftStart = open; driftEnd = i; }
            open = -1;
          }
          if (end) { t = i; break; }
        }
        if (t - from >= 2) runs.push_back({mode, from, t, driftStart, driftEnd});
      }
      if (variant != 0)
        std::stable_sort(runs.begin(), runs.end(), [](const auto& a, const auto& b) {
          return a.stop - a.start - .24 * a.start > b.stop - b.start - .24 * b.start;
        });
      for (size_t i = 0; i < std::min(runs.size(), plans[variant].pulses.size()); ++i)
        plans[variant].pulses[i] = runs[i];
      plans[variant].tailTicks = variant ? MaxTailTicks : 8;
      plans[variant].normalize();
    }
    return plans;
  }

  int gateAt(double progress) const {
    return std::clamp(static_cast<int>(progress / GateMetres), 0, lastGate - 1);
  }

  double terminalScore(const Snapshot& s, const GateState& eval) const {
    if (s.finished()) return s.crossedAt;
    const int gate = gateAt(s.progressMetres);
    const int next = std::min(gate + 1, lastGate - 1);
    const double mix = std::clamp((s.progressMetres - layout.at(gate)) / GateMetres, 0., 1.);
    // Interpolate the learned correction to keep a sample from winning simply
    // because its endpoint was on the other side of a model boundary.
    auto correction = [&](int index) {
      const auto& model = values[index];
      const double trust = .16 + .19 * std::min(1., model.samples.size() / 16.);
      return model.samples.empty() ? 0. : trust * (model.predict(eval.sample) - eval.sample.prior);
    };
    const double value = eval.sample.prior + (1 - mix) * correction(gate) + mix * correction(next);
    const double yaw = eval.yaw;
    return eval.sample.time + value + 19 * eval.outside * eval.outside + 75 * yaw * yaw;
  }

  void evaluate(Simulator& sim, const Branch& root, Candidate& candidate) {
    auto state = root.state;
    state.bind(sim.scene);
    Edges edges;
    edges.reserve(8);
    double risk = 0;
    const double entrySpeed = state.speed();
    for (int i = 0; i < Horizon; ++i) {
      const auto input = candidate.plan.at(i);
      controlEdges(state, input, candidate.plan.tailTicks * TickMs, edges);
      sim.step(state, edges, total);
      if (!state.valid() || state.tick >= MaxTicks) break;
      if (state.hardWalls > root.state.hardWalls) {
        risk += 2200 + 55 * (Horizon - i);
        break;
      }
      risk += state.wall ? 22 : 0;
      risk += state.coastTicks >= 3 && state.progressMetres > 32 ? 5.4 : 0;
      if (state.env.v.runtime.physicsState == 2) risk -= .82;
      if ((input & (Left | Right)) && !state.env.v.runtime.activeDrift) risk += .52;
      if (state.progressMetres > 32) risk += .16 * std::max(0., 185 - state.speed());
      if (i + 1 == CommitTicks || (state.finished() && !candidate.committed)) {
        candidate.committed = true;
        candidate.prefix = state.trace;
        candidate.prefixProgress = state.progressMetres;
        candidate.bucket = observe(state, total, geo).bucket;
      }
      if (state.finished() || (i >= CommitTicks && entrySpeed > 145 && state.speed() < 88)) break;
    }
    if (!candidate.committed) return;
    const bool full = state.valid() && (state.finished() || state.tick - root.state.tick == Horizon);
    if (!state.valid()) risk += 6000;
    if (!full) risk += 60 * std::max(0, Horizon - (state.tick - root.state.tick));
    candidate.score = terminalScore(state, observe(state, total, geo)) + risk + 500 * root.state.hardWalls;
  }

  Branch commit(const Branch& parent, const Candidate& chosen) {
    Branch child = parent;
    auto& state = child.state;
    state.bind(main.scene);
    Edges edges;
    for (int i = 0; i < CommitTicks && !state.finished(); ++i) {
      const int previousWalls = state.hardWalls;
      controlEdges(state, chosen.plan.at(i), chosen.plan.tailTicks * TickMs, edges);
      main.step(state, edges, total);
      child.pending.push_back(edges);
      if (state.hardWalls > previousWalls) child.firstImpact = std::min(child.firstImpact, state.progressMetres);
      for (int gate = child.history->gate + 1; gate <= lastGate && reached(state, gate); ++gate) {
        child.history = std::make_shared<History>(History{child.history, std::move(child.pending),
            observe(state, total, geo).sample, gate, child.firstImpact, state.trace});
        child.pending.clear();
        child.firstImpact = NoImpact;
      }
    }
    if (!state.valid() || state.trace != chosen.prefix) throw std::runtime_error("iCEM prefix replay diverged");
    child.plan = chosen.plan.advance();
    return child;
  }

  RoundResult forward(const Branch& root, unsigned width, unsigned round, bool fork) {
    std::vector<Branch> beam{root};
    beam.front().plan = wave(0);
    const auto held = root.state.fileHeld;
    const int heldSteering = (held.left ? Left : 0) | (held.right ? Right : 0) | (held.drift ? Shift : 0);
    if (fork) beam.front().plan.pulses[0] =
        pulseAt(heldSteering & (Left | Right), 0, 12, 0, held.drift ? 12 : 0);
    std::vector<Branch> finishes;
    std::mt19937 rng(rngSeed + 1639u * round);
    lookaheadDecisions = hotCandidates = 0;
    int furthestGate = root.history->gate;
    std::vector<Branch> previous;
    int lastBacktrack = root.state.tick - 96;
    for (int window = 0; !beam.empty() && Clock::now() < deadline; ++window) {
      ++lookaheadDecisions;
      using PlanKey = decltype(Plan{}.key());
      std::vector<std::set<PlanKey>> tested(beam.size());
      std::vector<std::array<Plan, 2>> warm(beam.size());
      if (round > 0)
        for (size_t j = 0; j < beam.size(); ++j) warm[j] = hotPlans(beam[j].state);
      std::vector<std::vector<Candidate>> elites(beam.size());
      std::vector<Candidate> pool;
      for (int iteration = 0; iteration < Iterations; ++iteration) {
        const int count = window == 0 ? (fork ? 160 : 88) : (iteration == 0 ? 28 : 15);
        std::vector<Candidate> batch;
        batch.reserve(beam.size() * count);
        for (size_t j = 0; j < beam.size(); ++j) {
          const auto center = elites[j].empty() ? beam[j].plan : refit(elites[j]);
          const auto& state = beam[j].state;
          const auto& runtime = state.env.v.runtime;
          const bool prepareMini = nitroBurning(state) && runtime.stateRemainingMs >= 160 &&
              runtime.stateRemainingMs <= (Horizon - 22) * TickMs &&
              runtime.stateRemainingMs > 1000 * runtime.driftLifecycleB50 + 80;
          for (int k = 0; k < count; ++k) {
            Plan plan;
            if (k == 0) plan = center;
            else if (!iteration && round > 0 && k <= 6)
              plan = k <= 2 ? warm[j][k - 1] : mutate(warm[j][k % 2], rng, 8, true);
            else if (!iteration && window != 0 && prepareMini && k >= 7 && k <= 12)
              plan = bridgeSample(center, state, k + window % 4 * 2);
            else if (!iteration && window == 0) {
              plan = wave(k % 88);
              if (fork && k >= 88)
                plan.pulses[0] = pulseAt(heldSteering & (Left | Right), 0, k % 20 + 1, 0,
                                        held.drift ? k % 20 + 1 : 0);
            } else if (iteration == Iterations - 1 && k <= 8 && !elites[j].empty())
              plan = polish(elites[j].front().plan, (window + k) % 16);
            else if (iteration == 0 && k % 6 == 0) {
              plan.pulses[0] = randomPulse(rng, 0, true);
              plan.pulses[1] = randomPulse(rng, plan.pulses[0].stop + 14, true);
              plan.tailTicks = randomInt(rng, 1, MaxTailTicks);
            } else {
              const auto& list = elites[j];
              const bool carryMean = list.empty() || k % 3 == 0;
              const auto& base = carryMean ? center : list[k % list.size()].plan;
              plan = mutate(base, rng, iteration ? 9 : 21, iteration == 0);
              if (iteration == 0 && k % 4 == 0) plan = mutate(plan, rng, 15, true);
            }
            plan.normalize();
            if (tested[j].insert(plan.key()).second) {
              batch.push_back({plan, j});
              hotCandidates += !iteration && round > 0 && k >= 1 && k <= 6;
            }
          }
        }
        candidates += batch.size();
        workers.run(batch.size(), [&](Simulator& sim, size_t i) {
          auto& trial = batch[i];
          evaluate(sim, beam[trial.parent], trial);
        });
        for (auto& trial : batch) {
          if (!trial.committed) continue;
          const size_t parent = trial.parent;
          elites[parent].push_back(trial);
          pool.push_back(std::move(trial));
        }
        for (size_t j = 0; j < beam.size(); ++j) {
          auto& list = elites[j];
          if (list.empty()) continue;
          std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.score < b.score; });
          if (list.size() > EliteCount) list.resize(EliteCount);
        }
      }

      std::stable_sort(pool.begin(), pool.end(), [](const auto& a, const auto& b) { return a.score < b.score; });
      std::vector<Branch> next;
      std::set<uint64_t> seen;
      std::set<std::array<int, 3>> buckets;
      auto keep = [&](const Candidate& candidate) {
        if (!seen.insert(candidate.prefix).second) return;
        auto child = commit(beam[candidate.parent], candidate);
        furthestGate = std::max(furthestGate, child.history->gate);
        if (child.state.finished()) finishes.push_back(std::move(child));
        else next.push_back(std::move(child));
      };
      for (const auto& candidate : pool) {
        if (next.size() >= width) break;
        const auto& b = candidate.bucket;
        if (buckets.insert({b[0], b[1], b[2]}).second) keep(candidate);
      }
      for (const auto& candidate : pool) {
        if (next.size() >= width || finishes.size() >= width * 2) break;
        keep(candidate);
      }
      throughGate += next.size();
      if (next.empty() && finishes.empty() && !previous.empty() &&
          previous.front().state.tick >= lastBacktrack + 48) {
        lastBacktrack = previous.front().state.tick;
        beam = std::move(previous);
        continue;
      }
      previous = std::move(beam);
      beam = std::move(next);
      if (!beam.empty()) {
        report(fork ? "fork" : "global", layout.at(furthestGate));
        if (finishes.size() >= width || (!finishes.empty() && layout.at(furthestGate) == total &&
           beam.front().state.tick * TickMs >= finishes.front().state.crossedAt + 320)) break;
      }
    }
    if (finishes.empty() && Clock::now() < deadline)
      std::cout << "STALL gate " << furthestGate << " progress " << layout.at(furthestGate) << '\n';
    std::stable_sort(finishes.begin(), finishes.end(), [](const auto& a, const auto& b) {
      return a.state.finish().order() < b.state.finish().order();
    });
    return {furthestGate, std::move(finishes)};
  }

  void report(const char* phase, double progress, bool final = false) {
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - lastReport).count();
    if (seconds < 1 && !final) return;
    const auto ticks = workers.ticks() + main.ticks;
    const double elapsed = std::chrono::duration<double>(now - start).count();
    std::cout << "RATE " << phase << ' ' << static_cast<uint64_t>((ticks - lastTicks) / std::max(0.001, seconds))
              << ' ' << static_cast<uint64_t>(ticks / std::max(0.001, elapsed)) << ' ' << ticks << ' ' << progress
              << ' ' << candidates << ' ' << throughGate << ' ' << evaluatedFinishes << ' ' << elapsed << std::endl;
    lastReport = now;
    lastTicks = ticks;
  }

  void telemetry(const char* label, const Line& line) const {
    const auto finish = line.end().finish();
    const auto& stats = line.telemetry;
    std::cout << "TELEMETRY " << label << " {\"raceMs\":" << finish.ms << ",\"ticks\":" << line.edges.size()
              << ",\"continuousFinishMs\":" << finish.continuous << ",\"distanceMetres\":" << total
              << ",\"nitroGained\":" << stats.gained << ",\"nitroReleased\":" << stats.nitro
              << ",\"exceedReleased\":" << stats.exceed << ",\"driftTaps\":" << stats.driftTaps
              << ",\"dualNitroActivations\":" << stats.dualActivations << ",\"launchExceed\":" << stats.launchExceed
              << ",\"dualNitroTaps\":" << stats.dualTaps << ",\"nitroUptimePct\":" << 100.0 * stats.nitroTicks / line.edges.size()
              << ",\"driftTicks\":" << stats.driftTicks << ",\"driftPct\":" << 100.0 * stats.driftTicks / line.edges.size()
              << ",\"meanKmh\":" << total * 3600 / finish.continuous
              << ",\"actual3DMeters\":" << line.pathMetres.back()
              << ",\"actual3DMetersAtFinish\":" << line.distanceAtFinish()
              << ",\"actual3DMeanKmh\":" << line.distanceAtFinish() * 3600 / finish.continuous
              << ",\"bothDirectionTicks\":" << stats.bothDirections
              << ",\"activeDriftTicks\":" << stats.activeDriftTicks
              << ",\"ordinarySteerTicks\":" << stats.ordinarySteerTicks
              << ",\"cwwWithinThreeTicks\":" << stats.cww
              << ",\"dualSpeedLocks\":" << stats.dualSpeedLocks
              << ",\"postLaunchCoastTicks\":" << stats.postLaunchCoastTicks
              << ",\"wallTicks\":" << line.end().walls << ",\"hardWallTicks\":" << line.end().hardWalls
              << ",\"liveNitroForwardUps\":" << line.end().liveNitroForwardUps
              << ",\"unsafeNitroForwardUps\":" << line.end().unsafeNitroForwardUps
              << ",\"tailMiniTaps\":" << stats.tailMiniTaps
              << ",\"minimumCornerKmh\":";
    if (std::isfinite(stats.minimumCornerKmh)) std::cout << stats.minimumCornerKmh;
    else std::cout << "null";
    std::cout << ",\"physicsStateTicks\":{";
    bool separator = false;
    for (auto [mode, ticks] : stats.physicsTicks) {
      if (separator) std::cout << ',';
      separator = true;
      std::cout << '"' << mode << "\":" << ticks;
    }
    std::cout << "},\"lapMs\":[";
    double last = 0;
    for (size_t i = 0; i < stats.laps.size(); ++i) {
      if (i) std::cout << ',';
      std::cout << stats.laps[i] - last;
      last = stats.laps[i];
    }
    std::cout << "],\"segments\":[";
    last = 0;
    double previousDistance = 0;
    for (int i = 1; i <= 10; ++i) {
      const auto [at, actual] = i == 10 ? std::make_pair(finish.continuous, line.distanceAtFinish()) :
                                         line.atProgress(total * i / 10);
      if (i > 1) std::cout << ',';
      std::cout << "{\"pct\":" << i * 10 << ",\"arrivalMs\":" << at << ",\"durationMs\":" << at - last
                << ",\"meanKmh\":" << (total / 10 * 3600) / (at - last)
                << ",\"actual3DMeters\":" << actual - previousDistance << '}';
      last = at;
      previousDistance = actual;
    }
    std::cout << "]}" << std::endl;
  }

  void publish(const Timeline& edges, const char* kind, Finish finish, const std::string& detail) {
    const std::string name = std::to_string(++serial) + ".edges";
    std::ofstream file(output / name);
    writeTimeline(file, edges);
    file.close();
    if (!file) throw std::runtime_error("could not close trajectory file");
    std::cout << kind << ' ' << finish.ms << ' ' << edges.size() << ' ' << finish.continuous
              << ' ' << name << ' ' << detail << std::endl;
  }

  void accept(const Branch& result, const Branch& origin, const Branch& root, const char* phase) {
    const auto& candidate = result.state;
    checkFinish(candidate);
    if (candidate.unsafeNitroForwardUps != root.state.unsafeNitroForwardUps)
      throw std::runtime_error("generated forward release violated the nitro tail boundary");
    const auto metric = candidate.finish();
    const bool faster = best.edges.empty() || metric.improves(best.end().finish());
    if (!faster && (!diverse || metric.ms > best.end().finish().ms + 240 ||
                    (archive.size() == ArchiveSize * 4 && metric.order() >= archive.back().finish.order()))) return;
    auto edges = unwind(result);
    const auto input = inputKey(edges);
    const auto sameLine = std::find_if(archive.begin(), archive.end(), [&](const auto& entry) {
      return entry.line == candidate.lineHash;
    });
    const bool archival = diverse && input != seedInput &&
      (sameLine == archive.end() || metric.improves(sameLine->finish)) &&
      std::none_of(archive.begin(), archive.end(), [=](const auto& entry) { return entry.input == input; });
    if (!faster && !archival) return;
    auto checked = replay(edges, origin);
    const auto& finish = checked.end();
    if (!finish.valid() || !finish.finished() || finish.finish().order() != metric.order() ||
        finish.tick != candidate.tick || finish.trace != candidate.trace || finish.lineHash != candidate.lineHash ||
        static_cast<int>(edges.size()) != finish.tick)
      throw std::runtime_error("tick-0 replay disagrees with the search branch");
    if (archival) {
      ArchiveEntry entry{std::move(edges), metric, finish.lineHash, input};
      if (sameLine == archive.end()) archive.push_back(std::move(entry));
      else *sameLine = std::move(entry);
      std::stable_sort(archive.begin(), archive.end(), [](const auto& a, const auto& b) { return a.finish.order() < b.finish.order(); });
      if (archive.size() > ArchiveSize * 4) archive.pop_back();
    }
    if (!faster) return;
    const double gain = best.edges.empty() ? 0 : best.end().crossedAt - metric.continuous;
    const int lo = root.state.tick, hi = finish.tick;
    const int section = root.state.env.track.route.section;
    best = std::move(checked);
    std::ostringstream detail;
    detail << phase << ' ' << lo << ' ' << hi << ' ' << section << ' ' << std::setprecision(17) << gain;
    publish(best.edges, "BEST", metric, detail.str());
  }

  void publishArchive() {
    const auto bestInput = inputKey(best.edges);
    int count = 0;
    for (const auto& entry : archive) {
      if (entry.input == bestInput) continue;
      publish(entry.edges, "DIVERSE", entry.finish, std::to_string(++count));
      if (count == ArchiveSize) break;
    }
  }
};
volatile std::sig_atomic_t gArchiveStopSignal = 0;
void archiveSignalHandler(int) { gArchiveStopSignal = 1; }

#include "search_archive.h"

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "--test-archive") {
      archive_scale::test();
      return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--test-ridge") {
      testRidge();
      return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--test-controls") {
      testControls();
      return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--roundtrip") {
      const auto frames = readTimeline(std::cin);
      writeTimeline(std::cout, compileSwitches(encodeSwitches(frames, 0, static_cast<int>(frames.size())),
                                              0, static_cast<int>(frames.size())));
      return 0;
    }
    if (argc < 6)
      throw std::runtime_error("usage: kart-native-search SCENE.kns SEED.edges|--from-scratch WORK-DIR SECONDS THREADS [--diverse]");
    const double seconds = std::stod(argv[4]);
    const int threads = std::stoi(argv[5]);
    bool diverse = false, requireFinish = false, telemetryOnly = false, archiveScale = false, allowNoFinish = false;
    uint64_t maxTicks = 0;
    std::optional<uint32_t> rngSeed;
    std::filesystem::path saveStatePath, resumeStatePath;
    double saveStateInterval = 0;
    for (int i = 6; i < argc; ++i) {
      const std::string option = argv[i];
      if (option == "--algorithm" && !archiveScale && i + 1 < argc && std::string(argv[i + 1]) == "archive-scale") {
        archiveScale = true;
        ++i;
      } else if (option == "--max-ticks" && !maxTicks && i + 1 < argc) {
        const std::string amount = argv[++i];
        if (amount.empty() || amount.find_first_not_of("0123456789") != std::string::npos)
          throw std::runtime_error("invalid simulation tick budget");
        maxTicks = std::stoull(amount);
        if (!maxTicks) throw std::runtime_error("simulation tick budget must be positive");
      } else if (option == "--rng-seed" && !rngSeed && i + 1 < argc) {
        const std::string amount = argv[++i];
        if (amount.empty() || amount.find_first_not_of("0123456789") != std::string::npos)
          throw std::runtime_error("invalid random number seed");
        const auto value = std::stoull(amount);
        if (value > std::numeric_limits<uint32_t>::max()) throw std::runtime_error("invalid random number seed");
        rngSeed = static_cast<uint32_t>(value);
      } else if (option == "--save-state" && saveStatePath.empty() && i + 1 < argc) {
        saveStatePath = argv[++i];
        if (saveStatePath.empty()) throw std::runtime_error("invalid --save-state path");
      } else if (option == "--resume-state" && resumeStatePath.empty() && i + 1 < argc) {
        resumeStatePath = argv[++i];
        if (resumeStatePath.empty()) throw std::runtime_error("invalid --resume-state path");
      } else if (option == "--save-state-interval" && saveStateInterval == 0 && i + 1 < argc) {
        saveStateInterval = std::stod(argv[++i]);
        if (!std::isfinite(saveStateInterval) || saveStateInterval < 0 || saveStateInterval > 86400)
          throw std::runtime_error("invalid --save-state-interval");
      } else if (option == "--allow-no-finish" && !allowNoFinish) allowNoFinish = true;
      else if (option == "--diverse" && !diverse) diverse = true;
      else if (option == "--telemetry-only" && !telemetryOnly && std::string(argv[2]) != "--from-scratch")
        telemetryOnly = true;
      else if (option == "--require-finish" && !requireFinish && std::string(argv[2]) != "--from-scratch")
        requireFinish = true;
      else throw std::runtime_error("invalid or repeated search option");
    }
    if ((allowNoFinish || !saveStatePath.empty() || !resumeStatePath.empty() || saveStateInterval > 0) && !archiveScale)
      throw std::runtime_error("archive state options require archive-scale");
    if (archiveScale != (maxTicks != 0) || (archiveScale &&
        (std::string(argv[2]) != "--from-scratch" || diverse || telemetryOnly || requireFinish)))
      throw std::runtime_error("archive-scale requires --from-scratch and --max-ticks");
    if (!std::isfinite(seconds) || seconds <= 0 || seconds > 86400 || threads < 1 || threads > 256)
      throw std::runtime_error("invalid search budget, thread count or option");
    Scene scene;
    loadScene(argv[1], scene);
    if (!scene.supported) throw std::runtime_error(scene.unsupportedReason);
    if (scene.tickMs != TickMs || scene.info.finishRegular.size() != scene.sections.size() ||
        scene.info.finishFinal.size() != scene.sections.size() || scene.info.finishFirst < 0 ||
        scene.info.finishFirst >= static_cast<int>(scene.sections.size()))
      throw std::runtime_error("search needs a 16 ms scene with finish distances");
    if (std::string(argv[2]) == "--test-geodesic") {
      Simulator simulator(scene);
      auto initial = simulator.start();
      Geodesic field;
      field.build(initial, remaining(initial.env));
      field.verify();
      return 0;
    }
    std::optional<Timeline> seed;
    if (std::string(argv[2]) != "--from-scratch") {
      std::ifstream input(argv[2]);
      seed = readTimeline(input);
    }
    std::filesystem::create_directories(argv[3]);
    if (archiveScale) {
      gArchiveStopSignal = 0;
      archive_scale::Explorer explorer(scene, threads, argv[3], rngSeed.value_or(0xd8c51349u),
                                       saveStatePath, resumeStatePath, saveStateInterval);
      explorer.run(maxTicks, allowNoFinish);
      if (explorer.wasInterrupted()) return 130;
    } else Search(scene, threads, seconds, argv[3], diverse, rngSeed.value_or(0x8ad33d7u)).run(seed, telemetryOnly);
  } catch (const std::exception& error) {
    std::cerr << "kart-native-search: " << error.what() << '\n';
    return 1;
  }
}
