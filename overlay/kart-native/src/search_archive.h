// Included by the standalone search after the common simulator and geometry.
namespace archive_scale {

constexpr int Horizon = 96;
constexpr int Advance = 16;
constexpr int Width = 10;
constexpr uint64_t FirstMilestone = 10000000;
constexpr size_t SnapshotBudget = 512ull * 1024 * 1024;

enum Raw : uint8_t { L = 1, R = 2, U = 4, D = 8, S = 16, B = 32, E = 64 };
enum Tap : uint8_t { TapUp = 1, TapBoost = 2, TapExceed = 4, TapReorder = 8, RepressLeft = 16, RepressRight = 32 };

struct Input {
  uint8_t held = 0, taps = 0;
  auto key() const { return std::pair{held, taps}; }
};
using RawPlan = std::array<Input, Horizon>;

uint8_t heldKeys(const Keys& keys) {
  return (keys.left ? L : 0) | (keys.right ? R : 0) | (keys.up ? U : 0) | (keys.down ? D : 0) |
      (keys.drift ? S : 0) | (keys.boost ? B : 0) | (keys.exceed ? E : 0);
}

void rawEdges(const Snapshot& s, Input input, Edges& edges) {
  edges.clear();
  const unsigned keys = input.held;
  const Keys target{bool(keys & U), bool(keys & D), bool(keys & L), bool(keys & R), bool(keys & S),
                    bool(keys & B), bool(keys & E)};
  align(edges, s.fileHeld, target);
  if (input.taps & TapUp) {
    edges.push_back({Forward, false});
    edges.push_back({Forward, true});
  }
  if (input.taps & TapBoost) pulse(edges, UseItemOrBooster, false);
  if (input.taps & TapExceed) pulse(edges, GaugeState, false);
  if (input.taps & TapReorder) pulse(edges, ReorderItems, false);
  if (input.taps & RepressLeft && target.left) edges.push_back({SteerLeft, true});
  if (input.taps & RepressRight && target.right) edges.push_back({SteerRight, true});
}

class Quota {
 public:
  explicit Quota(uint64_t available) : available(available) {}

  class Lease {
   public:
    explicit Lease(Quota& quota) : quota(quota) {}
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() { quota.available.fetch_add(unused, std::memory_order_relaxed); }

    bool take() {
      if (!unused) {
        auto current = quota.available.load(std::memory_order_relaxed);
        do {
          if (!current) return false;
          unused = std::min<uint64_t>(current, 32);
        } while (!quota.available.compare_exchange_weak(current, current - unused, std::memory_order_relaxed));
      }
      --unused;
      return true;
    }

   private:
    Quota& quota;
    uint64_t unused = 0;
  };

 private:
  std::atomic<uint64_t> available;
};

struct PathBlock {
  std::shared_ptr<const PathBlock> prefix;
  std::vector<uint8_t> data;
  int ticks = 0;
};
using Path = std::shared_ptr<const PathBlock>;

void appendFrame(std::vector<uint8_t>& out, const Edges& edges) {
  out.push_back(static_cast<uint8_t>(edges.size()));
  for (const auto edge : edges) out.push_back(static_cast<uint8_t>(edge.action * 2 + edge.down));
}

Path attach(const Path& prefix, std::vector<uint8_t> data, int ticks) {
  return std::make_shared<PathBlock>(PathBlock{prefix, std::move(data), ticks});
}

Timeline unfold(Path end) {
  std::vector<const PathBlock*> parts;
  for (auto at = end.get(); at; at = at->prefix.get()) parts.push_back(at);
  Timeline out;
  if (end) out.reserve(end->ticks);
  for (auto part = parts.rbegin(); part != parts.rend(); ++part) {
    for (size_t i = 0; i < (*part)->data.size();) {
      const size_t n = (*part)->data[i++];
      auto& frame = out.emplace_back();
      for (size_t j = 0; j < n; ++j) {
        const auto byte = (*part)->data[i++];
        frame.push_back({byte >> 1, bool(byte & 1)});
      }
    }
  }
  return out;
}

struct Entry {
  Snapshot state;
  Path path;
};
using EntryPtr = std::shared_ptr<const Entry>;

struct CellKey {
  std::array<int, 5> bins{};
  bool operator==(const CellKey& other) const { return bins == other.bins; }
};
struct KeyHash {
  size_t operator()(const CellKey& key) const {
    uint64_t value = 14695981039346656037ull;
    for (int bin : key.bins) value = (value ^ static_cast<uint32_t>(bin)) * 1099511628211ull;
    return static_cast<size_t>(value);
  }
};

double energy(const Snapshot& s) {
  const auto& v = s.env.v;
  return s.nitro() + (v.tuning.driftMaxGauge > 0 ?
      (v.runtime.committedGauge + v.runtime.pendingGauge) / v.tuning.driftMaxGauge : 0.);
}

CellKey keyFor(const Snapshot& s, const Geodesic::Sample& geo) {
  const auto& v = s.env.v;
  const double yaw = angle(geo.tangent, v.body.forward) + v.state.slipAngle;
  return {{{static_cast<int>(std::floor(geo.lateral / .9)),
            static_cast<int>(std::floor(yaw / .15)),
            static_cast<int>(std::floor(s.speed() / 9)),
            static_cast<int>(std::floor(energy(s) * 5)),
            static_cast<int>(v.runtime.physicsState)}}};
}

struct Lineage;

struct Cell {
  EntryPtr elite;
  unsigned visits = 0;
  std::weak_ptr<const Lineage> successor{};
};

class Layers {
 public:
  explicit Layers(int count) : maps(count), indices(count) {}
  Cell* update(int gate, CellKey key, const EntryPtr& label) {
    auto& map = maps[gate];
    auto it = map.find(key);
    if (it != map.end()) {
      if (label->state.tick < it->second.elite->state.tick) { it->second.elite = label; ++refreshes; }
      return &it->second;
    }
    // Reserve each spatial layer its own share of the active snapshot memory.
    constexpr size_t bytesPerEntry = sizeof(Entry) + 4096;
    if (map.size() >= std::max<size_t>(1, SnapshotBudget / (bytesPerEntry * maps.size()))) {
      ++rejected;
      return nullptr;
    }
    auto& cell = map.emplace(key, Cell{label}).first->second;
    indices[gate].push_back(&cell);
    ++count;
    return &cell;
  }

  const Cell* find(int gate, const CellKey& key) const {
    const auto& map = maps[gate];
    const auto it = map.find(key);
    return it == map.end() ? nullptr : &it->second;
  }

  std::vector<Cell*>& at(int gate) { return indices[gate]; }
  size_t active(double bestTime) const {
    size_t result = 0;
    for (const auto& layer : indices)
      for (const auto* cell : layer) result += cell->elite->state.tick * TickMs < bestTime;
    return result;
  }

  size_t count = 0, refreshes = 0, rejected = 0;

 private:
  std::vector<std::unordered_map<CellKey, Cell, KeyHash>> maps;
  std::vector<std::vector<Cell*>> indices;
};

int draw(std::mt19937& rng, int low, int high) {
  return std::uniform_int_distribution<int>(low, high)(rng);
}

int granularity(unsigned visits) {
  if (visits < 4) return 16;
  if (visits < 12) return 8;
  if (visits < 28) return 4;
  if (visits < 56) return 2;
  return 1;
}

uint8_t replaceChannel(uint8_t held, int channel, int value) {
  constexpr uint8_t masks[] = {L | R, U | D, S, B, E};
  constexpr int shifts[] = {0, 2, 4, 5, 6};
  return (held & ~masks[channel]) | (static_cast<uint8_t>(value << shifts[channel]) & masks[channel]);
}

void interval(RawPlan& plan, int channel, int value, int start, int stop) {
  for (int i = start; i < stop; ++i) plan[i].held = replaceChannel(plan[i].held, channel, value);
}

RawPlan shiftPlan(RawPlan plan) {
  std::move(plan.begin() + Advance, plan.end(), plan.begin());
  std::fill(plan.end() - Advance, plan.end(), Input{plan[Horizon - Advance - 1].held, 0});
  return plan;
}

// Terminal comparison is geometry only. A shortest path over sampled points is
// not a certified continuous lower bound, and ordinary contact can move a body
// outside its velocity integral. With no certified displacement cap, use time
// alone for the hard lower bound. A valid unfinished prefix cannot finish in its past.
bool outOfTime(const Snapshot& s, double incumbent) {
  return !s.finished() && s.tick * TickMs >= incumbent;
}

struct PilotParent { EntryPtr entry; RawPlan plan{}; double score = 0; };
struct PilotTrial {
  size_t parent = 0;
  RawPlan plan{};
  EntryPtr prefix;
  EntryPtr finish;
  double score = 0;
  bool full = false;
};

struct Lineage {
  Timeline edges;
  std::vector<uint8_t> held;
  std::vector<Vec3> positions;
  std::vector<double> progress;
  std::vector<EntryPtr> gates;
  Finish finish{};
};

class Explorer {
 public:
  Explorer(const Scene& scene, int threads, std::filesystem::path directory, uint32_t rngSeed)
      : main(scene), workers(scene, threads), directory(std::move(directory)), start(Clock::now()), rng(rngSeed) {}

  void run(uint64_t limit, bool allowNoFinish) {
    std::cout << std::setprecision(17);
    auto state = main.start();
    total = remaining(state.env);
    if (!(total > 0) || !std::isfinite(total)) throw std::runtime_error("archive requires a finite finish distance");
    geometry.build(state, total);
    last = static_cast<int>(std::ceil(total / GateMetres));
    archive = std::make_unique<Layers>(last);
    origin = std::make_shared<Entry>(Entry{std::move(state), {}});
    insert(origin);
    pilots = {{origin}};
    uint64_t checkpoint = std::min(limit, FirstMilestone);
    while (true) {
      while (workers.ticks() < checkpoint) {
        const auto ticks = workers.ticks();
        Quota quota(checkpoint - ticks);
        if (elites.empty() || (ticks >= FirstMilestone && selectWave(ticks))) pilot(quota);
        else scale(quota);
        if (ticks == workers.ticks()) throw std::runtime_error("archive made no progress against its simulation budget");
        heartbeat();
      }
      checkpointReport(checkpoint);
      if (checkpoint == limit) break;
      checkpoint = checkpoint > limit / 2 ? limit : checkpoint * 2;
    }
    if (elites.empty()) {
      if (!allowNoFinish) throw std::runtime_error("archive found no rescue-free finish within its simulation budget");
      std::cout << "ARCHIVE_NO_FINISH " << limit << std::endl;
      return;
    }
    const auto& best = elites.front()->finish;
    std::cout << "FINAL " << best.ms << ' ' << elites.front()->edges.size() << ' ' << best.continuous << std::endl;
  }

 private:
  Simulator main;
  Workers workers;
  std::filesystem::path directory;
  Clock::time_point start, lastReport = start;
  const std::optional<double> cpuStart = processCpuSeconds();
  std::mt19937 rng;
  Geodesic geometry;
  std::unique_ptr<Layers> archive;
  EntryPtr origin;
  std::vector<PilotParent> pilots, previous;
  std::vector<std::shared_ptr<Lineage>> elites;
  double total = 0;
  int last = 0, highGate = 0, coldWindow = 0, resetCount = 0;
  size_t files = 0, attempts = 0, accepted = 0;
  uint64_t prunes = 0, visits = 0, cascades = 0;
  uint64_t repeatAt = FirstMilestone, waveEnds = 0;
  unsigned waves = 0;
  bool waveComplete = false;
  std::vector<unsigned> regionVisits;
  int finest = 16;

  int gateOf(const Snapshot& s) const {
    return s.finished() ? last : std::clamp(static_cast<int>(s.progressMetres / GateMetres), 0, last - 1);
  }

  double incumbent() const {
    return elites.empty() ? std::numeric_limits<double>::infinity() : elites.front()->finish.continuous;
  }

  Cell* insert(const EntryPtr& entry) {
    if (!entry->state.valid() || entry->state.finished()) return nullptr;
    const int gate = gateOf(entry->state);
    highGate = std::max(highGate, gate);
    if (outOfTime(entry->state, incumbent())) { ++prunes; return nullptr; }
    return archive->update(gate, keyFor(entry->state, geometry.query(entry->state, total)), entry);
  }

  double terminal(const Snapshot& s) const {
    return s.finished() ? s.crossedAt : s.tick * TickMs + geometry.query(s, total).cost / (325. / 3600);
  }

  RawPlan perturb(RawPlan plan, int proposal, int scale, bool blank) {
    if (!proposal) return plan;
    if (blank && proposal <= 9) {
      interval(plan, 1, (proposal - 1) % 3, 0, Horizon);
      if (proposal > 3) plan[draw(rng, 0, Horizon - 1)].taps ^= 1 << draw(rng, 0, 5);
      return plan;
    }
    if (proposal <= 8) {
      const int from = draw(rng, 0, 4) * scale / 2;
      const int stop = std::min(Horizon, from + draw(rng, 1, 4) * scale);
      interval(plan, 0, (proposal - 1) % 4, from, stop);
      if (proposal >= 5) interval(plan, 2, 1, from, stop);
      return plan;
    }
    const int changes = draw(rng, 1, 3);
    for (int edit = 0; edit < changes; ++edit) {
      const int family = draw(rng, 0, 11);
      const int from = std::min(Horizon - 1, draw(rng, 0, Horizon / scale) * scale + draw(rng, 0, scale - 1));
      if (family >= 8) {
        const int taps[] = {TapBoost, TapUp, TapExceed, TapReorder, RepressLeft, RepressRight};
        plan[from].taps ^= taps[draw(rng, 0, 5)];
        continue;
      }
      const int channel = family < 4 ? 0 : (family < 6 ? 2 : (family == 6 ? 1 : draw(rng, 1, 4)));
      const int value = draw(rng, 0, channel == 0 ? 3 : channel == 1 ? 2 : 1);
      const int stop = std::min(Horizon, from + draw(rng, 1, 5) * scale);
      interval(plan, channel, value, from, stop);
    }
    return plan;
  }

  Cell* frontier(int gate, double bestTime, int draws) {
    const auto& cells = archive->at(gate);
    if (cells.empty()) return nullptr;
    struct Bid { Cell* cell; double speed, stock; };
    std::vector<Bid> shortlist;
    for (int i = 0; i < draws; ++i) {
      auto* cell = cells[draw(rng, 0, static_cast<int>(cells.size()) - 1)];
      const auto& state = cell->elite->state;
      if (outOfTime(state, bestTime)) { ++prunes; continue; }
      shortlist.push_back({cell, state.speed(), energy(state)});
    }
    Cell* selected = nullptr;
    double score = -std::numeric_limits<double>::infinity();
    for (const auto& bid : shortlist) {
      const auto tick = bid.cell->elite->state.tick;
      const bool dominated = std::any_of(shortlist.begin(), shortlist.end(), [&](const auto& other) {
        const auto otherTick = other.cell->elite->state.tick;
        return otherTick <= tick && other.speed >= bid.speed && other.stock >= bid.stock &&
            (otherTick < tick || other.speed > bid.speed || other.stock > bid.stock);
      });
      if (dominated) continue;
      const double value = -tick / 32. + std::sqrt(std::log1p(visits) / (1 + bid.cell->visits));
      if (value > score) { score = value; selected = bid.cell; }
    }
    return selected;
  }

  bool selectWave(uint64_t ticks) {
    if (ticks < waveEnds && !waveComplete) return true;
    if (ticks < repeatAt) return false;
    ++waves;
    waveComplete = false;
    repeatAt = ticks + 22500000;
    waveEnds = ticks + 12000000;
    previous.clear();
    auto parent = origin;
    if (waves % 3) {
      const int gate = draw(rng, 1, last - 1);
      auto* cell = waves % 3 == 1 ? frontier(gate, incumbent(), 18) : nullptr;
      if (cell) {
        ++cell->visits;
        parent = cell->elite;
      } else parent = elites.front()->gates[gate];
    }
    pilots = {{parent, itinerary(parent->state)}};
    return true;
  }

  RawPlan itinerary(const Snapshot& s) const {
    RawPlan plan{};
    if (elites.empty()) return plan;
    const auto& tape = *elites.front();
    const int size = static_cast<int>(tape.edges.size());
    const double progress = s.progressMetres;
    const int lo = static_cast<int>(std::lower_bound(tape.progress.begin(), tape.progress.end(), progress - .5) -
                                    tape.progress.begin());
    const int hi = static_cast<int>(std::upper_bound(tape.progress.begin(), tape.progress.end(), progress + .5) -
                                    tape.progress.begin());
    double nearest = std::numeric_limits<double>::infinity();
    int offset = std::min(size - 1, lo);
    const auto p = s.env.v.body.position;
    for (int tick = std::max(0, lo - 8); tick < std::min(size, hi + 8); ++tick) {
      const auto q = tape.positions[tick];
      const double dx = p.x - q.x, dy = p.y - q.y, dz = p.z - q.z;
      const double error = dx*dx + dy*dy + dz*dz;
      if (error < nearest) { nearest = error; offset = tick; }
    }
    for (int i = 0; i < Horizon; ++i) {
      const int at = std::min(size - 1, offset + i);
      const auto& frame = tape.edges[at];
      plan[i].held = tape.held[std::min(size - 1, at + 1)];
      if (offset + i >= size) continue;
      for (size_t j = 1; j < frame.size(); ++j) {
        if (frame[j].action != frame[j - 1].action || frame[j].down == frame[j - 1].down) continue;
        const int action = frame[j].action;
        plan[i].taps |= action == Forward ? TapUp : action == UseItemOrBooster ? TapBoost :
                        action == GaugeState ? TapExceed : action == ReorderItems ? TapReorder : 0;
      }
    }
    return plan;
  }

  void pilot(Quota& quota) {
    if (pilots.empty()) restart();
    const bool warm = !elites.empty();
    const int stride = warm ? (8 >> (waves % 3)) :
        resetCount ? std::max(4, 16 >> std::min(2, resetCount % 3)) : 16;
    const double bestTime = incumbent();
    const int proposals = 22;
    std::vector<PilotTrial> jobs;
    for (size_t j = 0; j < pilots.size(); ++j) {
      const auto anchor = warm ? itinerary(pilots[j].entry->state) : RawPlan{};
      for (int k = 0; k < proposals; ++k) {
        const auto& base = warm && k % 4 == 1 ? anchor : pilots[j].plan;
        jobs.push_back({j, warm && k == 1 ? anchor : perturb(base, k, stride, !pilots[j].entry->path),
                        {}, {}, 0, false});
      }
    }
    attempts += jobs.size();
    workers.run(jobs.size(), [&](Simulator& sim, size_t i) {
      Quota::Lease lease(quota);
      auto& job = jobs[i];
      const auto& parent = *pilots[job.parent].entry;
      Snapshot s = parent.state;
      s.bind(sim.scene);
      std::vector<uint8_t> frames;
      Edges edges;
      edges.reserve(16);
      int tick = 0;
      for (; tick < Horizon && lease.take(); ++tick) {
        rawEdges(s, job.plan[tick], edges);
        sim.step<false>(s, edges, total);
        appendFrame(frames, edges);
        if (!s.valid() || s.tick >= MaxTicks || outOfTime(s, bestTime)) break;
        if (tick + 1 == Advance)
          job.prefix = std::make_shared<Entry>(Entry{s, attach(parent.path, frames, s.tick)});
        if (s.finished()) {
          job.finish = std::make_shared<Entry>(Entry{s, attach(parent.path, std::move(frames), s.tick)});
          break;
        }
      }
      job.full = s.finished() || tick == Horizon;
      job.score = terminal(s);
    });
    for (auto& job : jobs) if (job.finish) { accept(job.finish); waveComplete = true; }
    std::stable_sort(jobs.begin(), jobs.end(), [](const auto& a, const auto& b) {
      return std::tuple{!a.full, a.score} < std::tuple{!b.full, b.score};
    });
    std::vector<PilotParent> next;
    std::set<uint64_t> seen;
    std::set<std::pair<int, std::array<int, 5>>> buckets;
    auto retain = [&](const PilotTrial& job, bool diverse) {
      if (!job.prefix || !job.prefix->state.valid() || job.prefix->state.finished() || next.size() == Width) return;
      const auto& s = job.prefix->state;
      if (seen.count(s.trace)) return;
      if (diverse && !buckets.insert({gateOf(s), keyFor(s, geometry.query(s, total)).bins}).second) return;
      seen.insert(s.trace);
      insert(job.prefix);
      next.push_back({job.prefix, shiftPlan(job.plan), job.score});
    };
    for (const auto& job : jobs) retain(job, true);
    for (const auto& job : jobs) retain(job, false);
    if (next.empty() && !previous.empty() && ++resetCount % 4 != 0) next = previous;
    previous = std::move(pilots);
    pilots = std::move(next);
    if (warm) {
      waveComplete |= pilots.empty();
      finest = std::min(finest, stride);
    } else if (++coldWindow >= 2200) restart();
  }

  void restart() {
    ++resetCount;
    coldWindow = 0;
    previous.clear();
    pilots = {{origin}};
    if (highGate <= 1) return;
    const int gate = std::max(1, highGate - draw(rng, 2, 16));
    auto& available = archive->at(gate);
    if (available.empty()) return;
    auto parent = available[draw(rng, 0, static_cast<int>(available.size()) - 1)]->elite;
    RawPlan plan{};
    plan.fill({heldKeys(parent->state.fileHeld), 0});
    pilots = {{parent, plan}};
  }

  void scale(Quota& quota);

  void accept(const EntryPtr& finish) {
    const auto metric = finish->state.finish();
    if (!finish->state.valid() || !std::isfinite(metric.continuous) || metric.continuous < metric.ms ||
        metric.continuous > metric.ms + TickMs)
      throw std::runtime_error("archive candidate has an invalid finish");
    if (elites.size() >= 4 && !metric.improves(elites.back()->finish)) return;
    auto line = std::make_shared<Lineage>();
    line->edges = unfold(finish->path);
    if (std::any_of(elites.begin(), elites.end(), [&](const auto& old) {
      return old->finish.order() == metric.order() && old->edges.size() == line->edges.size();
    })) return;
    auto s = origin->state;
    s.bind(main.scene);
    line->gates.push_back(origin);
    std::vector<uint8_t> block;
    for (const auto& row : line->edges) {
      line->held.push_back(heldKeys(s.fileHeld));
      line->positions.push_back(s.env.v.body.position);
      line->progress.push_back(s.progressMetres);
      main.step<false>(s, row, total);
      appendFrame(block, row);
      const int gate = gateOf(s);
      if (gate < static_cast<int>(line->gates.size())) continue;
      const auto path = attach(line->gates.back()->path, std::move(block), s.tick);
      const auto label = std::make_shared<Entry>(Entry{s, path});
      block.clear();
      while (gate >= static_cast<int>(line->gates.size())) line->gates.push_back(label);
    }
    if (!s.finished() || !s.valid() || s.trace != finish->state.trace || s.tick != finish->state.tick ||
        s.finish().order() != metric.order() || s.tick != static_cast<int>(line->edges.size()))
      throw std::runtime_error("archive tick-0 replay diverged");
    line->finish = metric;
    const double old = incumbent();
    elites.push_back(line);
    std::stable_sort(elites.begin(), elites.end(), [](const auto& a, const auto& b) { return a->finish.improves(b->finish); });
    if (elites.size() > 4) elites.pop_back();
    for (const auto& gate : line->gates)
      if (auto* cell = insert(gate)) cell->successor = line;
    if (metric.continuous < old) {
      ++accepted;
      const auto filename = std::to_string(++files) + ".edges";
      save(line->edges, filename);
      std::cout << "BEST " << metric.ms << ' ' << line->edges.size() << ' ' << metric.continuous << ' ' << filename
                << " archive 0 " << line->edges.size() << " 0 " << (std::isfinite(old) ? old - metric.continuous : 0.)
                << ' ' << workers.ticks() << ' ' << elapsed() << std::endl;
    }
  }

  void save(const Timeline& edges, const std::string& filename) const {
    std::ofstream file(directory / filename);
    writeTimeline(file, edges);
    file.close();
    if (!file) throw std::runtime_error("could not save archive checkpoint");
  }

  double elapsed() const { return std::chrono::duration<double>(Clock::now() - start).count(); }

  void heartbeat() {
    const auto now = Clock::now();
    if (now - lastReport < std::chrono::seconds(5)) return;
    lastReport = now;
    std::cout << "ARCHIVE_PROGRESS " << workers.ticks() << ' ' << archive->active(incumbent()) << ' ' << highGate << ' '
              << elapsed() << std::endl;
  }

  void checkpointReport(uint64_t count) {
    const double seconds = elapsed();
    std::cout << R"(CHECKPOINT {"simulatedTicks":)" << count << R"(,"elapsedSeconds":)" << seconds
              << R"(,"activeCells":)" << archive->active(incumbent()) << R"(,"storedCells":)" << archive->count
              << R"(,"timeBoundPrunes":)" << prunes
              << R"(,"cellRefreshes":)" << archive->refreshes << R"(,"capacityRejects":)" << archive->rejected
              << R"(,"finestTicks":)" << finest << R"(,"nativeVerificationTicks":)" << main.ticks
              << R"(,"furthestGate":)" << highGate << R"(,"evaluations":)" << attempts
              << R"(,"incumbentUpdates":)" << accepted << R"(,"cascades":)" << cascades << R"(,"waves":)" << waves;
    workers.writeUsage(std::cout, seconds, cpuStart);
    if (!elites.empty()) {
      const auto& line = *elites.front();
      const auto filename = "checkpoint-" + std::to_string(count) + ".edges";
      save(line.edges, filename);
      std::cout << R"(,"edgesFile":")" << filename << R"(","raceMs":)" << line.finish.ms
                << R"(,"ticks":)" << line.edges.size() << R"(,"continuousFinishMs":)" << line.finish.continuous;
    }
    std::cout << '}' << std::endl;
  }
};

struct Edit {
  enum Kind { Move, Hold, Pulse } kind = Hold;
  int from = 0, to = 0, action = 0, order = 0;
  uint8_t mask = 0, value = 0;
  Edges events;
  int period = 0;
};

Edit mutate(const Lineage& line, int from, int to, int grid, std::mt19937& rng) {
  const int begin = std::min(to - 1, from + draw(rng, 0, (to - from - 1) / grid) * grid);
  Edit edit;
  const int family = draw(rng, 0, 5);
  edit.from = begin;
  edit.to = std::min(to, begin + draw(rng, 1, std::max(1, 16 / grid)) * grid);
  if (family < 2) {
    for (int d = 0; d < std::min(48, to - from); ++d) {
      const int tick = from + (begin - from + d) % (to - from);
      const auto& frame = line.edges[tick];
      if (frame.empty()) continue;
      edit.kind = Edit::Move;
      edit.from = tick;
      edit.order = draw(rng, 0, static_cast<int>(frame.size()) - 1);
      edit.action = frame[edit.order].action;
      for (const auto edge : frame) if (edge.action == edit.action) edit.events.push_back(edge);
      const int direction = draw(rng, 0, 1) ? 1 : -1;
      edit.to = std::clamp(tick + direction * std::min(grid, 8), from, to - 1);
      if (edit.from != edit.to) return edit;
      edit.events.clear();
      break;
    }
  }
  if (family >= 4) {
    edit.kind = Edit::Pulse;
    constexpr int verbs[] = {Forward, UseItemOrBooster, GaugeState, ReorderItems, SteerLeft, SteerRight, Drift, Reverse};
    edit.action = verbs[draw(rng, 0, 7)];
    const auto& frame = line.edges[begin];
    for (size_t i = 1; i < frame.size(); ++i)
      if (frame[i - 1].action == edit.action && frame[i].action == edit.action && frame[i - 1].down != frame[i].down) {
        edit.order = static_cast<int>(i);
        return edit;
      }
    // A pair is applied in its native order after existing events.
    edit.order = -1;
    // Repeated native taps are just a second generic mutation family. No
    // engine-state predicate participates in picking the key or its cadence.
    if (family == 5) {
      edit.period = 1 << draw(rng, 1, 5);
      edit.to = std::min(to, begin + edit.period * draw(rng, 2, 5));
    }
    return edit;
  }
  edit.kind = Edit::Hold;
  const int channel = family == 2 ? draw(rng, 0, 2) : draw(rng, 0, 4);
  edit.mask = replaceChannel(127, channel, 0) ^ 127;
  edit.value = replaceChannel(0, channel, draw(rng, 0, channel == 0 ? 3 : channel == 1 ? 2 : 1));
  return edit;
}

uint8_t actionBit(int action) {
  switch (action) {
    case SteerLeft: return L;
    case SteerRight: return R;
    case Forward: return U;
    case Reverse: return D;
    case Drift: return S;
    case UseItemOrBooster: return B;
    case GaugeState: return E;
    default: return 0;
  }
}

void setHeld(const Snapshot& state, uint8_t mask, uint8_t value, Edges& output) {
  const uint8_t current = heldKeys(state.fileHeld);
  const uint8_t changed = (current ^ value) & mask;
  for (const auto [action, member] : keyOrder) {
    const auto bit = actionBit(action);
    if (changed & bit) output.push_back({action, bool(value & bit)});
  }
}

void playEdit(const Snapshot& state, const Lineage& line, int tick, const Edit& edit, Edges& output) {
  output.clear();
  if (edit.kind == Edit::Hold && tick == edit.from) setHeld(state, edit.mask, edit.value, output);
  if (edit.kind == Edit::Hold && tick == edit.to) setHeld(state, edit.mask, line.held[tick], output);
  const auto& original = line.edges[tick];
  for (size_t i = 0; i < original.size(); ++i) {
    const auto edge = original[i];
    const bool move = edit.kind == Edit::Move && edit.from == tick && edge.action == edit.action;
    const bool override = edit.kind == Edit::Hold && tick >= edit.from && tick < edit.to &&
        (edit.mask & actionBit(edge.action));
    const bool erase = edit.kind == Edit::Pulse && tick == edit.from && edit.order > 0 &&
        (int(i) == edit.order || int(i) == edit.order - 1);
    if (!move && !override && !erase) output.push_back(edge);
  }
  if (edit.kind == Edit::Move && tick == edit.to)
    output.insert(output.end(), edit.events.begin(), edit.events.end());
  const bool repeated = edit.period && tick > edit.from && tick < edit.to &&
      (tick - edit.from) % edit.period == 0;
  if (edit.kind == Edit::Pulse && (tick == edit.from || repeated) && edit.order < 0) {
    if (edit.action == Forward) {
      output.push_back({Forward, false});
      output.push_back({Forward, true});
    } else if (edit.action == GaugeState || edit.action == UseItemOrBooster || edit.action == ReorderItems) {
      pulse(output, edit.action, false);
    } else {
      bool held = (heldKeys(state.fileHeld) & actionBit(edit.action)) != 0;
      for (const auto e : output) if (e.action == edit.action) held = e.down;
      pulse(output, edit.action, held);
    }
  }
  if (output.size() > 64) output = original;
}

void Explorer::scale(Quota& quota) {
  struct Job {
    EntryPtr parent;
    std::shared_ptr<const Lineage> tape;
    Edit mutation;
    int from, target, grid;
    bool exploratory;
    std::vector<EntryPtr> reached;
    EntryPtr finish;
    uint64_t pruned = 0;
    bool applied = false;
    bool cascaded = false;
  };
  std::vector<Job> jobs;
  const double bestTime = incumbent();
  const int batchSize = 144;
  if (regionVisits.empty()) regionVisits.resize(last);
  for (int i = 0; i < batchSize; ++i) {
    const auto tape = i % 3 ? elites.front() : elites[draw(rng, 0, static_cast<int>(elites.size()) - 1)];
    const bool exploratory = i % 3 == 0;
    // Draw across layers, and also sample near the finish to refine shorter suffixes.
    int gate = draw(rng, 0, last - 1);
    if (!exploratory && i % 4 == 1) gate = std::max(gate, draw(rng, 0, last - 1));
    EntryPtr parent = tape->gates[gate];
    unsigned taken = regionVisits[gate]++;
    if (exploratory) {
      auto* choice = frontier(gate, bestTime, 12);
      if (choice) {
        parent = choice->elite;
        taken = choice->visits++;
      }
    }
    ++visits;
    const int depth = exploratory ? (1 << std::min(3u, taken / 4)) : 1 << draw(rng, 0, 4);
    const int end = std::min(last, gate + depth);
    const int from = tape->gates[gate]->state.tick;
    const int to = tape->gates[end]->state.tick;
    if (to <= from) continue;
    const int grid = granularity(exploratory ? std::max(taken, regionVisits[gate] / 2) : taken);
    const int target = exploratory ? end : last;
    jobs.push_back({std::move(parent), tape, mutate(*tape, from, to, grid, rng), from, target, grid, exploratory,
                    {}, {}, 0, false, false});
  }
  attempts += jobs.size();
  workers.run(jobs.size(), [&](Simulator& sim, size_t i) {
    Quota::Lease lease(quota);
    auto& job = jobs[i];
    Snapshot s = job.parent->state;
    s.bind(sim.scene);
    auto chain = job.parent->path;
    int gate = gateOf(s), frame = job.from, target = job.target;
    int nextTape = frame;
    Edges edges;
    std::vector<uint8_t> block;
    auto tape = job.tape;
    for (; s.tick < MaxTicks && frame < static_cast<int>(tape->edges.size()); ++frame) {
      if (outOfTime(s, bestTime)) { ++job.pruned; break; }
      if (!lease.take()) break;
      if (job.cascaded) edges = tape->edges[frame];
      else playEdit(s, *tape, frame, job.mutation, edges);
      if ((frame == job.from && job.exploratory) || nextTape != frame) {
        Edges realigned;
        setHeld(s, 127, tape->held[frame], realigned);
        if (realigned.size() + edges.size() <= 64) edges.insert(edges.begin(), realigned.begin(), realigned.end());
      }
      nextTape = frame + 1;
      job.applied |= !std::equal(edges.begin(), edges.end(), tape->edges[frame].begin(), tape->edges[frame].end(),
                                 [](auto a, auto b) { return a.action == b.action && a.down == b.down; });
      sim.step<false>(s, edges, total);
      appendFrame(block, edges);
      if (!s.valid()) break;
      const int crossed = gateOf(s);
      if (crossed <= gate && !s.finished()) continue;
      gate = crossed;
      chain = attach(chain, std::move(block), s.tick);
      block.clear();
      auto entry = std::make_shared<Entry>(Entry{s, chain});
      if (s.finished()) { job.finish = std::move(entry); break; }
      job.reached.push_back(entry);
      if (gate >= target) {
        if (!job.exploratory || job.cascaded) break;
        const auto key = keyFor(s, geometry.query(s, total));
        const auto* prior = archive->find(gate, key);
        auto linked = prior ? prior->successor.lock() : nullptr;
        if (!linked || s.tick >= prior->elite->state.tick) break;
        // Try the recorded successor of this faster arrival's cell. Only its
        // input cursor is changed. The simulated state is never copied here.
        target = std::min(last, gate + 8);
        tape = std::move(linked);
        frame = tape->gates[gate]->state.tick - 1;
        job.cascaded = true;
      }
    }
  });
  for (auto& job : jobs) {
    prunes += job.pruned;
    if (job.applied) finest = std::min(finest, job.grid);
    cascades += job.cascaded;
    for (const auto& arrival : job.reached) insert(arrival);
    if (job.finish) accept(job.finish);
  }
}

void test() {
  Snapshot s;
  s.fileHeld.up = true;
  Edges edges;
  rawEdges(s, {uint8_t(L | R | D | S), uint8_t(TapBoost | TapExceed | TapReorder)}, edges);
  if (std::none_of(edges.begin(), edges.end(), [](auto e) { return e.action == Forward && !e.down; }) ||
      std::none_of(edges.begin(), edges.end(), [](auto e) { return e.action == Reverse && e.down; }))
    throw std::runtime_error("raw action alphabet did not allow brake and throttle release");
  std::vector<uint8_t> a, b;
  appendFrame(a, {});
  appendFrame(a, edges);
  appendFrame(b, {});
  const auto frames = unfold(attach(attach({}, a, 2), b, 3));
  if (frames.size() != 3 || frames[1].size() != edges.size() || frames[0].size() || frames[2].size())
    throw std::runtime_error("archive input DAG did not round-trip");
  Quota quota(17);
  { Quota::Lease first(quota); if (!first.take()) throw std::runtime_error("cannot reserve a tick"); }
  Quota::Lease second(quota);
  for (int i = 0; i < 16; ++i) if (!second.take()) throw std::runtime_error("reserved ticks were lost");
  if (second.take()) throw std::runtime_error("exact tick budget was exceeded");
  s.tick = 100;
  if (!outOfTime(s, 1600) || outOfTime(s, 1600.001)) throw std::runtime_error("invalid hard lower bound");
  Layers archive(2);
  auto earlier = std::make_shared<Entry>(Entry{s, {}});
  ++s.tick;
  auto later = std::make_shared<Entry>(Entry{s, {}});
  CellKey first{}, other{{0, 0, 0, 1, 0}};
  if (archive.update(0, first, later)->elite != later ||
      archive.update(0, first, earlier)->elite != earlier ||
      archive.update(0, first, later)->elite != earlier ||
      archive.update(0, other, later)->elite != later || archive.count != 2)
    throw std::runtime_error("archive conflated independent cells or preferred a slower arrival");
  if (granularity(0) != 16 || granularity(4) != 8 || granularity(12) != 4 ||
      granularity(28) != 2 || granularity(56) != 1)
    throw std::runtime_error("dyadic refinement did not reach each scale");
  Lineage tape;
  tape.held.assign(6, U);
  tape.edges.resize(6);
  tape.edges[2] = {{UseItemOrBooster, true}, {UseItemOrBooster, false}};
  Edit move{Edit::Move, 2, 3, UseItemOrBooster, 0, 0, 0, tape.edges[2]};
  playEdit(s, tape, 2, move, edges);
  if (!edges.empty()) throw std::runtime_error("pulse remained at old tick");
  playEdit(s, tape, 3, move, edges);
  if (edges.size() != 2 || !edges.front().down || edges.back().down)
    throw std::runtime_error("pulse move changed event order");
}

}  // namespace archive_scale
