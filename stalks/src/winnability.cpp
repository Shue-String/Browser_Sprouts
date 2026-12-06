#include "winnability.hpp"

#include "collections.hpp"
#include "encoding.hpp"
#include "moves.hpp"
#include "packed_io.hpp"
#include "topo_order.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

namespace stalks {

namespace {

constexpr char kWinMagic[4] = {'S', 'P', 'R', 'W'};  // NOT "SPRT": loadGraph rejects a win file
constexpr std::uint8_t kWinVersion = 1;
constexpr int kMaxNimber = 31;  // notNimber is a 32-bit set

// Budgeted rounds: the first allowance (in expansions) each open child gets, doubled every round.
constexpr long long kFirstAllowance = 2;
constexpr long long kUnlimited = (1ll << 60);

// The evidence a proved node stores: every child if its nimber is 0, else its one nimber-0 child.
std::vector<const WinEdge*> proofOf(const WinNode* n) {
    std::vector<const WinEdge*> out;
    if (!n->proved())
        return out;
    if (n->nimber == 0)
        for (const WinEdge& e : n->kids)
            out.push_back(&e);
    else
        out.push_back(&n->kids[static_cast<std::size_t>(n->zeroChild)]);
    return out;
}

}  // namespace

std::uint64_t registryFingerprint() {
    std::uint64_t h = 14695981039346656037ull;
    auto mix = [&](const std::string& s) {
        for (unsigned char ch : s) {
            h ^= ch;
            h *= 1099511628211ull;
        }
        h ^= 0xFF;
        h *= 1099511628211ull;
    };
    for (const CollectionRoster& r : allCollectionRosters()) {
        mix(r.name);
        mix(std::to_string(r.offset));
        mix(r.rep);
        for (const std::string& e : r.elements)
            mix(e);
    }
    return h;
}

WinNode* WinSolver::nodeFor(const Position& minimal) {
    const std::string enc = serialize(minimal);
    if (const auto it = index_.find(enc); it != index_.end())
        return it->second;
    nodes_.push_back(WinNode{});
    WinNode* n = &nodes_.back();  // deque: address stable
    n->enc = enc;
    n->lives = minimal.lives2();
    n->id = nodes_.size() - 1;
    index_.emplace(std::string_view(n->enc), n);
    ++stats_.nodes;
    WinSeedValue sv;
    if (seed_ && seed_(n->enc, sv) && (sv.nimber >= 0 || sv.notNimber)) {
        n->nimber = sv.nimber;
        n->notNimber = sv.nimber < 0 ? sv.notNimber : 0;
        n->seeded = true;
        ++stats_.seedHits;
    }
    return n;
}

// Reduce one raw (post-move) child to its quick-canon parts + offset, memoized on the raw
// serialization exactly as GameGraph::resolveChild does.
WinEdge WinSolver::resolveRaw(const Position& raw) {
    std::string key = serialize(raw);
    if (const auto it = rawCache_.find(key); it != rawCache_.end())
        return it->second;
    ++stats_.canonMisses;
    const QuickCanonResult r = quickCanon(raw);
    WinEdge e;
    e.offset = r.offset;
    for (const Component& comp : r.rep.components) {
        Position sub;
        sub.components.push_back(comp);
        e.parts.push_back(nodeFor(sub));
    }
    std::sort(e.parts.begin(), e.parts.end(),
              [](const WinNode* a, const WinNode* b) { return a->id < b->id; });
    rawCache_.emplace(std::move(key), e);
    return e;
}

// Fill n->kids with every distinct child, at the cost of one unit of budget. The moves come from
// forEachMove, exactly as GameGraph::build's do -- nothing about how a child is generated or
// encoded differs.
bool WinSolver::expand(WinNode* n, Budget& b) {
    if (n->expanded)
        return true;
    if (b <= 0 || outOfTime())
        return false;
    --b;
    ++stats_.expanded;
    std::vector<WinEdge> kids;
    const Position d = parsePosition(n->enc).decompressed();
    forEachMove(d, [&](Position&& raw, const MoveTag&) { kids.push_back(resolveRaw(raw)); });
    stats_.rawMoves += kids.size();
    auto key = [](const WinEdge& a, const WinEdge& b2) {
        if (a.parts.size() != b2.parts.size())
            return a.parts.size() < b2.parts.size();
        for (std::size_t i = 0; i < a.parts.size(); ++i)
            if (a.parts[i] != b2.parts[i])
                return a.parts[i]->id < b2.parts[i]->id;
        return a.offset < b2.offset;
    };
    std::sort(kids.begin(), kids.end(), key);
    kids.erase(std::unique(kids.begin(), kids.end(),
                           [](const WinEdge& a, const WinEdge& b2) {
                               return a.parts == b2.parts && a.offset == b2.offset;
                           }),
               kids.end());
    n->kids = std::move(kids);
    n->expanded = true;
    return true;
}

WinSolver::Tri WinSolver::exact(WinNode* n, Budget& b) {
    for (int k = 0; n->nimber < 0; ++k)
        if (decide(n, k, b) == Tri::Pending)
            return Tri::Pending;
    return Tri::Yes;
}

// Is the child's value exactly k? With several parts of unknown nimber, the smaller ones are
// valued exactly until one is left, and that one is asked directly.
WinSolver::Tri WinSolver::childIs(const WinEdge& e, int k, Budget& b) {
    std::vector<WinNode*> unknown;
    for (WinNode* p : e.parts)
        if (p->nimber < 0)
            unknown.push_back(p);
    std::sort(unknown.begin(), unknown.end(),
              [](const WinNode* x, const WinNode* y) { return x->lives > y->lives; });
    while (unknown.size() > 1) {  // smallest first
        if (unknown.back()->nimber < 0) {
            ++stats_.exactValues;
            if (exact(unknown.back(), b) == Tri::Pending)
                return Tri::Pending;
        }
        unknown.pop_back();
    }
    int target = e.offset ^ k;
    for (const WinNode* p : e.parts)
        if (p->nimber >= 0)
            target ^= p->nimber;
    if (unknown.empty() || unknown[0]->nimber >= 0)
        return target == 0 ? Tri::Yes : Tri::No;
    return decide(unknown[0], target, b);
}

WinSolver::Tri WinSolver::decide(WinNode* n, int k, Budget& b) {
    if (n->nimber >= 0)
        return n->nimber == k ? Tri::Yes : Tri::No;
    if (k > kMaxNimber)
        throw std::runtime_error("winnability: nimber beyond the supported range at " + n->enc);
    if ((n->notNimber >> k) & 1u)
        return Tri::No;
    return search(n, k, b);
}

// n's nimber is k exactly when it is none of 0..k-1 and no child has value k. Children settled
// by what is already known cost nothing and are dealt with first. The open ones are then taken in
// the order: children with a part whose win/loss is still unknown, then children left with only a
// nimber question -- and within each, the child whose LARGEST minimal part has the fewest lives
// (the path that narrows down fastest). They are worked in budgeted rounds (see winnability.hpp).
//
// The search keeps no state of its own between calls: everything it learns lands on the nodes, so
// a call that returns Pending is resumed simply by calling again.
//
// Also the way a seeded node's evidence is derived (k == 0, called directly): the seeded value is
// kept, and a search that contradicts it throws.
WinSolver::Tri WinSolver::search(WinNode* n, int k, Budget& b) {
    if (k > 0) {
        // Settle every smaller value first. That may pin the nimber down (to k-1 directly, or to
        // something lower along the way), in which case the answer is simply "no".
        if (decide(n, k - 1, b) == Tri::Pending)
            return Tri::Pending;
        if (n->nimber >= 0)
            return Tri::No;
    }
    if (!expand(n, b))
        return Tri::Pending;

    auto answered = [&](Tri t) {
        ++stats_.searches;
        if (k > 0)
            ++stats_.nimberSearches;
        if (onProgress)
            onProgress(stats_);
        return t;
    };
    auto found = [&](std::size_t at) {  // kids[at] has value k, so n's nimber is not k
        if (k == 0) {
            if (n->nimber == 0)
                throw std::runtime_error(
                    "winnability: seed says nimber 0 but a zero child exists: " + n->enc);
            n->zeroChild = static_cast<int>(at);
        }
        if (n->nimber < 0)
            n->notNimber |= 1u << k;
        return answered(Tri::No);
    };

    // Sort the children by what is known right now (so a resumed search re-ranks for free).
    struct Ranked {
        int tier, largest, total;
        std::size_t at;
    };
    std::vector<Ranked> order;
    for (std::size_t i = 0; i < n->kids.size(); ++i) {
        const WinEdge& e = n->kids[i];
        bool allResolved = true;
        int largest = 0, total = 0, target = e.offset ^ k, unknowns = 0;
        const WinNode* one = nullptr;
        for (const WinNode* p : e.parts) {
            allResolved = allResolved && p->resolved();
            largest = std::max(largest, p->lives);
            total += p->lives;
            if (p->nimber >= 0) {
                target ^= p->nimber;
            } else {
                ++unknowns;
                one = p;
            }
        }
        if (unknowns == 0) {
            if (target == 0)
                return found(i);  // a known child with value k
            continue;             // known, and not k
        }
        if (unknowns == 1 && one->isNot(target))
            continue;  // not k, whatever the part's nimber is (target 0: the part is winnable)
        // Open. Tier 3: win/loss known for every part, so only a nimber question is left -- the
        // costlier kind, taken after the children that still need a plain win/loss search (2).
        order.push_back({allResolved ? 3 : 2, largest, total, i});
    }
    std::stable_sort(order.begin(), order.end(), [](const Ranked& x, const Ranked& y) {
        if (x.tier != y.tier)
            return x.tier < y.tier;
        if (x.largest != y.largest)
            return x.largest < y.largest;
        return x.total < y.total;
    });

    // One attempt at an open child within its allowance: win/loss of its unresolved parts first
    // (smallest part first), then -- only if that leaves it undecided -- the nimber question.
    auto attempt = [&](const WinEdge& e, Budget& give) {
        std::vector<WinNode*> parts = e.parts;
        std::sort(parts.begin(), parts.end(),
                  [](const WinNode* x, const WinNode* y) { return x->lives < y->lives; });
        for (WinNode* p : parts)
            if (!p->resolved() && decide(p, 0, give) == Tri::Pending)
                return Tri::Pending;
        return childIs(e, k, give);
    };

    std::vector<std::size_t> open;
    for (const Ranked& r : order)
        open.push_back(r.at);
    for (Budget allowance = kFirstAllowance; !open.empty(); allowance *= 2) {
        std::vector<std::size_t> still;
        for (std::size_t at : open) {
            if (b <= 0 || outOfTime())
                return Tri::Pending;  // our own budget (or time) is spent; the caller will come back
            Budget give = std::min(allowance, b);
            const Budget before = give;
            const Tri t = attempt(n->kids[at], give);
            b -= before - give;
            if (t == Tri::Yes)
                return found(at);
            if (t == Tri::Pending) {
                ++stats_.suspensions;
                still.push_back(at);
            }
        }
        open = std::move(still);
    }

    // No child has value k, and the nimber is none of 0..k-1: it is k.
    if (n->nimber >= 0 ? n->nimber != k : (k == 0 && (n->notNimber & 1u)))
        throw std::runtime_error("winnability: seed contradicts the search at " + n->enc);
    n->nimber = k;
    return answered(Tri::Yes);
}

bool WinSolver::outOfTime() {
    if (!timedOut_ && deadline_ != Clock::time_point::max() && Clock::now() >= deadline_)
        timedOut_ = true;
    return timedOut_;
}

// The children hang off a synthetic node that is never indexed (no encoding, so no lookup can
// reach it): searching it for value 0 is exactly the search for a zero child, and its zeroChild
// is that child's index in the given list, since its kids are kept in the given order.
void WinSolver::startChoice(const std::vector<Position>& children) {
    nodes_.push_back(WinNode{});
    choice_ = &nodes_.back();
    choice_->id = nodes_.size() - 1;
    for (const Position& c : children)
        choice_->kids.push_back(resolveRaw(c));
    choice_->expanded = true;
}

WinSolver::Choice WinSolver::continueChoice(int& zeroIndex) {
    if (!choice_)
        throw std::runtime_error("winnability: continueChoice() before startChoice()");
    timedOut_ = false;
    Budget unlimited = kUnlimited;
    const Tri t = decide(choice_, 0, unlimited);
    if (t == Tri::Pending)
        return Choice::Pending;
    if (t == Tri::Yes)
        return Choice::NoZero;  // the synthetic parent's nimber is 0: no child is
    zeroIndex = choice_->zeroChild;
    return Choice::Zero;
}

WinSolver::Verdict WinSolver::solve(const Position& start) {
    if (solved_)
        throw std::runtime_error("winnability: solve() called twice");
    solved_ = true;
    const QuickCanonResult r = quickCanon(start);
    root_.offset = r.offset;
    for (const Component& comp : r.rep.components) {
        Position sub;
        sub.components.push_back(comp);
        root_.parts.push_back(nodeFor(sub));
    }
    Budget unlimited = kUnlimited;
    for (WinNode* p : root_.parts)
        if (!p->resolved())
            decide(p, 0, unlimited);
    Verdict v;
    v.winnable = childIs(root_, 0, unlimited) == Tri::No;
    bool allKnown = true;
    int value = root_.offset;
    for (const WinNode* p : root_.parts) {
        allKnown = allKnown && p->nimber >= 0;
        value ^= p->nimber;
    }
    v.nimber = allKnown ? value : -1;
    return v;
}

void WinSolver::closeCertificate(bool expandSeeded) {
    std::vector<WinNode*> stack(root_.parts.begin(), root_.parts.end());
    std::unordered_set<WinNode*> seen(stack.begin(), stack.end());
    Budget unlimited = kUnlimited;
    while (!stack.empty()) {
        WinNode* n = stack.back();
        stack.pop_back();
        if (!n->proved() && (expandSeeded || !n->seeded))
            search(n, 0, unlimited);
        for (const WinEdge* e : proofOf(n))
            for (WinNode* p : e->parts)
                if (seen.insert(p).second)
                    stack.push_back(p);
    }
}

// The nodes the evidence reaches from the start, parts before the nodes that cite them. Ordered by
// (lives, encoding) and then repaired into a dependency order, as the .sprout writer does -- so
// the byte stream is reproducible.
std::vector<const WinNode*> WinSolver::certificate() const {
    std::vector<const WinNode*> all;
    std::unordered_set<const WinNode*> seen;
    std::vector<const WinNode*> stack(root_.parts.begin(), root_.parts.end());
    for (const WinNode* p : stack)
        seen.insert(p);
    while (!stack.empty()) {
        const WinNode* n = stack.back();
        stack.pop_back();
        all.push_back(n);
        for (const WinEdge* e : proofOf(n))
            for (const WinNode* p : e->parts)
                if (seen.insert(p).second)
                    stack.push_back(p);
    }
    std::sort(all.begin(), all.end(), [](const WinNode* a, const WinNode* b) {
        return a->lives != b->lives ? a->lives < b->lives : a->enc < b->enc;
    });
    std::unordered_map<const WinNode*, std::size_t> slotOf;
    slotOf.reserve(all.size() * 2);
    std::vector<std::size_t> sorted(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        slotOf.emplace(all[i], i);
        sorted[i] = i;
    }
    std::vector<const WinNode*> order;
    order.reserve(all.size());
    for (std::size_t slot : dependencyOrder(sorted, [&](std::size_t s) {
             std::vector<std::size_t> deps;  // every part this node's proof cites
             for (const WinEdge* e : proofOf(all[s]))
                 for (const WinNode* p : e->parts)
                     deps.push_back(slotOf.at(p));
             return deps;
         }))
        order.push_back(all[slot]);
    return order;
}

// Win file layout (integers are LEB128 varints; encodings packed as in .sprout -- packed_io.hpp):
//   magic "SPRW", u8 version(=1), 8 bytes registry fingerprint (little-endian), varint N
//   N node records, parts before the nodes that cite them; record i is node index i:
//     packed encoding
//     varint status = (v << 1) | leaf     v = k + 1: nimber k;  v = 0: nimber unknown
//                                         leaf = 1: no evidence stored (value came from a seed)
//     [v == 0 only] varint notNimber      bit k set: nimber proven != k. Bit 0 is the winnable
//                                         bit and is always set; higher bits appear only where a
//                                         parent's evidence needed them.
//     [non-leaf only] varint edgeCount, then the edges -- ALL children for a nimber-0 node,
//       exactly ONE (a nimber-0 child) otherwise. An edge is the .sprout quick edge: the
//       parity-tagged part descriptor (packed_io.hpp's putEdgeParts) and a u8 offset (0..3).
//   the start position, as one edge with ABSOLUTE node indices: varint partCount, that many
//     varint indices, u8 offset.
std::size_t WinSolver::save(std::ostream& out) const {
    const std::vector<const WinNode*> order = certificate();
    std::unordered_map<const WinNode*, std::size_t> indexOf;
    indexOf.reserve(order.size() * 2);
    for (std::size_t i = 0; i < order.size(); ++i)
        indexOf.emplace(order[i], i);

    out.write(kWinMagic, sizeof(kWinMagic));
    putByte(out, kWinVersion);
    const std::uint64_t fp = registryFingerprint();
    for (int b = 0; b < 8; ++b)
        putByte(out, static_cast<std::uint8_t>((fp >> (8 * b)) & 0xFF));
    putVarint(out, order.size());

    for (std::size_t rank = 0; rank < order.size(); ++rank) {
        const WinNode* n = order[rank];
        putPackedString(out, n->enc);
        const std::uint64_t v = n->nimber < 0 ? 0 : static_cast<std::uint64_t>(n->nimber) + 1;
        putVarint(out, (v << 1) | (n->proved() ? 0 : 1));
        if (v == 0)
            putVarint(out, n->notNimber);
        if (!n->proved())
            continue;
        // Edges in a reproducible order: by their parts' indices, then offset.
        struct Out {
            std::vector<std::size_t> parts;
            int offset;
        };
        std::vector<Out> edges;
        for (const WinEdge* e : proofOf(n)) {
            Out o{{}, e->offset};
            for (const WinNode* p : e->parts)
                o.parts.push_back(indexOf.at(p));
            std::sort(o.parts.begin(), o.parts.end());
            edges.push_back(std::move(o));
        }
        std::sort(edges.begin(), edges.end(), [](const Out& a, const Out& b) {
            return a.parts != b.parts ? a.parts < b.parts : a.offset < b.offset;
        });
        putVarint(out, edges.size());
        for (const Out& e : edges) {
            putEdgeParts(out, rank, e.parts);
            putByte(out, static_cast<std::uint8_t>(e.offset & 3));
        }
    }
    putVarint(out, root_.parts.size());
    for (const WinNode* p : root_.parts)
        putVarint(out, indexOf.at(p));
    putByte(out, static_cast<std::uint8_t>(root_.offset & 3));
    return order.size();
}

std::size_t WinSolver::saveToFile(const std::string& path) const {
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("winnability: cannot open '" + path + "' for writing");
    return save(out);
}

WinDB loadWin(std::istream& in) {
    char magic[4];
    if (!in.read(magic, sizeof(magic)) || std::memcmp(magic, kWinMagic, sizeof(magic)) != 0)
        throw std::runtime_error("winnability: bad magic (not a win file)");
    if (getByte(in) != kWinVersion)
        throw std::runtime_error("winnability: unsupported version");
    WinDB db;
    for (int b = 0; b < 8; ++b)
        db.fingerprint_ |= static_cast<std::uint64_t>(getByte(in)) << (8 * b);
    const std::uint64_t count = getVarint(in);

    // A stored child's value, by the same rule the solver uses: 0 = zero, 1 = non-zero,
    // -1 = not decidable from what is stored. `nimberOut` gets the exact value when known.
    auto childValue = [&](const std::vector<std::size_t>& parts, int offset, int* nimberOut) {
        int c = offset, unknowns = 0;
        std::uint32_t mask = 0;
        for (std::size_t p : parts) {
            if (db.entries_[p].nimber >= 0) {
                c ^= db.entries_[p].nimber;
            } else {
                ++unknowns;
                mask = db.entries_[p].notNimber;
            }
        }
        if (nimberOut)
            *nimberOut = unknowns ? -1 : c;
        if (unknowns == 0)
            return c ? 1 : 0;
        return (unknowns == 1 && ((mask >> c) & 1u)) ? 1 : -1;  // the one unknown part is != c
    };

    for (std::uint64_t i = 0; i < count; ++i) {
        WinDB::Entry entry;
        entry.enc = getPackedString(in);
        const std::uint64_t status = getVarint(in);
        entry.leaf = (status & 1) != 0;
        entry.nimber = static_cast<int>(status >> 1) - 1;
        if (entry.nimber < 0) {
            entry.notNimber = static_cast<std::uint32_t>(getVarint(in));
            if (!(entry.notNimber & 1u))
                throw std::runtime_error("winnability: unknown-nimber node not marked winnable: " +
                                         entry.enc);
        }
        if (!entry.leaf) {
            const std::uint64_t edgeCount = getVarint(in);
            if (entry.nimber != 0 && edgeCount != 1)
                throw std::runtime_error("winnability: winnable node without exactly one child: " +
                                         entry.enc);
            for (std::uint64_t c = 0; c < edgeCount; ++c) {
                const std::vector<std::size_t> parts =
                    getEdgeParts(in, static_cast<std::size_t>(i));
                const int offset = getByte(in) & 3;
                const int want = entry.nimber == 0 ? 1 : 0;  // loss: all non-zero; win: a zero
                if (childValue(parts, offset, nullptr) != want)
                    throw std::runtime_error("winnability: stored evidence does not prove " +
                                             entry.enc);
            }
        }
        db.index_.emplace(entry.enc, static_cast<std::size_t>(i));
        db.entries_.push_back(std::move(entry));
    }

    std::vector<std::size_t> rootParts;
    const std::uint64_t rootCount = getVarint(in);
    for (std::uint64_t k = 0; k < rootCount; ++k) {
        const std::uint64_t idx = getVarint(in);
        if (idx >= count)
            throw std::runtime_error("winnability: root index out of range");
        rootParts.push_back(static_cast<std::size_t>(idx));
    }
    const int rootOffset = getByte(in) & 3;
    const int rv = childValue(rootParts, rootOffset, &db.rootNimber_);
    if (rv < 0)
        throw std::runtime_error("winnability: start position is not decided by the file");
    db.rootWinnable_ = rv == 1;
    return db;
}

WinDB loadWinFromFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("winnability: cannot open '" + path + "' for reading");
    return loadWin(in);
}

const WinDB::Entry* WinDB::find(const std::string& enc) const {
    const auto it = index_.find(enc);
    return it == index_.end() ? nullptr : &entries_[it->second];
}

}  // namespace stalks
