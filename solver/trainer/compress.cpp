// Prunes a strategy file to the keys reachable through frequent actions:
//
//   build/compress [solver/strategies/strategy_<spec>.bin] [--min-new-rate X] [--max-passes N]
//
// With no path, the file config.h names is read. The stopping rule defaults to
// COMPRESS_MIN_NEW_RATE and COMPRESS_MAX_PASSES; everything else is a constant below.
//
// A key is kept when some path from the deal reaches it on which the distinctions are made on
// actions only:
//   - per hand: the hand at the key played each of its seat's actions at least
//     COMPRESS_THRESHOLD often, and their product (the chance this hand takes the line) stays
//     at or above COMPRESS_HAND_FLOOR. A line only a few hands take, such as raising only AA
//     and KK, passes.
//   - per seat: the seat's line, the share of all its hands that would take its whole
//     sequence of actions (the sum over combos of each one's product of frequencies, divided
//     by the combos dealt), stays at or above COMPRESS_LINE_FLOOR. The action that takes a
//     seat under it ends the hand: a line many unusual actions deep is cut, a tight one is not.
// How rare the cards are plays no part: boards are balanced by class (below), and every hand
// cluster a live hand holds is kept. The survivors are written, in their original order and byte
// for byte, to strategy_<spec number><COMPRESS_TAG>.bin (config.h) beside the input. That
// name must not exist yet, and the input is never modified.
//
// Hole cards are not dealt. The action half of a key never reads them, so one action tree
// carries every seat's range: per combo, the product of the frequencies of that seat's own
// actions so far, and whether the combo is still live under the per-hand rule. At a decision
// the acting seat's combos are grouped by the card half of their key (preflop class, or
// postflop hand cluster), each group's key is looked up once, the live groups' keys are
// marked, and an option is followed when a live hand plays it often enough and the seat's
// line stays above the floor.
// Card removal between seats is ignored, so a key that needs two seats to hold clashing
// cards can be kept: a superset, never a loss.
//
// Preflop holds no chance, so it is walked once, in full, and every action path that reaches
// the flop is recorded. Boards are then sampled in passes: each pass gives every flop path
// one board, whose class rotates through every board class of every street (flop, turn and
// river classes alike, so rare classes come up as often as common ones); the board within
// the class, and the streets after it, are drawn uniformly. Combos that clash with the board
// leave the ranges, the path is replayed under them, and the postflop tree is expanded in
// full. Passes stop when one finds fewer than --min-new-rate new keys per flop path, or after
// --max-passes. The output depends on the file, these options and the constants, not on
// the thread count.
//
// Legality is recomputed with getOptions(): a file trained with USE_BASE's prune stored
// nothing about it, so its policies here would differ slightly from training's.
//
// Memory: a read only mapping of the file (page cache), a 64-bit slot index at a load of at
// most COMPRESS_MAX_LOAD, one bit per record, and about 210 MB of boards listed by class.
// Build from the repo root:
//
//   clang++ -std=c++2b -O2 -I. -o build/compress solver/trainer/compress.cpp

#include "solver/trainer/config.h"
#include "solver/trainer/engine.h"
#include "solver/trainer/strategyTable.h"

#include <fcntl.h>
#include <unistd.h>

// An option is followed only for the hands that play it at least this often.
constexpr double COMPRESS_THRESHOLD = 0.05;
// The least chance that one hand, holding its cards, takes its seat's whole line: the product
// of its own frequencies (1 in 10,000).
constexpr double COMPRESS_HAND_FLOOR = 0.0005;
// The least share of a seat's hands that would take its whole line (1 in 10,000). The line is
// the average of the hands' products over the combos dealt, so a line at or above this floor
// always has a hand at or above COMPRESS_HAND_FLOOR while the two are equal.
constexpr double COMPRESS_LINE_FLOOR = 0.0005;
// Seeds the board draws and the order board classes rotate in.
constexpr uint64_t COMPRESS_SEED = 15;
// Preflop is split into subtrees at this decision depth, one task each, for the threads.
constexpr size_t COMPRESS_PREFLOP_SPLIT_DEPTH = 4;
// Flop paths a worker claims at a time.
constexpr uint64_t COMPRESS_CHUNK_PATHS = 1ULL << 6;
// Default --min-new-rate: stop after a pass that finds fewer new keys than this per flop path.
constexpr double COMPRESS_MIN_NEW_RATE = 0.0005;
// Default --max-passes: stop after this many passes whatever the rate.
constexpr uint64_t COMPRESS_MAX_PASSES = 25000;
// The index's largest load factor.
constexpr double COMPRESS_MAX_LOAD = 0.8;

static_assert(COMPRESS_THRESHOLD > 0 && COMPRESS_THRESHOLD <= 1);

// A read only mapping of the strategy file.
struct MappedStrategy {
    const uint8_t* data = nullptr;
    uint64_t bytes = 0;
    uint64_t count = 0;

    void open(const std::string& path) {
        bytes = fileSize(path);
        if (bytes < STRATEGY_HEADER_BYTES) {
            throw std::runtime_error(path + " is truncated");
        }
        {
            std::ifstream file = openRead(path);
            readExact(file, &count, sizeof(count), path);
        }
        if (bytes != STRATEGY_HEADER_BYTES + count * STRATEGY_RECORD_BYTES) {
            throw std::runtime_error(path + " is not " + std::to_string(count) + " records of "
                + std::to_string(STRATEGY_RECORD_BYTES) + " bytes");
        }
        if (count >= 0xFFFFFFFFULL) {
            throw std::runtime_error(path + " has too many records for a 32 bit index");
        }
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            throw std::runtime_error("failed to open " + path + " for mapping");
        }
        void* address = ::mmap(nullptr, size_t(bytes), PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (address == MAP_FAILED) {
            throw std::runtime_error("failed to map " + path);
        }
        data = static_cast<const uint8_t*>(address);
    }

    void advise(int advice) const {
        ::madvise(const_cast<uint8_t*>(data), size_t(bytes), advice);
    }

    const uint8_t* record(uint64_t index) const {
        return data + STRATEGY_HEADER_BYTES + index * STRATEGY_RECORD_BYTES;
    }

    uint64_t key(uint64_t index) const {
        uint64_t key;
        std::memcpy(&key, record(index), sizeof(key));
        return key;
    }

    ~MappedStrategy() {
        if (data != nullptr) {
            ::munmap(const_cast<uint8_t*>(data), size_t(bytes));
        }
    }
};

// Open addressed key -> record index over the mapping. A slot is 0 (empty) or
// (tag << 32) | (index + 1), the tag being mix64's low 32 bits with bit 31 set, as in
// StrategyTable, so a probe reads the file only on a tag match.
struct StrategyIndex {
    std::atomic<uint64_t>* slots = nullptr;
    uint64_t slotBits = 0;
    uint64_t mask = 0;
    const MappedStrategy* file = nullptr;

    static uint64_t tagOf(uint64_t hash) { return (hash & 0xFFFFFFFFULL) | 0x80000000ULL; }

    void build(const MappedStrategy& strategy, unsigned threads, std::atomic<uint64_t>& duplicates) {
        file = &strategy;
        slotBits = 4;
        while (double(strategy.count) > COMPRESS_MAX_LOAD * double(1ULL << slotBits)) {
            slotBits++;
        }
        mask = (1ULL << slotBits) - 1;
        void* p = ::mmap(nullptr, size_t(1ULL << slotBits) * sizeof(uint64_t),
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            throw std::runtime_error("mmap failed for the index");
        }
        slots = reinterpret_cast<std::atomic<uint64_t>*>(p);

        strategy.advise(MADV_SEQUENTIAL);
        std::vector<std::thread> pool;
        const uint64_t per = (strategy.count + threads - 1) / threads;
        for (unsigned t = 0; t < threads; t++) {
            pool.emplace_back([&, t] {
                const uint64_t begin = std::min(strategy.count, per * t);
                const uint64_t end = std::min(strategy.count, begin + per);
                for (uint64_t r = begin; r < end; r++) {
                    if (!insert(strategy.key(r), r)) {
                        duplicates.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto& thread : pool) {
            thread.join();
        }
        strategy.advise(MADV_RANDOM);
    }

    // False when the key is already indexed (the first insert keeps the slot).
    bool insert(uint64_t key, uint64_t index) {
        const uint64_t hash = mix64(key);
        const uint64_t word = tagOf(hash) << 32 | (index + 1);
        for (uint64_t i = hash >> (64 - slotBits); ; i = (i + 1) & mask) {
            uint64_t current = slots[i].load(std::memory_order_relaxed);
            while (current == 0) {
                if (slots[i].compare_exchange_weak(current, word, std::memory_order_relaxed)) {
                    return true;
                }
            }
            if ((current >> 32) == (word >> 32)
                    && file->key((current & 0xFFFFFFFFULL) - 1) == key) {
                return false;
            }
        }
    }

    // The record index, or -1 when the file does not hold the key.
    int64_t find(uint64_t key) const {
        const uint64_t hash = mix64(key);
        const uint64_t tag = tagOf(hash);
        for (uint64_t i = hash >> (64 - slotBits); ; i = (i + 1) & mask) {
            const uint64_t current = slots[i].load(std::memory_order_relaxed);
            if (current == 0) {
                return -1;
            }
            if ((current >> 32) == tag) {
                const uint64_t index = (current & 0xFFFFFFFFULL) - 1;
                if (file->key(index) == key) {
                    return int64_t(index);
                }
            }
        }
    }

    ~StrategyIndex() {
        if (slots != nullptr) {
            ::munmap(slots, size_t(1ULL << slotBits) * sizeof(uint64_t));
        }
    }
};

// splitmix64: a small deterministic generator, seeded per draw so results do not depend on
// which thread made them.
struct SplitMix {
    uint64_t state;
    uint64_t next() { return mix64(state += 0x9E3779B97F4A7C15ULL); }
    // Uniform in [0, n).
    uint64_t below(uint64_t n) { return uint64_t((unsigned __int128)next() * n >> 64); }
};

using Board = std::array<int, 5>;

// The board index the engine reads its class at: Engine::getBoardIndex() for round 1..3.
static uint32_t boardIndex(const Board& board, int round) {
    uint32_t index = 0;
    for (int x = 0; x < board[0]; ++x) {
        index += Engine::binomials[51 - x][2];
    }
    for (int x = board[0] + 1; x < board[1]; ++x) {
        index += 51 - x;
    }
    index += board[2] - board[1] - 1;
    index *= 2757;
    if (round >= 2) {
        index += 1 + board[3] * 53;
    }
    if (round >= 3) {
        index += 1 + board[4];
    }
    return index;
}

// Every flop, turn and river of the metas stage's board class table, listed by class, so a
// board can be drawn uniformly from any one class. Boards are packed six bits a card, the
// flop sorted as the engine sorts it, the turn and river in the order they come.
struct BoardSampler {
    std::vector<uint32_t> offsets;  // per class id, into boards; offsets[id + 1] ends it
    std::vector<uint32_t> boards;
    std::vector<uint8_t> street;    // per class id: 1 flop, 2 turn, 3 river, 0 unused
    std::vector<uint16_t> classes;  // every class in use, in a fixed shuffled order
    std::array<uint64_t, 4> perStreet = {0, 0, 0, 0};

    template <typename Visit>
    static void forEachBoard(Visit&& visit) {
        for (int a = 0; a < 52; a++) {
            for (int b = a + 1; b < 52; b++) {
                for (int c = b + 1; c < 52; c++) {
                    Board board = {a, b, c, 0, 0};
                    visit(board, 1);
                    for (int t = 0; t < 52; t++) {
                        if (t == a || t == b || t == c) {
                            continue;
                        }
                        board[3] = t;
                        visit(board, 2);
                        for (int r = 0; r < 52; r++) {
                            if (r == a || r == b || r == c || r == t) {
                                continue;
                            }
                            board[4] = r;
                            visit(board, 3);
                        }
                    }
                }
            }
        }
    }

    void build() {
        const std::vector<uint16_t>& table = Engine::boardClassTables[METAS_STAGE];
        uint32_t ids = 0;
        for (uint16_t id : table) {
            ids = std::max(ids, uint32_t(id) + 1);
        }
        std::vector<uint32_t> counts(ids, 0);
        street.assign(ids, 0);
        forEachBoard([&](const Board& board, int round) {
            const uint16_t id = table[boardIndex(board, round)];
            if (street[id] != 0 && street[id] != round) {
                throw std::runtime_error("board class " + std::to_string(id)
                    + " occurs on two streets");
            }
            street[id] = uint8_t(round);
            counts[id]++;
        });
        offsets.assign(ids + 1, 0);
        for (uint32_t id = 0; id < ids; id++) {
            offsets[id + 1] = offsets[id] + counts[id];
            if (counts[id] > 0) {
                classes.push_back(uint16_t(id));
                perStreet[street[id]]++;
            }
        }
        boards.resize(offsets[ids]);
        std::vector<uint32_t> fill(offsets.begin(), offsets.end() - 1);
        forEachBoard([&](const Board& board, int round) {
            const uint16_t id = table[boardIndex(board, round)];
            uint32_t packed = 0;
            for (int i = 0; i < round + 2; i++) {
                packed |= uint32_t(board[i]) << (6 * i);
            }
            boards[fill[id]++] = packed;
        });
        SplitMix rng{mix64(COMPRESS_SEED)};
        for (size_t i = classes.size(); i > 1; i--) {
            std::swap(classes[i - 1], classes[rng.below(i)]);
        }
    }

    // A board of class id, uniform within it, its later streets uniform over the rest.
    Board draw(uint16_t id, SplitMix& rng) const {
        const uint32_t begin = offsets[id];
        const uint32_t packed = boards[begin + rng.below(offsets[id + 1] - begin)];
        Board board;
        uint64_t used = 0;
        const int known = street[id] + 2;
        for (int i = 0; i < known; i++) {
            board[i] = int(packed >> (6 * i) & 63);
            used |= 1ULL << board[i];
        }
        for (int i = known; i < 5; i++) {
            int card;
            do {
                card = int(rng.below(52));
            } while (used >> card & 1);
            board[i] = card;
            used |= 1ULL << card;
        }
        return board;
    }
};

// A seat's range. weight: per combo, the product of the frequencies of the seat's own actions
// so far, whatever they were (0 for a combo that clashes with the board, or that met a key
// missing from the file); the seat's line is sum(weight) / the combos dealt. live: the combo
// played each of those actions at least COMPRESS_THRESHOLD often and its weight is at or above
// COMPRESS_HAND_FLOOR. Only live combos' keys are marked.
struct Range {
    std::array<float, COMBO_COUNT> weight;
    std::array<bool, COMBO_COUNT> live;
};

struct Ranges {
    std::array<const Range*, PLAYER_COUNT> range;
    // The combos dealt to a seat: those that do not clash with the board.
    double dealt = 0;

    void reset(const Range* initial, double combos) {
        range.fill(initial);
        dealt = combos;
    }
};

// Groups are the card half of a key: the preflop class (0..168) or the postflop hand
// cluster (0..63). Combos of one group share a key at a decision.
constexpr int GROUP_LIMIT = 169;
constexpr uint8_t NO_GROUP = 255;

// The cards a hand is played on: each combo's group per street, and the board field of
// each postflop street's meta.
struct Streets {
    std::array<std::array<uint8_t, COMBO_COUNT>, 4> group;
    std::array<uint64_t, 4> boardField = {0, 0, 0, 0};

    uint64_t meta(int round, int group) const {
        return round == 0 ? uint64_t(group)
            : boardField[round] | uint64_t(group) << BOARD_CLASS_BITS;
    }
};

struct Stats {
    uint64_t nodes = 0;
    uint64_t newKeys = 0;
    uint64_t misses = 0;
    uint64_t cuts = 0;
    uint64_t infeasible = 0;

    void add(const Stats& other) {
        nodes += other.nodes;
        newKeys += other.newKeys;
        misses += other.misses;
        cuts += other.cuts;
        infeasible += other.infeasible;
    }
};

// One decision's working memory, kept per depth so deep trees stay off the thread stack.
struct Frame {
    Engine branch;
    std::array<bool, 5> options;
    // Per group: 0 not in the range, 1 found (policy valid), 2 missing from the file.
    std::array<uint8_t, GROUP_LIMIT> state;
    // Per group: some live combo is in it.
    std::array<bool, GROUP_LIMIT> live;
    std::array<std::array<double, 5>, GROUP_LIMIT> policy;
    Range child;
};

// A thread's state.
struct Walker {
    std::vector<std::unique_ptr<Frame>> frames;
    HandClusterer clusterer;
    Stats stats;
    std::vector<uint8_t> path;
    // Preflop: the subtrees split off at COMPRESS_PREFLOP_SPLIT_DEPTH, and the paths that
    // reach the flop.
    std::vector<std::vector<uint8_t>> tasks;
    std::vector<std::vector<uint8_t>> flopPaths;
    Streets streets;
    Range initial;
    double initialCombos = 0;

    Frame& frame(size_t depth) {
        while (frames.size() <= depth) {
            frames.push_back(std::make_unique<Frame>());
        }
        return *frames[depth];
    }
};

enum class Mode { SPLIT, PREFLOP, POSTFLOP };

struct Compressor {
    const MappedStrategy& strategy;
    const StrategyIndex& index;
    const unsigned threads;
    const double minNewRate;
    const uint64_t maxPasses;
    // One bit per record: reached by an above-threshold path.
    std::vector<std::atomic<uint64_t>> reached;
    BoardSampler sampler;
    Engine dealt;
    std::array<std::array<int, 2>, COMBO_COUNT> comboCards;
    // The flop paths, sorted, packed back to back: path i is flopBytes[flopStart[i]..[i + 1]).
    std::vector<uint8_t> flopBytes;
    std::vector<uint64_t> flopStart;

    std::atomic<uint64_t> totalNew{0};
    std::mutex printMutex;

    Compressor(const MappedStrategy& strategy, const StrategyIndex& index, unsigned threads,
            double minNewRate, uint64_t maxPasses)
        : strategy(strategy), index(index), threads(threads), minNewRate(minNewRate),
          maxPasses(maxPasses), reached((strategy.count + 63) / 64) {
        for (int i = 0; i < 52; i++) {
            for (int j = i + 1; j < 52; j++) {
                comboCards[holePairIndex(i, j)] = {i, j};
            }
        }
        // The hole cards deal() gives are never read: keys take their card half from the
        // ranges, and no showdown is played.
        dealt.deal();
    }

    uint64_t keptCount() const { return totalNew.load(std::memory_order_relaxed); }

    uint64_t flopPathCount() const { return flopStart.empty() ? 0 : flopStart.size() - 1; }

    // Plays option and runs the hand on to its next decision, as Explorer::advance does,
    // without a showdown or meta state: payouts are not needed, and metas come from Streets.
    enum class Step { SAME_STREET, NEW_STREET, OVER };
    static Step advance(Engine& engine, int option) {
        if (engine.play(option)) {
            return Step::SAME_STREET;
        }
        return engine.beginNewRound() ? Step::NEW_STREET : Step::OVER;
    }

    // Looks up the key of every group in the acting seat's range, marks the live groups' keys
    // reached, and fills each found group's policy, as Explorer::nodePolicy and the server
    // compute it. Every weighted group needs a policy, for the seat's line.
    void decide(Walker& walker, Engine& engine, const Ranges& ranges, Frame& frame, bool count) {
        engine.setActionState(MEMORY_STAGE);
        // setActionState() wrote spr and cpr, which getOptions() reads.
        frame.options = engine.getOptions();
        const uint64_t action = engine.getActionState(MEMORY_STAGE);
        const int round = engine.round;
        const Range& range = *ranges.range[engine.action];
        const auto& groups = walker.streets.group[round];
        frame.state.fill(0);
        frame.live.fill(false);
        for (int c = 0; c < COMBO_COUNT; c++) {
            if (range.weight[c] > 0) {
                frame.state[groups[c]] = 1;
                frame.live[groups[c]] = frame.live[groups[c]] || range.live[c];
            }
        }
        const double temperature = invTemp(round);
        for (int g = 0; g < GROUP_LIMIT; g++) {
            if (frame.state[g] == 0) {
                continue;
            }
            const uint64_t key = action | walker.streets.meta(round, g) << ACTION_STATE_BITS;
            const int64_t found = index.find(key);
            if (found < 0) {
                // Training never kept this state, so these combos have no policy to follow.
                frame.state[g] = 2;
                walker.stats.misses += count && frame.live[g];
                continue;
            }
            if (frame.live[g]) {
                const uint64_t bit = 1ULL << (uint64_t(found) & 63);
                if (!(reached[uint64_t(found) >> 6].fetch_or(bit, std::memory_order_relaxed) & bit)) {
                    walker.stats.newKeys++;
                }
            }
            std::array<int16_t, 4> codes;
            std::memcpy(codes.data(), strategy.record(uint64_t(found)) + 8, sizeof(codes));
            double sum = 0;
            for (int j = 0; j < 5; j++) {
                double draw = 0;
                if (frame.options[j]) {
                    // Fold's weight is the exact 0; the others are the file's codes.
                    const double w = j == 0 ? 0.0 : decodeWeight(codes[j - 1]);
                    draw = std::exp(std::clamp(temperature * w, -443.0, 443.0));
                }
                frame.policy[g][j] = draw;
                sum += draw;
            }
            for (int j = 0; j < 5; j++) {
                frame.policy[g][j] /= sum;
            }
        }
    }

    // The acting seat's range after it plays option, into out. Every weighted combo with a
    // policy carries on weighted by its frequency; a live combo stays live if it plays option at
    // least COMPRESS_THRESHOLD often and its weight stays at or above COMPRESS_HAND_FLOOR.
    // The option is followed when some combo stays live and the seat's line, sum(weight) /
    // dealt, stays at or above COMPRESS_LINE_FLOOR. False when it is not; cut is then set if
    // a hand played it often enough but the floor (its own, or the line's) ended it.
    static bool narrow(const Range& range, double dealt, const std::array<uint8_t, COMBO_COUNT>& groups,
            const Frame& frame, int option, Range& out, bool& cut) {
        cut = false;
        double share = 0;
        bool any = false;
        bool floored = false;
        for (int c = 0; c < COMBO_COUNT; c++) {
            out.weight[c] = 0;
            out.live[c] = false;
            if (range.weight[c] <= 0 || frame.state[groups[c]] != 1) {
                continue;
            }
            const double frequency = frame.policy[groups[c]][option];
            const double weight = double(range.weight[c]) * frequency;
            out.weight[c] = float(weight);
            share += weight;
            if (!range.live[c] || frequency < COMPRESS_THRESHOLD) {
                continue;
            }
            if (weight < COMPRESS_HAND_FLOOR) {
                floored = true;
                continue;
            }
            out.live[c] = true;
            any = true;
        }
        if (!any) {
            cut = floored;
            return false;
        }
        if (share < COMPRESS_LINE_FLOOR * dealt) {
            cut = true;
            return false;
        }
        return true;
    }

    // Marks the keys at this decision and expands every option narrow() follows.
    // SPLIT stops at COMPRESS_PREFLOP_SPLIT_DEPTH and records the subtree as a task; SPLIT and
    // PREFLOP record each path that reaches the flop; POSTFLOP runs to the end of the hand.
    void expand(Walker& walker, Engine& engine, const Ranges& ranges, size_t depth, Mode mode) {
        walker.stats.nodes++;
        Frame& frame = walker.frame(depth);
        decide(walker, engine, ranges, frame, true);
        const int seat = engine.action;
        const auto& groups = walker.streets.group[engine.round];
        for (int j = 0; j < 5; j++) {
            if (!frame.options[j]) {
                continue;
            }
            bool cut = false;
            if (!narrow(*ranges.range[seat], ranges.dealt, groups, frame, j, frame.child, cut)) {
                walker.stats.cuts += cut;
                continue;
            }
            frame.branch = engine;
            Ranges next = ranges;
            next.range[seat] = &frame.child;
            const Step step = advance(frame.branch, j);
            if (mode == Mode::POSTFLOP) {
                if (step != Step::OVER) {
                    expand(walker, frame.branch, next, depth + 1, mode);
                }
                continue;
            }
            walker.path.push_back(uint8_t(j));
            if (step == Step::NEW_STREET) {
                walker.flopPaths.push_back(walker.path);
            } else if (step == Step::SAME_STREET) {
                if (mode == Mode::SPLIT && depth + 1 == COMPRESS_PREFLOP_SPLIT_DEPTH) {
                    walker.tasks.push_back(walker.path);
                } else {
                    expand(walker, frame.branch, next, depth + 1, mode);
                }
            }
            walker.path.pop_back();
        }
    }

    // Plays path from the deal under the walker's streets and initial range, narrowing each
    // actor's range as expand() would, into engine and ranges. False when some step is not
    // followed under these cards. Frames 0..path.size() - 1 hold the narrowed ranges after.
    bool replay(Walker& walker, const uint8_t* path, size_t length, Engine& engine, Ranges& ranges) {
        engine = dealt;
        ranges.reset(&walker.initial, walker.initialCombos);
        for (size_t k = 0; k < length; k++) {
            Frame& frame = walker.frame(k);
            decide(walker, engine, ranges, frame, false);
            const int seat = engine.action;
            const int option = path[k];
            bool cut = false;
            if (!frame.options[option] || !narrow(*ranges.range[seat], ranges.dealt,
                    walker.streets.group[engine.round], frame, option, frame.child, cut)) {
                return false;
            }
            ranges.range[seat] = &frame.child;
            if (advance(engine, option) == Step::OVER) {
                throw std::runtime_error("a recorded path ends before its last step");
            }
        }
        return true;
    }

    // Preflop ranges hold every combo and group by the 169 classes.
    void preflopStreets(Walker& walker) const {
        walker.initial.weight.fill(1.0f);
        walker.initial.live.fill(true);
        walker.initialCombos = COMBO_COUNT;
        for (int c = 0; c < COMBO_COUNT; c++) {
            walker.streets.group[0][c] = uint8_t(Engine::preflopHandClasses[c]);
        }
    }

    // The board's streets: combos that clash with any of its cards leave every range, and
    // the rest take their class preflop and their hand cluster on each later street.
    void boardStreets(Walker& walker, const Board& board) const {
        uint64_t used = 0;
        for (int card : board) {
            used |= 1ULL << card;
        }
        Streets& streets = walker.streets;
        walker.initialCombos = 0;
        for (int c = 0; c < COMBO_COUNT; c++) {
            const auto& cards = comboCards[c];
            const bool clash = (used >> cards[0] & 1) || (used >> cards[1] & 1);
            walker.initial.weight[c] = clash ? 0.0f : 1.0f;
            walker.initial.live[c] = !clash;
            walker.initialCombos += !clash;
            streets.group[0][c] = clash ? NO_GROUP : uint8_t(Engine::preflopHandClasses[c]);
        }
        const auto& table = Engine::boardClassTables[METAS_STAGE];
        const auto& metas = Engine::handMetas[METAS_STAGE];
        for (int round = 1; round <= 3; round++) {
            const uint16_t boardClass = table[boardIndex(board, round)];
            streets.boardField[round] = uint64_t(boardClass) + 169;
            for (int c = 0; c < COMBO_COUNT; c++) {
                if (!walker.initial.live[c]) {
                    streets.group[round][c] = NO_GROUP;
                    continue;
                }
                const uint32_t handClass = walker.clusterer.classifyHand(board, comboCards[c], round);
                streets.group[round][c] = metas.at(uint64_t(boardClass) | uint64_t(handClass) << 16);
            }
        }
    }

    template <typename Work>
    void parallel(Work&& work) {
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < threads; t++) {
            pool.emplace_back([&, t] {
                try {
                    work(t);
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lock(printMutex);
                    std::cerr << "worker " << t << " failed: " << e.what() << std::endl;
                    std::_Exit(1);
                }
            });
        }
        for (auto& thread : pool) {
            thread.join();
        }
    }

    // Walks preflop in full and records every path that reaches the flop.
    void runPreflop() {
        const auto start = std::chrono::steady_clock::now();
        Walker root;
        preflopStreets(root);
        Engine engine = dealt;
        Ranges ranges;
        ranges.reset(&root.initial, root.initialCombos);
        expand(root, engine, ranges, 0, Mode::SPLIT);
        Stats stats = root.stats;
        std::vector<std::vector<uint8_t>> paths = std::move(root.flopPaths);
        const std::vector<std::vector<uint8_t>>& tasks = root.tasks;

        std::atomic<size_t> nextTask{0};
        std::vector<Walker> walkers(threads);
        parallel([&](unsigned t) {
            Walker& walker = walkers[t];
            preflopStreets(walker);
            Engine at;
            Ranges taskRanges;
            for (size_t i; (i = nextTask.fetch_add(1, std::memory_order_relaxed)) < tasks.size(); ) {
                if (!replay(walker, tasks[i].data(), tasks[i].size(), at, taskRanges)) {
                    throw std::runtime_error("a preflop task does not replay");
                }
                walker.path = tasks[i];
                expand(walker, at, taskRanges, tasks[i].size(), Mode::PREFLOP);
            }
        });
        for (Walker& walker : walkers) {
            stats.add(walker.stats);
            for (auto& path : walker.flopPaths) {
                paths.push_back(std::move(path));
            }
        }
        // Sorted, so pass i gives path k the same board whatever thread found it.
        std::sort(paths.begin(), paths.end());
        flopStart.push_back(0);
        for (const auto& path : paths) {
            flopBytes.insert(flopBytes.end(), path.begin(), path.end());
            flopStart.push_back(flopBytes.size());
        }
        totalNew.fetch_add(stats.newKeys, std::memory_order_relaxed);
        std::cout << std::fixed << std::setprecision(1)
                  << "Preflop: " << stats.nodes << " decisions, " << tasks.size() << " tasks, "
                  << stats.newKeys << " keys, " << flopPathCount() << " flop paths, "
                  << stats.misses << " misses, " << stats.cuts << " cuts in "
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()
                  << " s" << std::endl;
    }

    // Passes over the flop paths, one board each, until a pass finds too few new keys.
    void runPostflop() {
        const uint64_t paths = flopPathCount();
        if (paths == 0) {
            return;
        }
        const uint64_t classCount = sampler.classes.size();
        std::vector<Walker> walkers(threads);
        for (uint64_t pass = 0; pass < maxPasses; pass++) {
            const auto start = std::chrono::steady_clock::now();
            std::atomic<uint64_t> nextChunk{0};
            for (Walker& walker : walkers) {
                walker.stats = Stats();
            }
            parallel([&](unsigned t) {
                Walker& walker = walkers[t];
                Engine engine;
                Ranges ranges;
                for (uint64_t chunk; (chunk = nextChunk.fetch_add(1, std::memory_order_relaxed))
                        * COMPRESS_CHUNK_PATHS < paths; ) {
                    const uint64_t end = std::min(paths, (chunk + 1) * COMPRESS_CHUNK_PATHS);
                    for (uint64_t p = chunk * COMPRESS_CHUNK_PATHS; p < end; p++) {
                        SplitMix rng{mix64(COMPRESS_SEED ^ mix64(pass * paths + p))};
                        const uint16_t id = sampler.classes[(p + pass) % classCount];
                        boardStreets(walker, sampler.draw(id, rng));
                        const uint64_t begin = flopStart[p];
                        const size_t length = size_t(flopStart[p + 1] - begin);
                        if (!replay(walker, flopBytes.data() + begin, length, engine, ranges)) {
                            walker.stats.infeasible++;
                            continue;
                        }
                        expand(walker, engine, ranges, length, Mode::POSTFLOP);
                    }
                }
            });
            Stats stats;
            for (const Walker& walker : walkers) {
                stats.add(walker.stats);
            }
            const uint64_t kept = totalNew.fetch_add(stats.newKeys, std::memory_order_relaxed)
                + stats.newKeys;
            const double seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            const double rate = double(stats.newKeys) / double(paths);
            std::cout << std::fixed << std::setprecision(3)
                      << "Pass " << pass + 1
                      << "  Kept: " << kept << " (" << 100.0 * double(kept) / double(strategy.count) << "%)"
                      << "  New: " << stats.newKeys
                      << std::setprecision(4) << "  New/path: " << rate
                      << std::setprecision(1)
                      << "  Nodes/path: " << double(stats.nodes) / double(paths)
                      << "  Infeasible: " << stats.infeasible
                      << "  Misses: " << stats.misses
                      << "  Cuts: " << stats.cuts
                      << "  Paths/s: " << double(paths) / std::max(seconds, 1e-9)
                      << std::endl;
            if (rate < minNewRate) {
                std::cout << "Stopping: under " << minNewRate << " new keys per flop path"
                          << std::endl;
                return;
            }
        }
        std::cout << "Stopping: " << maxPasses << " passes" << std::endl;
    }

    // Copies the reached records, in file order and byte for byte, to path.
    void write(const std::string& path) {
        strategy.advise(MADV_SEQUENTIAL);
        uint64_t kept = 0;
        for (const auto& word : reached) {
            kept += uint64_t(std::popcount(word.load(std::memory_order_relaxed)));
        }
        CheckedWriter writer(path);
        writer.write(&kept, sizeof(kept));
        uint64_t written = 0;
        for (uint64_t r = 0; r < strategy.count; r++) {
            if (reached[r >> 6].load(std::memory_order_relaxed) >> (r & 63) & 1) {
                writer.write(strategy.record(r), STRATEGY_RECORD_BYTES);
                written++;
            }
        }
        if (written != kept) {
            throw std::runtime_error("wrote " + std::to_string(written) + " records, expected "
                + std::to_string(kept));
        }
        writer.commit();
    }
};

// strategy_<spec number><tag>.bin -> strategy_<spec number><COMPRESS_TAG>.bin in the same
// folder. Refuses a name that already exists, so neither the input nor a trained strategy
// that happens to carry COMPRESS_TAG can be overwritten.
static std::string compressedPath(const std::string& path) {
    const std::filesystem::path output = std::filesystem::path(path).parent_path()
        / ("strategy_" + trainerSpec(METAS_STAGE, MEMORY_STAGE, COMPRESS_TAG) + ".bin");
    if (std::filesystem::exists(output)) {
        throw std::runtime_error(output.string() + " already exists (the input, or an earlier "
            "output): delete it or choose another COMPRESS_TAG in config.h");
    }
    return output.string();
}

// Keys depend on the players, stack, ante and both stages, which config.h fixes at compile
// time, so a file trained at other settings would find nothing and be emptied.
static void checkSpec(const std::string& path) {
    const std::string name = std::filesystem::path(path).filename().string();
    const std::string expected = "strategy_" + trainerSpecNumber(METAS_STAGE, MEMORY_STAGE);
    if (name.rfind(expected, 0) != 0 || name.size() <= expected.size()
            || !std::isalpha(static_cast<unsigned char>(name[expected.size()]))) {
        throw std::runtime_error(name + " was not trained at config.h's settings (expected "
            + expected + "<tag>...): set PLAYER_COUNT, CHIP_COUNT, ANTE, METAS_STAGE and "
            "MEMORY_STAGE to match it and rebuild");
    }
}

int main(int argc, char** argv) {
    try {
        const std::string usage =
            "usage: compress [strategy_<spec>.bin] [--min-new-rate X] [--max-passes N]";
        std::string path;
        double minNewRate = COMPRESS_MIN_NEW_RATE;
        uint64_t maxPasses = COMPRESS_MAX_PASSES;
        for (int i = 1; i < argc; i++) {
            const std::string arg = argv[i];
            if (arg == "--min-new-rate" || arg == "--max-passes") {
                if (i + 1 >= argc) {
                    throw std::runtime_error(arg + " needs a value\n" + usage);
                }
                const std::string value = argv[++i];
                size_t used = 0;
                bool valid = false;
                try {
                    if (arg == "--min-new-rate") {
                        minNewRate = std::stod(value, &used);
                        valid = used == value.size() && minNewRate >= 0;
                    } else if (!value.empty() && value[0] != '-') {
                        maxPasses = std::stoull(value, &used);
                        valid = used == value.size() && maxPasses > 0;
                    }
                } catch (const std::logic_error&) {
                    // stod / stoull found no number, or one out of range.
                }
                if (!valid) {
                    throw std::runtime_error(arg == "--min-new-rate"
                        ? "--min-new-rate must be a number >= 0"
                        : "--max-passes must be a positive integer");
                }
            } else if (arg.rfind("--", 0) == 0 || !path.empty()) {
                throw std::runtime_error("unrecognised argument " + arg + "\n" + usage);
            } else {
                path = arg;
            }
        }
        if (path.empty()) {
            path = "solver/strategies/strategy_"
                + trainerSpec(METAS_STAGE, MEMORY_STAGE, STRATEGY_TAG) + ".bin";
        }
        checkSpec(path);
        const std::string output = compressedPath(path);

        unsigned threads = std::thread::hardware_concurrency();
        if (const char* override = std::getenv("FIREFLY_THREADS")) {
            threads = unsigned(std::strtoul(override, nullptr, 10));
        }
        threads = std::max(threads, 1u);

        std::cout << "Input: " << path << "\nOutput: " << output
                  << "\nThreshold: " << COMPRESS_THRESHOLD << " (hand floor " << COMPRESS_HAND_FLOOR
                  << ", line floor " << COMPRESS_LINE_FLOOR << ")\nMin new rate: " << minNewRate << " per flop path\nMax passes: " << maxPasses
                  << "\nThreads: " << threads << std::endl;

        Engine::loadTables();
        Engine::requireStages(1u << METAS_STAGE);

        MappedStrategy strategy;
        strategy.open(path);
        std::cout << "Records: " << strategy.count << std::endl;

        const auto indexStart = std::chrono::steady_clock::now();
        StrategyIndex index;
        std::atomic<uint64_t> duplicates{0};
        index.build(strategy, threads, duplicates);
        std::cout << "Index: 2^" << index.slotBits << " slots ("
                  << double(1ULL << index.slotBits) * 8 / double(1ULL << 30) << " GB) in "
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - indexStart).count()
                  << " s" << std::endl;
        if (duplicates.load() > 0) {
            std::cout << "Warning: " << duplicates.load()
                      << " duplicate keys; only the first record of each can be kept" << std::endl;
        }

        Compressor compressor(strategy, index, threads, minNewRate, maxPasses);
        const auto samplerStart = std::chrono::steady_clock::now();
        compressor.sampler.build();
        std::cout << "Board classes: " << compressor.sampler.perStreet[1] << " flop, "
                  << compressor.sampler.perStreet[2] << " turn, " << compressor.sampler.perStreet[3]
                  << " river; " << compressor.sampler.boards.size() << " boards listed in "
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - samplerStart).count()
                  << " s" << std::endl;

        compressor.runPreflop();
        compressor.runPostflop();
        compressor.write(output);

        const uint64_t kept = compressor.keptCount();
        std::cout << std::fixed << std::setprecision(3)
                  << "Kept " << kept << " of " << strategy.count << " records ("
                  << 100.0 * double(kept) / double(strategy.count) << "%), "
                  << double(fileSize(output)) / double(1ULL << 30) << " GB of "
                  << double(strategy.bytes) / double(1ULL << 30) << " GB" << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << std::endl;
        return 1;
    }
}
