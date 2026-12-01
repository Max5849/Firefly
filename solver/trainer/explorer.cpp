#include "solver/trainer/config.h"
#include "solver/trainer/engine.h"
#include "solver/trainer/strategyTable.h"
#include "solver/trainer/baseTable.h"
#include "solver/trainer/trace.h"
#include <numbers>

// Applies w <- scale * w + shift atomically, rounding the result stochastically back to a
// fixed point code with the uniform u. An EMA step w <- w + s (t - w) is the map with
// scale 1 - s and shift s * t.
static inline std::pair<double, double> affineUpdate(std::atomic<uint32_t>& word,
            double scale, double shift, double u) {
    uint32_t old = word.load(std::memory_order_relaxed);
    uint32_t next;
    double value;
    do {
        value = decodeFixedWeight(old);
        next = encodeFixedWeight(scale * value + shift, u);
    } while (!word.compare_exchange_weak(old, next,
        std::memory_order_relaxed, std::memory_order_relaxed));
    return {value, decodeFixedWeight(next)};
}

// Applies v <- scale[o] * v + shift[o] to each legal option's variance in one CAS,
// rounding each back to a code with its uniform u[o]. Returns the word written.
static inline uint64_t affineUpdateVariances(std::atomic<uint64_t>& word, uint8_t legal,
        const std::array<double, 4>& scale, const std::array<double, 4>& shift,
        const std::array<double, 4>& u) {
    uint64_t old = word.load(std::memory_order_relaxed);
    uint64_t next;
    do {
        next = old;
        for (int o = 0; o < 4; o++) {
            if (!(legal & (2u << o))) {
                continue;
            }
            const uint64_t code = encodeVariance(scale[o] * decodeVariance(old, o) + shift[o], u[o]);
            next = (next & ~(0xFFFFULL << (16 * o))) | code << (16 * o);
        }
    } while (!word.compare_exchange_weak(old, next,
        std::memory_order_relaxed, std::memory_order_relaxed));
    return next;
}

// The base learning rate for a decision on the given round: PREFLOP_LEARNING_RATE on
// round 0, else LEARNING_RATE. The inverse temperature is config.h's invTemp(round).
static inline double baseLearningRate(int round) {
    return round == 0 ? PREFLOP_LEARNING_RATE : LEARNING_RATE;
}

// The factor on the learning rate: 1 until COOLDOWN_START of the run, then a half cosine
// down to 0 at its end.
static inline double cooldown(double progress) {
    if (progress <= COOLDOWN_START) {
        return 1.0;
    }
    const double cooled = std::min((progress - COOLDOWN_START) / (1.0 - COOLDOWN_START), 1.0);
    return 0.5 * (1.0 + std::cos(std::numbers::pi * cooled));
}

// The training clock the visit weights run on: the integral of cooldown() over progress. It
// keeps pace with progress until COOLDOWN_START and slows with the learning rate after, so it
// ends at COOLDOWN_START + (1 - COOLDOWN_START) / 2.
static inline double trainingClock(double progress) {
    if (progress <= COOLDOWN_START) {
        return progress;
    }
    const double span = 1.0 - COOLDOWN_START;
    const double cooled = std::min((progress - COOLDOWN_START) / span, 1.0);
    return COOLDOWN_START
        + span * 0.5 * (cooled + std::sin(std::numbers::pi * cooled) / std::numbers::pi);
}

// A visit's weight in the running mean: exp(clock / VISIT_HORIZON), so the mean's memory is
// VISIT_HORIZON of the clock. 1 at the start of the run, about 90 at its end at 0.2.
static inline double visitWeight(double progress) {
    return VISIT_HORIZON > 0.0 ? std::exp(trainingClock(progress) / VISIT_HORIZON) : 1.0;
}

struct Worker {
    Engine engine;
    // Copies of engine carry a pointer to these, so every branch of a hand shares them.
    Runouts runouts;
    std::mt19937 gen;
    std::uniform_real_distribution<double> unit{0.0, 1.0};
    std::vector<TraceNode> tracePath;
    // The cooldown factor on the learning rate for the hand being played.
    double cooldown = 1.0;
    // The visit weight for the hand being played (visitWeight).
    double visitWeight = 1.0;

    explicit Worker(unsigned t) : gen(15 + t) {
        runouts.gen.seed(1015 + t);
        engine.runouts = &runouts;
    }
};

struct Explorer {
    StrategyTable strategy;
    BaseTable strategyBase;
    unsigned threads;
    std::atomic<uint64_t> nextChunk;
    // Chunks that have finished, as opposed to been claimed.
    std::atomic<uint64_t> doneChunks;
    // Hands finished over the whole run. On its own cache line, since
    // every thread bumps it once a hand (128 bytes covers Apple silicon's line size).
    alignas(128) std::atomic<uint64_t> totalHands;
    // Hands that reached TRACE_KEY, so printTrace can keep one in TRACE_EVERY.
    alignas(128) std::atomic<uint64_t> traceCount;
    alignas(128) std::mutex printMutex;
    // The hand count and time at the last report, guarded by printMutex.
    uint64_t lastReportHands;
    std::chrono::steady_clock::time_point lastReportTime;

    explicit Explorer(unsigned threads) : threads(threads), nextChunk(0), doneChunks(0),
        totalHands(0), traceCount(0), lastReportHands(0),
        lastReportTime(std::chrono::steady_clock::now()) {}

    // Finds the node for one key, inserting it if new. Visits are not counted here: they
    // are counted at the traverser's decisions, one per touch.
    Entry& locateNode(Engine& engine, uint64_t key, const std::array<bool, 5>& options) {
        bool inserted = false;
        uint64_t slotIndex = 0;
        uint64_t word = 0;
        Entry& weights = *strategy.locate(key, slotIndex, word, inserted);
        if (inserted) {
            const BaseEntry* base = nullptr;
            if constexpr (USE_BASE) {
                base = strategyBase.find(engine.getActionState(BASE_MEMORY_STAGE)
                    | engine.getMetaState(BASE_METAS_STAGE) << ACTION_STATE_BITS);
            }
            uint8_t legal = 0;
            if (base == nullptr) {
                for (int j = 0; j < 5; j++) {
                    if (options[j]) {
                        legal |= uint8_t(1u << j);
                    }
                }
            } else {
                std::array<double, 5> draw = {0};
                double sum = 0;
                const double temperature = invTemp(engine.round);
                if (options[0]) {
                    draw[0] = 1.0;
                }
                for (int j = 1; j < 5; j++) {
                    if (options[j]) {
                        draw[j] = std::exp(std::clamp(
                            temperature * decodeWeight(base->weights[j - 1]), -443.0, 443.0));
                    }
                }
                for (int j = 0; j < 5; j++) {
                    sum += draw[j];
                }
                for (int j = 0; j < 5; j++) {
                    if (options[j] && BASE_CONFIDENCE * draw[j] / sum >= 1.0) {
                        legal |= uint8_t(1u << j);
                    }
                }
            }
            // A seeded node starts from the base's weights and variances, and its options
            // skip the running mean. A base weight is a multiple of 1/1024 pot, so it lands
            // on a code exactly wherever it is in range.
            for (int j = 0; j < 4; j++) {
                storeWeight(weights.weights[j],
                    base != nullptr ? decodeWeight(base->weights[j]) : 0.0, 0.0);
            }
            weights.variances.store(base != nullptr ? base->variances : 0, std::memory_order_relaxed);
            weights.stats.store(legal | (base != nullptr ? SEEDED_BIT : 0), std::memory_order_relaxed);
            strategy.publish(slotIndex, word);
        }
        return weights;
    }

    // The node's policy at temperature over its legal options. Fold's weight is the exact 0,
    // so it draws exp(0) = 1.
    static void nodePolicy(const Entry& weights, double temperature,
            std::array<double, 5>& probabilities) {
        const uint8_t legal = entryLegal(weights);
        double sum = 0;
        for (int j = 0; j < 5; j++) {
            double draw = 0;
            if (legal & (1u << j)) {
                const double w = j == 0 ? 0.0 : loadWeight(weights.weights[j - 1]);
                draw = std::exp(std::clamp(temperature * w, -443.0, 443.0));
            }
            probabilities[j] = draw;
            sum += draw;
        }
        for (int j = 0; j < 5; j++) {
            probabilities[j] /= sum;
        }
    }

    int drawOption(Worker& worker, const std::array<double, 5>& policy) {
        double sample = worker.unit(worker.gen);
        int option = 0;
        for (int j = 0; j < 5; j++) {
            if (policy[j] > 0) {
                option = j;
                if (sample < policy[j]) {
                    break;
                }
                sample -= policy[j];
            }
        }
        return option;
    }

    // The stages a hand computes, as bit masks: the trained stage, and the base's when
    // USE_BASE.
    static constexpr uint32_t MEMORY_STAGE_MASK =
        1u << MEMORY_STAGE | (USE_BASE ? 1u << BASE_MEMORY_STAGE : 0u);
    static constexpr uint32_t METAS_STAGE_MASK =
        1u << METAS_STAGE | (USE_BASE ? 1u << BASE_METAS_STAGE : 0u);

    static void setActionStates(Engine& engine) {
        for (int stage = 0; stage < MEMORY_STAGE_COUNT; stage++) {
            if (MEMORY_STAGE_MASK >> stage & 1) {
                engine.setActionState(stage);
            }
        }
    }

    // Plays option and runs the hand on to its next decision. False when the hand is over
    // and its pot has been paid out.
    static bool advance(Engine& engine, int option) {
        if (engine.play(option)) {
            return true;
        }
        if (!engine.beginNewRound()) {
            engine.showdown();
            return false;
        }
        engine.setMetaState(METAS_STAGE_MASK);
        return true;
    }

    void printTrace(Worker& worker) {
        if (worker.tracePath.empty()) {
            return;
        }
        // Skipped traces are dropped before they are formatted.
        if (traceCount.fetch_add(1, std::memory_order_relaxed) % TRACE_EVERY != 0) {
            worker.tracePath.clear();
            return;
        }
        std::ostringstream out;
        formatTrace(worker.tracePath, out);
        worker.tracePath.clear();
        std::lock_guard<std::mutex> lock(printMutex);
        std::cout << out.str() << std::flush;
    }

    double traverse(Worker& worker, Engine& engine, int traverser, double reach) {
        while (true) {
            setActionStates(engine);
            // setActionState() wrote spr and cpr, which getOptions() reads.
            const std::array<bool, 5> options = engine.getOptions();
            const uint64_t key = engine.getActionState(MEMORY_STAGE)
                | engine.getMetaState(METAS_STAGE) << ACTION_STATE_BITS;
            Entry& weights = locateNode(engine, key, options);
            std::array<double, 5> policy;
            nodePolicy(weights, invTemp(engine.round), policy);
            if (engine.getAction() == traverser) {
                return explore(worker, engine, traverser, reach, weights, key, policy);
            }
            if (!advance(engine, drawOption(worker, policy))) {
                return engine.players[traverser].chips;
            }
        }
    }

    double explore(Worker& worker, Engine& engine, int traverser, double reach,
            Entry& weights, uint64_t key, const std::array<double, 5>& policy) {
        const uint8_t legal = entryLegal(weights);
        const float chips = engine.getChips();
        const float pot = engine.getPot();
        std::array<double, 5> ends;
        ends.fill(chips);
        double value = 0;
        for (int j = 0; j < 5; j++) {
            if (!(legal & (1u << j))) {
                continue;
            }
            if (j > 0) {
                Engine branch = engine;
                ends[j] = advance(branch, j)
                    ? traverse(worker, branch, traverser, reach * policy[j])
                    : branch.players[traverser].chips;
            }
            value += policy[j] * ends[j];
        }

        // Every visit has weight 1, whatever the traverser's own reach: the values here are
        // counterfactual, and weighting them by own reach froze the subtrees behind
        // options the policy had stopped playing. The visit count is weighted by training
        // time (visitWeight), so the running mean's share is this visit's weight over the
        // node's total, and it forgets VISIT_HORIZON of the clock back. The EMA's touch stays
        // 1. reach is kept only for the trace.
        const uint64_t add = uint64_t(std::llround(VISITS_ONE * worker.visitWeight));
        const double touch = 1.0;
        const double share = double(add) / double(addVisits(weights, add));
        const bool seeded = entrySeeded(weights);
        const uint64_t packed = weights.variances.load(std::memory_order_relaxed);
        const double rate = baseLearningRate(engine.round) * worker.cooldown;

        TraceNode* node = nullptr;
        if constexpr (TRACE_KEY_ENABLED) {
            if (key == TRACE_KEY) {
                node = &worker.tracePath.emplace_back();
                node->key = key;
                node->combo = engine.getHoleCombo(traverser);
                node->seat = traverser;
                node->invTemp = invTemp(engine.round);
                node->legal = legal;
                node->seeded = seeded;
                node->visits = double(entryVisitUnits(weights)) / VISITS_ONE;
                node->share = share;
                for (int o = 0; o < 4; o++) {
                    node->variances[o] = decodeVariance(packed, o);
                }
                node->reach = reach;
                node->probabilities = policy;
                node->chips = chips;
                node->pot = pot;
                node->value = (value - chips) / pot;
            }
        }

        // Each option's step is the running mean's share until that is smaller than the
        // EMA's, which is when the node's weighted visits within about VISIT_HORIZON of the
        // clock reach variance / the learning rate. A seeded
        // option starts on the EMA. The variance is centred on the weight and takes the
        // same step: v <- (1 - a) (v + a d^2), with d the return's gap to the weight
        // before the step, which is weighted Welford while a is the share.
        std::array<double, 4> scale;
        std::array<double, 4> shift;
        std::array<double, 4> u;
        scale.fill(1.0);
        shift.fill(0.0);
        for (int j = 1; j < 5; j++) {
            if (!(legal & (1u << j))) {
                continue;
            }
            const int o = j - 1;
            // The return from the decision on, as a share of the pot after calling.
            const double target = (ends[j] - chips) / pot;
            const double variance = std::max(decodeVariance(packed, o), VARIANCE_MIN);
            // A touch of weight w is w unit steps: it keeps exp(-rate * w).
            const double ema = -std::expm1(-rate * touch / variance);
            const double step = seeded ? ema : std::max(share, ema);
            auto [before, after] = affineUpdate(weights.weights[o], 1.0 - step, step * target,
                worker.unit(worker.gen));
            const double gap = target - before;
            scale[o] = 1.0 - step;
            shift[o] = (1.0 - step) * step * gap * gap;
            u[o] = worker.unit(worker.gen);
            if constexpr (TRACE_KEY_ENABLED) {
                if (node != nullptr) {
                    node->running[o] = step == share && !seeded;
                    node->step[o] = step;
                    node->target[o] = target;
                    node->before[o] = before;
                    node->after[o] = after;
                }
            }
        }
        const uint64_t written = affineUpdateVariances(weights.variances, legal, scale, shift, u);
        if constexpr (TRACE_KEY_ENABLED) {
            if (node != nullptr) {
                node->updated = true;
                for (int o = 0; o < 4; o++) {
                    node->variancesAfter[o] = decodeVariance(written, o);
                }
            }
        }
        return value;
    }

    void playHand(Worker& worker) {
        Engine& engine = worker.engine;
        engine.shuffle(worker.gen);
        engine.deal();
        worker.runouts.reset();
        for (int traverser = 0; traverser < PLAYER_COUNT; traverser++) {
            Engine hand = engine;
            traverse(worker, hand, traverser, 1.0);
        }
        if constexpr (TRACE_KEY_ENABLED) {
            printTrace(worker);
        }
    }

    void runTraining(Worker& worker) {
        constexpr uint64_t chunks = (EPOCHS + CHUNK_HANDS - 1) / CHUNK_HANDS;
        for (;;) {
            uint64_t chunk = nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (chunk >= chunks) {
                return;
            }
            const uint64_t base = chunk * CHUNK_HANDS;
            uint64_t hands = std::min(CHUNK_HANDS, EPOCHS - base);
            for (uint64_t j = 0; j < hands; j++) {
                const double progress = double(base + j) / double(EPOCHS);
                worker.cooldown = cooldown(progress);
                worker.visitWeight = visitWeight(progress);
                playHand(worker);
                // Counted per hand, not per chunk, so a report's rate is not quantised to chunks.
                totalHands.fetch_add(1, std::memory_order_relaxed);
            }
            // Chunks finish out of order across threads, so progress is the count of
            // finished chunks, not the offset of the one this thread just played.
            uint64_t done = doneChunks.fetch_add(1, std::memory_order_relaxed) + 1;
            if (done % PRINT_CHUNKS == 0 || done == chunks) {
                report();
            }
        }
    }

    void report() {
        // The count is read under the lock, so successive prints never go backwards.
        std::lock_guard<std::mutex> lock(printMutex);
        const uint64_t played = std::min(
            doneChunks.load(std::memory_order_relaxed) * CHUNK_HANDS, EPOCHS);
        std::ostringstream out;
        out << std::fixed << std::setprecision(3);
        out << "Training: " << 100.0 * double(played) / double(EPOCHS) << "% Complete\n";
        out << "Strategy Size: " << strategy.count() << "\n";
        // The rate covers only the hands finished since the last report.
        const uint64_t hands = totalHands.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        const double hours = std::chrono::duration<double, std::ratio<3600>>(now - lastReportTime).count();
        if (hours > 0.0) {
            out << std::setprecision(0) << "Hands/Hour: " << double(hands - lastReportHands) / hours << "\n";
        }
        lastReportHands = hands;
        lastReportTime = now;
        std::cout << out.str() << std::flush;
    }

    void run() {
        lastReportTime = std::chrono::steady_clock::now();
        std::vector<std::thread> pool;
        pool.reserve(threads);
        for (unsigned t = 0; t < threads; t++) {
            pool.emplace_back([this, t] {
                try {
                    Worker worker(t);
                    runTraining(worker);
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
        const uint64_t pruned = strategy.compact();
        std::cout << "Pruned " << pruned << " nodes under " << VISITS_FLOOR << " visits" << std::endl;
    }

    // config.h's trainerSpec: players, chips / 10, the ante, the stages, the tag.
    static std::string spec(int metasStage, int memoryStage, char tag) {
        return trainerSpec(metasStage, memoryStage, tag);
    }

    void downloadStrategyBase() {
        std::string path = "solver/strategies/strategy_"
            + spec(BASE_METAS_STAGE, BASE_MEMORY_STAGE, BASE_STRATEGY_TAG) + ".bin";
        uint64_t bytes = fileSize(path);
        std::ifstream file = openRead(path);
        uint64_t size;
        readExact(file, &size, sizeof(size), path);
        if (bytes != STRATEGY_HEADER_BYTES + size * STRATEGY_RECORD_BYTES) {
            throw std::runtime_error(path + " is not " + std::to_string(size) + " records of "
                + std::to_string(STRATEGY_RECORD_BYTES) + " bytes");
        }
        strategyBase.build(size);
        constexpr uint64_t BATCH = 1ULL << 16;
        std::vector<char> buffer(BATCH * STRATEGY_RECORD_BYTES);
        for (uint64_t done = 0; done < size; ) {
            uint64_t take = std::min(BATCH, size - done);
            readExact(file, buffer.data(), take * STRATEGY_RECORD_BYTES, path);
            const char* cursor = buffer.data();
            for (uint64_t i = 0; i < take; i++) {
                uint64_t key;
                std::array<int16_t, 4> weights;
                uint64_t variances;
                std::memcpy(&key, cursor, sizeof(key));
                std::memcpy(weights.data(), cursor + 8, sizeof(weights));
                std::memcpy(&variances, cursor + 16, sizeof(variances));
                strategyBase.insert(key, weights, variances);
                cursor += STRATEGY_RECORD_BYTES;
            }
            done += take;
        }
        std::cout << "Strategy base: " << strategyBase.size() << " entries in "
                  << strategyBase.slotCount() << " slots ("
                  << (strategyBase.slotCount() * sizeof(BaseEntry) / (1024.0 * 1024.0))
                  << " MB)" << std::endl;
    }

    void uploadStrategy() {
        CheckedWriter writeFile("solver/strategies/strategy_"
            + spec(METAS_STAGE, MEMORY_STAGE, STRATEGY_TAG) + ".bin");
        uint64_t size = strategy.count();
        writeFile.write(&size, sizeof(size));
        for (uint64_t i = 0; i < size; i++) {
            Entry& weights = strategy.dense[i];
            std::array<int16_t, 4> out;
            for (int j = 0; j < 4; j++) {
                out[j] = encodeWeight(loadWeight(weights.weights[j]));
            }
            uint64_t key = weights.key.load(std::memory_order_relaxed);
            uint64_t variances = weights.variances.load(std::memory_order_relaxed);
            writeFile.write(&key, sizeof(key));
            writeFile.write(&out, sizeof(out));
            writeFile.write(&variances, sizeof(variances));
        }
        writeFile.commit();
    }

    void printSize() {
        std::cout << std::fixed << std::setprecision(3);
        uint64_t size = strategy.count();
        std::cout << "Strategy size: " << size << std::endl;
        std::cout << "Load factor: " << 100.0 * double(size) / double(StrategyTable::CAP) << "%" << std::endl;
        if (size > MAX_LOAD * double(StrategyTable::CAP)) {
            std::cout << "Overflow" << std::endl;
        }
    }
};

int main () {
    try {
        unsigned threads = std::thread::hardware_concurrency();
        if (const char* override = std::getenv("FIREFLY_THREADS")) {
            threads = unsigned(std::strtoul(override, nullptr, 10));
        }
        if (threads == 0) {
            threads = 1;
        }
        std::cout << "Threads: " << threads << std::endl;
        std::cout << std::boolalpha << std::setprecision(12)
                  << "PLAYER_COUNT: " << PLAYER_COUNT << "\n"
                  << "CHIP_COUNT: " << CHIP_COUNT << "\n"
                  << "ANTE: " << ANTE << "\n"
                  << "METAS_STAGE: " << METAS_STAGE << "\n"
                  << "MEMORY_STAGE: " << MEMORY_STAGE << "\n"
                  << "STRATEGY_TAG: " << STRATEGY_TAG << "\n"
                  << "USE_BASE: " << USE_BASE << "\n"
                  << "BASE_METAS_STAGE: " << BASE_METAS_STAGE << "\n"
                  << "BASE_MEMORY_STAGE: " << BASE_MEMORY_STAGE << "\n"
                  << "BASE_STRATEGY_TAG: " << BASE_STRATEGY_TAG << "\n"
                  << "EPOCHS: " << EPOCHS << "\n"
                  << "INV_TEMP: " << INV_TEMP << "\n"
                  << "LEARNING_RATE: " << LEARNING_RATE << "\n"
                  << "PREFLOP_INV_TEMP: " << PREFLOP_INV_TEMP << "\n"
                  << "PREFLOP_LEARNING_RATE: " << PREFLOP_LEARNING_RATE << std::endl;

        Engine::loadTables();
        Engine::requireStages(Explorer::METAS_STAGE_MASK);

        Explorer explorer(threads);
        if (USE_BASE) {
            explorer.downloadStrategyBase();
        }
        explorer.run();
        explorer.printSize();
        explorer.uploadStrategy();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << std::endl;
        return 1;
    }
}
