#include "solver/include/library.h"
#include "solver/handAnalysis/handClusterer.h"
#include "solver/handAnalysis/dealer.h"

// The metas stage to build (see stagePath): it reads boardClasses<letter>.bin and writes
// handDists<letter>.bin and handMetas<letter>.bin. Stages 0 and 2 have board classes;
// stage 1 has none yet.
int STAGE = 2;
// True enumerates every board and saves the histograms to the stage's handDists file;
// false reloads them and only clusters. Accumulate again whenever the board class file
// changes.
bool ACCUMULATE = false;

// The largest merge cost each street accepts, as a share of the board class's total
// runout weight. Uncalibrated: tune against the cluster counts clusterDists prints.
double FLOP_MAX_DISTANCE = 3.0;
double TURN_MAX_DISTANCE = 3.0;
double RIVER_MAX_DISTANCE = 3.0;

// solver/trainer's hand cluster field is 6 bits, so no board class may keep more clusters.
const int MAX_CLUSTERS = 64;

// The share of its runouts a key must finish as a flush (or straight) for that route to
// divide it from other hands (see handGroup).
const double MIN_FINISH_SHARE = 0.025;

// A key's showdown histogram, plus how many of its runouts it finished as a flush or
// straight flush, or as a straight, that beat the board's own five cards (so the hole
// cards make it).
struct HandDist {
    std::array<uint32_t, 165> counts = {0};
    uint64_t flushFinish = 0;
    uint64_t straightFinish = 0;
};

// Keyed by boardClass | handClass << 16, where boardClass is the STAGE board class.
using HandDists = std::unordered_map<uint64_t, HandDist>;

// The route a scored hand finished by: 1 a flush or straight flush, 2 a straight, 0 anything
// else or a hand no better than the board alone. Categories are score / 13^5 (scoreHand).
int finishRoute(int score, int boardScore) {
    if (score <= boardScore) {
        return 0;
    }
    int category = score / 371293;
    if (category == 5 || category == 8) {
        return 1;
    }
    return category == 4 ? 2 : 0;
}

void addRunout(HandDist& dist, int referenceRank, int route) {
    dist.counts[referenceRank]++;
    if (route == 1) {
        dist.flushFinish++;
    } else if (route == 2) {
        dist.straightFinish++;
    }
}

// classifyHand's packed fields, in packing order, with their radices. Field 2 is the flush
// state and field 5 the straight state. Must match the packing at the end of classifyHand.
constexpr std::array<uint32_t, 14> HAND_CLASS_RADICES = {4, 4, 4, 6, 2, 5, 16, 7, 4, 4, 7, 4, 4, 2};

uint32_t handClassField(uint32_t handClass, int field) {
    uint32_t key = handClass - 1;
    for (int f = 13; f > field; f--) {
        key /= HAND_CLASS_RADICES[f];
    }
    return key % HAND_CLASS_RADICES[field];
}

// Hands only cluster with hands of the same group. Bit 0 needs both a nonzero flush state
// from classifyHand and a flush finish in at least MIN_FINISH_SHARE of the key's runouts;
// bit 1 the same for the straight state and straight finishes. The state rules out hands
// classifyHand sees no flush or straight for; the share rules out routes that rarely or
// never play (a straight for a made flush, a backdoor next to a flush draw).
uint8_t handGroup(const HandDist& dist, uint64_t runouts, uint32_t handClass) {
    const double minimum = MIN_FINISH_SHARE * double(runouts);
    const bool flush = handClassField(handClass, 2) > 0 && double(dist.flushFinish) >= minimum;
    const bool straight = handClassField(handClass, 5) > 0 && double(dist.straightFinish) >= minimum;
    return uint8_t(flush | straight << 1);
}

void computeCdf(const std::array<float, 165>& point, std::array<double, 165>& cdf) {
    double sum = 0;
    for (int p = 0; p < 165; p++) {
        sum += point[p];
        cdf[p] = sum;
    }
}

// A bucket's weight in the bucket positions (see w2Distance) and distStrength: the square of its distance from the
// bottom, (164.5 - p)^2, so with the cdf's own sum the cost is cubic in a bucket's height.
// Divided by 164.5 so the top bucket keeps the weight it had when the cost was quadratic
// (164.5), which keeps the *_MAX_DISTANCE thresholds on the same scale at the strong end.
double bucketWeight(int p) {
    const double height = 164.5 - p;
    return height * height / 164.5;
}

// Bucket b's position on the strength line: the bucket weights above it, so the gap from
// bucket p to p + 1 is bucketWeight(p). W1 on these positions is Σ_p w(p) · |cdfA[p] − cdfB[p]|.
const std::array<double, 165> BUCKET_POSITIONS = [] {
    std::array<double, 165> positions;
    double position = 0;
    for (int b = 0; b < 165; b++) {
        positions[b] = position;
        position += bucketWeight(b);
    }
    return positions;
}();

// Wasserstein-2 between two cumulative distributions over BUCKET_POSITIONS: the root of
// ∫₀¹ (Qa(u) − Qb(u))² du, where Q is the inverse CDF. Each unit of mass costs the square of
// how far it moves, so a small share moved far costs more than all of it moved a little.
// Walks both CDFs together, one quantile slice at a time.
double w2Distance(const std::array<double, 165>& a, const std::array<double, 165>& b) {
    double u = 0;
    double cost = 0;
    int i = 0;
    int j = 0;
    while (u < 1.0) {
        while (i < 164 && a[i] <= u) i++;
        while (j < 164 && b[j] <= u) j++;
        const double next = std::min({i == 164 ? 1.0 : a[i], j == 164 ? 1.0 : b[j], 1.0});
        const double gap = BUCKET_POSITIONS[i] - BUCKET_POSITIONS[j];
        cost += (next - u) * gap * gap;
        u = next;
    }
    return std::sqrt(cost);
}

// The weighted cdf sum over its largest value (every hand in bucket 0), so 0..1.
float distStrength(const std::array<float, 165>& point) {
    double sum = 0;
    double strength = 0;
    double total = 0;
    for (int p = 0; p < 165; p++) {
        sum += point[p];
        strength += bucketWeight(p) * sum;
        total += bucketWeight(p);
    }
    return float(strength / total);
}

// Merges the cheapest pair until the next merge would cost more than maxDistance times the
// division's total weight, or, while more than MAX_CLUSTERS are left, whatever it costs.
// Clusters of different groups (see handGroup) never merge. Returns the number of clusters left.
int mergeDivision(std::vector<std::vector<uint64_t>>& clusterHands, std::vector<uint64_t>& clusterSizes,
        std::vector<std::array<float, 165>>& clusterPoints, const std::vector<uint8_t>& groups,
        std::vector<char>& alive, int begin, int end, double maxDistance) {
    int n = end - begin;
    std::vector<std::array<double, 165>> cdfs(n);
    std::vector<int> nn(n);
    std::vector<double> nnDist(n);
    std::vector<double> strengths(n);
    double totalSize = 0;
    for (int i = 0; i < n; i++) {
        computeCdf(clusterPoints[begin + i], cdfs[i]);
        strengths[i] = distStrength(clusterPoints[begin + i]);
        totalSize += clusterSizes[begin + i];
    }
    // The linkage grows in proportion to the cluster sizes, and a flop class counts every
    // runout below it, so the threshold is scaled by the division's weight to fit every street.
    double maxLinkage = maxDistance * totalSize;
    // Ward's merge cost: the W2 distance scaled by na * nb / (na + nb), so merging two
    // large clusters costs more than folding a small one into a large one. Infinite across
    // groups, so those pairs are never anyone's nearest neighbour.
    auto linkage = [&](int i, int j) {
        if (groups[begin + i] != groups[begin + j]) {
            return std::numeric_limits<double>::infinity();
        }
        double na = clusterSizes[begin + i];
        double nb = clusterSizes[begin + j];
        double sa = strengths[i];
        double sb = strengths[j];
        return na * nb / (na + nb) * std::sqrt(sa * sa + sb * sb) * w2Distance(cdfs[i], cdfs[j]);
    };
    auto rescan = [&](int i) {
        nn[i] = -1;
        nnDist[i] = std::numeric_limits<double>::max();
        for (int j = i + 1; j < n; j++) {
            if (!alive[begin + j]) continue;
            double distance = linkage(i, j);
            if (distance < nnDist[i]) {
                nnDist[i] = distance;
                nn[i] = j;
            }
        }
    };
    for (int i = 0; i < n; i++) {
        rescan(i);
    }
    int live = n;
    for (; live > 1; live--) {
        int a = -1;
        double minDistance = std::numeric_limits<double>::max();
        for (int i = 0; i < n; i++) {
            if (alive[begin + i] && nnDist[i] < minDistance) {
                minDistance = nnDist[i];
                a = i;
            }
        }
        // No pair within one group is left: one cluster per group remains.
        if (a == -1) {
            break;
        }
        // Every other merge costs at least as much, so none would pass the threshold either.
        if (live <= MAX_CLUSTERS && minDistance > maxLinkage) {
            break;
        }
        int b = nn[a];
        int ga = begin + a;
        int gb = begin + b;
        for (int i = 0; i < 165; i++) {
            clusterPoints[ga][i] = (clusterPoints[ga][i] * clusterSizes[ga] + clusterPoints[gb][i]
                * clusterSizes[gb]) / (clusterSizes[ga] + clusterSizes[gb]);
        }
        clusterHands[ga].insert(clusterHands[ga].end(), clusterHands[gb].begin(), clusterHands[gb].end());
        clusterSizes[ga] += clusterSizes[gb];
        alive[gb] = 0;
        computeCdf(clusterPoints[ga], cdfs[a]);
        strengths[a] = distStrength(clusterPoints[ga]);
        rescan(a);
        // Only clusters below b can have pointed at a or b; those below a may now prefer the new a.
        for (int i = 0; i < b; i++) {
            if (!alive[begin + i] || i == a) continue;
            if (nn[i] == a || nn[i] == b) {
                rescan(i);
            } else if (i < a) {
                double distance = linkage(i, a);
                if (distance < nnDist[i] || (distance == nnDist[i] && a < nn[i])) {
                    nnDist[i] = distance;
                    nn[i] = a;
                }
            }
        }
    }
    return live;
}

// Moves every histogram in from into into, summing those whose key both hold.
void mergeDists(HandDists& into, HandDists& from) {
    into.merge(from);
    for (auto& [key, dist] : from) {
        HandDist& target = into[key];
        for (int p = 0; p < 165; p++) {
            target.counts[p] += dist.counts[p];
        }
        target.flushFinish += dist.flushFinish;
        target.straightFinish += dist.straightFinish;
    }
    from.clear();
}

// Writes a uint64 record count, then each key followed by its 165 counts and its uint64
// flush and straight finish counts.
void writeDists(std::ofstream& file, const HandDists& handDists) {
    uint64_t size = handDists.size();
    file.write(reinterpret_cast<const char*>(&size), sizeof(size));
    for (const auto& [key, dist] : handDists) {
        file.write(reinterpret_cast<const char*>(&key), sizeof(key));
        file.write(reinterpret_cast<const char*>(dist.counts.data()), sizeof(dist.counts));
        file.write(reinterpret_cast<const char*>(&dist.flushFinish), sizeof(dist.flushFinish));
        file.write(reinterpret_cast<const char*>(&dist.straightFinish), sizeof(dist.straightFinish));
    }
}

// Reads the next block writeDists wrote. Returns false if the file ends early, or if a
// record finishes more runouts than it has, which is what a file in the old format
// (histograms only) reads as.
bool readDists(std::ifstream& file, HandDists& handDists) {
    uint64_t size = 0;
    file.read(reinterpret_cast<char*>(&size), sizeof(size));
    handDists.reserve(size);
    uint64_t invalid = 0;
    for (uint64_t i = 0; i < size && file; i++) {
        uint64_t key;
        HandDist dist;
        file.read(reinterpret_cast<char*>(&key), sizeof(key));
        file.read(reinterpret_cast<char*>(dist.counts.data()), sizeof(dist.counts));
        file.read(reinterpret_cast<char*>(&dist.flushFinish), sizeof(dist.flushFinish));
        file.read(reinterpret_cast<char*>(&dist.straightFinish), sizeof(dist.straightFinish));
        uint64_t runouts = 0;
        for (int p = 0; p < 165; p++) {
            runouts += dist.counts[p];
        }
        if (dist.flushFinish > runouts || dist.straightFinish > runouts) {
            invalid++;
        }
        handDists.emplace(key, dist);
    }
    if (invalid > 0) {
        std::cout << invalid << " records finish more runouts than they hold: the file is in the old"
            << " format or corrupt; run once with ACCUMULATE = true\n";
        return false;
    }
    return bool(file);
}

// Clusters each board class's hands independently, spread across threads. A key that
// handMetas already holds is left alone and counted, since it means two streets share a
// board class id. Returns that count.
uint64_t clusterDists(HandDists& handDists, std::unordered_map<uint64_t, uint8_t>& handMetas, double maxDistance) {
    std::vector<std::pair<uint64_t, const HandDist*>> entries;
    entries.reserve(handDists.size());
    for (auto& q : handDists) {
        entries.push_back({q.first, &q.second});
    }
    std::sort(entries.begin(), entries.end(), [](const auto& x, const auto& y) {
        uint16_t bx = static_cast<uint16_t>(x.first), by = static_cast<uint16_t>(y.first);
        return bx != by ? bx < by : x.first < y.first;
    });
    std::vector<std::pair<size_t, size_t>> divisions;
    for (size_t i = 0; i < entries.size();) {
        size_t begin = i;
        uint16_t boardClass = static_cast<uint16_t>(entries[i].first);
        while (i < entries.size() && static_cast<uint16_t>(entries[i].first) == boardClass) {
            i++;
        }
        divisions.push_back({begin, i});
    }
    // Largest first, so a big division does not start last and run alone.
    std::sort(divisions.begin(), divisions.end(), [](const auto& x, const auto& y) {
        return x.second - x.first > y.second - y.first;
    });
    std::cout << entries.size() << " keys in " << divisions.size() << " board classes, largest "
        << (divisions.empty() ? 0 : divisions[0].second - divisions[0].first) << "\n";

    std::mutex metaMutex;
    std::atomic<size_t> nextDivision{0};
    uint64_t collisions = 0;
    int minLive = MAX_CLUSTERS;
    int maxLive = 0;
    uint64_t totalLive = 0;
    int capped = 0;
    auto worker = [&]() {
        while (true) {
            size_t d = nextDivision.fetch_add(1);
            if (d >= divisions.size()) break;
            auto [begin, end] = divisions[d];
            int n = static_cast<int>(end - begin);
            std::vector<std::vector<uint64_t>> clusterHands(n);
            std::vector<uint64_t> clusterSizes(n);
            std::vector<std::array<float, 165>> clusterPoints(n);
            std::vector<uint8_t> groups(n);
            for (int i = 0; i < n; i++) {
                const auto& [key, dist] = entries[begin + i];
                clusterHands[i] = {key};
                uint64_t sum = 0;
                for (int p = 0; p < 165; p++) {
                    sum += dist->counts[p];
                }
                for (int p = 0; p < 165; p++) {
                    clusterPoints[i][p] = float(double(dist->counts[p]) / double(sum));
                }
                clusterSizes[i] = sum;
                groups[i] = handGroup(*dist, sum, uint32_t(key >> 16));
            }
            std::vector<char> alive(n, 1);
            int live = mergeDivision(clusterHands, clusterSizes, clusterPoints, groups, alive, 0, n, maxDistance);
            std::lock_guard<std::mutex> lock(metaMutex);
            minLive = std::min(minLive, live);
            maxLive = std::max(maxLive, live);
            totalLive += live;
            if (live == MAX_CLUSTERS) {
                capped++;
            }
            int cluster = 0;
            for (int i = 0; i < n; i++) {
                if (!alive[i]) continue;
                for (uint64_t key : clusterHands[i]) {
                    if (!handMetas.try_emplace(key, cluster).second) {
                        collisions++;
                    }
                }
                cluster++;
            }
        }
    };
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++) {
        threads.emplace_back(worker);
    }
    for (auto& t : threads) {
        t.join();
    }
    std::cout << "clusters per board class: min " << minLive << ", mean "
        << (divisions.empty() ? 0.0 : double(totalLive) / divisions.size()) << ", max " << maxLive
        << ", " << capped << " at the " << MAX_CLUSTERS << " cap\n";
    return collisions;
}

// Walks every board and fills each street's showdown histograms.
void accumulateDists(HandDists& flopHandDists, HandDists& turnHandDists, HandDists& riverHandDists) {
    Dealer dealer;
    std::vector<uint16_t> boardClasses;
    boardClasses.resize(60929700);
    // The stage 0 classes split the work below; the STAGE classes key the histograms.
    std::ifstream readFile(stagePath("boardClasses", 0), std::ios::binary);
    readFile.read(reinterpret_cast<char*>(boardClasses.data()), boardClasses.size() * sizeof(uint16_t));
    std::vector<uint16_t> boardClassesStage;
    if (STAGE != 0) {
        boardClassesStage.resize(60929700);
        std::ifstream otherFile(stagePath("boardClasses", STAGE), std::ios::binary);
        otherFile.read(reinterpret_cast<char*>(boardClassesStage.data()), boardClassesStage.size() * sizeof(uint16_t));
    }
    const std::vector<uint16_t>& classTable = STAGE == 0 ? boardClasses : boardClassesStage;

    // Work is split by full flop class only to divide the enumeration. Histograms are
    // merged into global maps and clustered once every board has been walked, so a board
    // class may draw its boards from any number of flops.
    std::set<uint32_t> flopClasses;
    while (dealer.flopGen()) {
        flopClasses.insert(boardClasses[dealer.getBoardIndex(1)]);
        dealer.flopSet();
    }

    std::vector<uint32_t> flopClassList(flopClasses.begin(), flopClasses.end());
    std::mutex distMutex;
    std::atomic<size_t> nextIndex{0};
    std::atomic<int> done{0};
    unsigned numThreads = std::max(1u, std::thread::hardware_concurrency());

    auto worker = [&]() {
        Dealer dealer;
        HandClusterer handClusterer;
        while (true) {
            size_t ci = nextIndex.fetch_add(1);
            if (ci >= flopClassList.size()) break;
            uint32_t u = flopClassList[ci];

            HandDists localFlopDists;
            HandDists localTurnDists;
            HandDists localRiverDists;
            dealer = Dealer();
            while (dealer.flopGen()) {
                if (boardClasses[dealer.getBoardIndex(1)] != u) {
                    dealer.flopSet();
                    continue;
                }
                uint64_t flopClass = classTable[dealer.getBoardIndex(1)];
                std::array<uint32_t, 1326> flopHandClasses;
                bool onFlop[52] = {false};
                for (int k = 0; k < 3; k++) onFlop[dealer.boardCards[k]] = true;
                for (int i = 0; i < 51; i++) {
                    if (onFlop[i]) continue;
                    for (int j = i + 1; j < 52; j++) {
                        if (onFlop[j]) continue;
                        uint32_t handClass = handClusterer.classifyHand(dealer.boardCards, {i, j}, 1);
                        flopHandClasses[i * (101 - i) / 2 + j - 1] = handClass;
                    }
                }
                while (dealer.turnGen()) {
                    uint64_t turnClass = classTable[dealer.getBoardIndex(2)];
                    std::array<uint32_t, 1326> turnHandClasses;
                    bool onTurn[52] = {false};
                    for (int k = 0; k < 4; k++) onTurn[dealer.boardCards[k]] = true;
                    for (int i = 0; i < 51; i++) {
                        if (onTurn[i]) continue;
                        for (int j = i + 1; j < 52; j++) {
                            if (onTurn[j]) continue;
                            uint32_t handClass = handClusterer.classifyHand(dealer.boardCards, {i, j}, 2);
                            turnHandClasses[i * (101 - i) / 2 + j - 1] = handClass;
                        }
                    }
                    while (dealer.riverGen()) {
                        uint64_t riverClass = classTable[dealer.getBoardIndex(3)];
                        std::array<uint32_t, 1326> riverHandClasses;
                        bool onRiver[52] = {false};
                        for (int k = 0; k < 5; k++) onRiver[dealer.boardCards[k]] = true;
                        for (int i = 0; i < 51; i++) {
                            if (onRiver[i]) continue;
                            for (int j = i + 1; j < 52; j++) {
                                if (onRiver[j]) continue;
                                uint32_t handClass = handClusterer.classifyHand(dealer.boardCards, {i, j}, 3);
                                riverHandClasses[i * (101 - i) / 2 + j - 1] = handClass;
                            }
                        }
                        // Before any hole cards are dealt, the counters hold the board alone.
                        const int boardScore = dealer.scoreHand();
                        std::array<int, 1326> scores;
                        std::array<int, 1326> referenceRanks = dealer.rankHands(&scores);
                        for (int i = 0; i < 1326; i++) {
                            int referenceRank = referenceRanks[i];
                            if (referenceRanks[i] == -1) {
                                continue;
                            }
                            const int route = finishRoute(scores[i], boardScore);
                            addRunout(localFlopDists[flopClass | uint64_t(flopHandClasses[i]) << 16], referenceRank, route);
                            addRunout(localTurnDists[turnClass | uint64_t(turnHandClasses[i]) << 16], referenceRank, route);
                            addRunout(localRiverDists[riverClass | uint64_t(riverHandClasses[i]) << 16], referenceRank, route);
                        }
                        dealer.riverSet();
                    }
                    dealer.turnSet();
                }
                dealer.flopSet();
            }
            std::lock_guard<std::mutex> lock(distMutex);
            mergeDists(flopHandDists, localFlopDists);
            mergeDists(turnHandDists, localTurnDists);
            mergeDists(riverHandDists, localRiverDists);
            std::cout << ++done << " / " << flopClassList.size() << " flop classes accumulated\n";
        }
    };

    std::vector<std::thread> threads;
    for (unsigned t = 0; t < numThreads; t++) {
        threads.emplace_back(worker);
    }
    for (auto& t : threads) {
        t.join();
    }
}

int main() {
    if (STAGE != 0 && STAGE != 2) {
        std::cout << "no board classes for stage " << STAGE << "\n";
        return 1;
    }
    std::string distsName = stagePath("handDists", STAGE);
    HandDists flopHandDists;
    HandDists turnHandDists;
    HandDists riverHandDists;
    std::ifstream distsFile;
    if (ACCUMULATE) {
        accumulateDists(flopHandDists, turnHandDists, riverHandDists);
        std::ofstream writeFile(distsName, std::ios::binary);
        writeDists(writeFile, flopHandDists);
        writeDists(writeFile, turnHandDists);
        writeDists(writeFile, riverHandDists);
        if (!writeFile) {
            std::cout << "could not write " << distsName << "\n";
            return 1;
        }
    } else {
        distsFile.open(distsName, std::ios::binary);
        if (!distsFile) {
            std::cout << "could not open " << distsName << "; run once with ACCUMULATE = true\n";
            return 1;
        }
    }
    // When reloading, each street is read just before it is clustered, so only one is held at a time.
    auto load = [&](HandDists& handDists) {
        if (!ACCUMULATE && !readDists(distsFile, handDists)) {
            std::cout << distsName << " ended early\n";
            return false;
        }
        return true;
    };

    std::unordered_map<uint64_t, uint8_t> handMetas;
    uint64_t collisions = 0;
    if (!load(flopHandDists)) return 1;
    std::cout << "clustering flop: ";
    collisions += clusterDists(flopHandDists, handMetas, FLOP_MAX_DISTANCE);
    flopHandDists = HandDists();
    if (!load(turnHandDists)) return 1;
    std::cout << "clustering turn: ";
    collisions += clusterDists(turnHandDists, handMetas, TURN_MAX_DISTANCE);
    turnHandDists = HandDists();
    if (!load(riverHandDists)) return 1;
    std::cout << "clustering river: ";
    collisions += clusterDists(riverHandDists, handMetas, RIVER_MAX_DISTANCE);
    riverHandDists = HandDists();
    if (collisions > 0) {
        std::cout << "warning: " << collisions << " keys share a board class id across streets;"
            << " the first street clustered kept its cluster id\n";
    }

    std::string name = stagePath("handMetas", STAGE);
    std::ofstream metasFile(name, std::ios::binary);
    uint64_t size = handMetas.size();
    metasFile.write(reinterpret_cast<const char*>(&size), sizeof(size));
    for (const auto& [key, value] : handMetas) {
        metasFile.write(reinterpret_cast<const char*>(&key), sizeof(key));
        metasFile.write(reinterpret_cast<const char*>(&value), sizeof(value));
    }
    metasFile.close();
    return 0;
}
