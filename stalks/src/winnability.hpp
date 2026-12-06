#pragma once
#include "position.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iosfwd>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace stalks {

// Winnability: is a position a win for the player to move (nimber != 0)? Unlike GameGraph, which
// values every position exactly (mex over ALL children), this stops at the first nimber-0 child:
// one is enough to prove a win, and the rest of that position's subtree is never touched. The
// price is that such a position's nimber stays unknown -- only "not 0" is established.
//
// What is known about a minimal quick-canon position is therefore either its nimber, or a set of
// values its nimber is proven NOT to be (`notNimber`, bit k = "nimber != k"). "Winnable" is bit 0;
// "unwinnable" is exactly nimber 0.
//
// A child of a move is a quick-canon representative (a sum of >= 1 minimal parts) plus the edge's
// nimber offset (0..3); its value is offset ^ XOR(parts). With c = offset ^ XOR(known parts) and U
// the parts whose nimber is unknown:
//   U empty   -> the child's nimber is c
//   |U| == 1  -> the child is zero exactly when that part's nimber is c. For c == 0 it is not
//                (the part is winnable); otherwise that is one targeted question, decide(part, c).
//   |U| >= 2  -> the smaller parts are valued exactly until one unknown remains.
//
// The one search behind all of it is decide(n, k): "is n's nimber exactly k?" -- true when n's
// nimber is no smaller value and NO child has value k; false as soon as one child has value k.
// decide(n, 0) is the win/loss search itself; a larger k is only asked when a parent cannot be
// decided without it, and an exact nimber is decide(n, 0), decide(n, 1), ... until one holds.
//
// BUDGETED ROUNDS. Searching children strictly one after another is a gamble: commit to the wrong
// child and its whole subtree is paid for before a cheap winning sibling is even looked at. So
// every search runs under a budget of new EXPANSIONS (move enumerations -- the expensive step). A
// node gives each of its open children a small allowance in priority order; a child that does not
// settle within it is suspended and the next one gets its turn; when all are suspended the
// allowance doubles. A search that runs out answers Pending. Nothing is lost by suspending: child
// lists and every established fact stay on the nodes, so resuming re-walks memory and repeats no
// quick-canon work. A wrong first pick therefore costs about what the right pick costs, not its
// own full subtree. (Where a node turns out to be nimber 0, every child has to be settled anyway,
// so the rounds cost nothing but the re-walks.)
//
// Positions are identified exactly as in GameGraph's Quick mode -- the same move enumerators and
// the same quickCanon -- so encodings here are interchangeable with a quick .sprout save's.

struct WinNode;

// One child: the minimal parts of its quick-canon representative, plus the edge offset.
struct WinEdge {
    std::vector<WinNode*> parts;
    int offset = 0;
};

struct WinNode {
    std::string enc;       // quick-canon encoding of one minimal subposition -- the identity
    int lives = 0;         // lives2() of the position, for search ordering and save order
    std::size_t id = 0;    // creation order
    int nimber = -1;       // Grundy value, or -1 when unknown
    std::uint32_t notNimber = 0;  // bit k: nimber proven != k (unused once nimber >= 0)
    bool seeded = false;   // what is known came (at least at first) from the seed

    // Filled the first time this node is searched: every distinct child, and -- once a nimber-0
    // child has been found -- which one. Together they are the evidence a win file stores: all of
    // `kids` for a nimber-0 node, kids[zeroChild] for a winnable one.
    bool expanded = false;
    std::vector<WinEdge> kids;
    int zeroChild = -1;

    bool resolved() const { return nimber >= 0 || (notNimber & 1u); }  // win/loss known
    bool isNot(int k) const { return nimber >= 0 ? nimber != k : ((notNimber >> k) & 1u) != 0; }
    bool proved() const { return expanded && (nimber == 0 || zeroChild >= 0); }
};

// What a seed knows about one minimal position (by its quick-canon encoding).
struct WinSeedValue {
    int nimber = -1;              // -1 = unknown
    std::uint32_t notNimber = 0;  // only meaningful when nimber < 0
};
using WinSeed = std::function<bool(const std::string& enc, WinSeedValue& out)>;

class WinSolver {
public:
    struct Verdict {
        bool winnable = false;
        int nimber = -1;  // the start's true nimber when it happens to be known, else -1
    };
    struct Stats {
        std::size_t nodes = 0;        // minimal positions seen (created)
        std::size_t seedHits = 0;     // of those, valued by the seed
        std::size_t expanded = 0;     // positions whose moves were enumerated
        std::size_t rawMoves = 0;     // moves applied while enumerating (before any dedup)
        std::size_t canonMisses = 0;  // quickCanon calls (distinct raw children)
        std::size_t searches = 0;     // decide(n, k) searches that reached an answer, all k
        std::size_t nimberSearches = 0;  // of those, k > 0 (forced by an undecidable child)
        std::size_t suspensions = 0;  // times a child ran out of its allowance and was set aside
        std::size_t exactValues = 0;  // positions valued exactly because a sum had >= 2 unknowns
    };

    explicit WinSolver(WinSeed seed = {}) : seed_(std::move(seed)) {}

    // Decide the start position. May be called once per solver.
    Verdict solve(const Position& start);

    // Make the evidence under the start complete: every node the proofs reach gets its own proof.
    // With `expandSeeded` false, seeded nodes are left as unproved leaves (their evidence lives in
    // the seed file); with it true they are searched too, so the result stands alone.
    void closeCertificate(bool expandSeeded);

    // Write the certificate (see winnability.cpp for the layout). Call closeCertificate first.
    // Returns the node count written.
    std::size_t save(std::ostream& out) const;
    std::size_t saveToFile(const std::string& path) const;

    const std::deque<WinNode>& nodes() const { return nodes_; }
    const Stats& stats() const { return stats_; }

    // Optional progress hook, called each time a search finishes.
    std::function<void(const Stats&)> onProgress;

    // A wall-clock limit for the searches that follow: once it passes, a search stops as though its
    // expansion budget had run out and answers Pending. Everything learned stays on the nodes, so
    // the next call resumes (the rounds' allowances start over; their results do not). An expansion
    // already under way finishes first. No limit unless set.
    using Clock = std::chrono::steady_clock;
    void setDeadline(Clock::time_point t) { deadline_ = t; }

    // Choosing a move: which of `children` (positions in any canon form -- e.g. a live position's
    // play-children) has value 0, if any? The children are searched in budgeted rounds exactly as a
    // node's own children are. startChoice once per list (it replaces any earlier list), then
    // continueChoice -- under a deadline, to keep each call short -- until it is not Pending. Zero
    // sets `zeroIndex` to that child's index in `children`; NoZero means every child is non-zero.
    // Independent of solve(); the same solver can choose many times, its knowledge accumulating.
    enum class Choice { Zero, NoZero, Pending };
    void startChoice(const std::vector<Position>& children);
    Choice continueChoice(int& zeroIndex);

private:
    enum class Tri { No, Yes, Pending };  // Pending: the budget ran out before an answer
    using Budget = long long;             // new expansions a call may still spend

    WinNode* nodeFor(const Position& minimal);
    WinEdge resolveRaw(const Position& raw);
    bool expand(WinNode* n, Budget& b);          // false: needed an expansion, none left
    Tri decide(WinNode* n, int k, Budget& b);    // is n's nimber exactly k? (memoized on the node)
    Tri search(WinNode* n, int k, Budget& b);    // the search behind decide, no memo check
    Tri childIs(const WinEdge& e, int k, Budget& b);  // is the child's value exactly k?
    Tri exact(WinNode* n, Budget& b);            // pin n's nimber: decide(n, 0), decide(n, 1), ...
    bool outOfTime();                            // the deadline has passed (latched per call)
    std::vector<const WinNode*> certificate() const;

    WinSeed seed_;
    std::deque<WinNode> nodes_;
    std::unordered_map<std::string_view, WinNode*> index_;
    std::unordered_map<std::string, WinEdge> rawCache_;  // raw child serialization -> edge
    WinEdge root_;
    bool solved_ = false;
    Stats stats_;
    Clock::time_point deadline_ = Clock::time_point::max();
    bool timedOut_ = false;
    WinNode* choice_ = nullptr;  // startChoice's synthetic parent: its kids are the given children
};

// A loaded win file: each stored minimal position's value, checked against its stored evidence
// while loading (a nimber-0 node's children must all be provably non-zero; any other non-leaf
// node's one child must be provably zero). A value oracle -- usable as a WinSeed.
class WinDB {
public:
    struct Entry {
        std::string enc;
        int nimber = -1;              // -1 = unknown
        std::uint32_t notNimber = 0;  // when unknown: bit k = nimber != k (bit 0 = winnable)
        bool leaf = false;            // stored without evidence (it came from a seed)
    };

    const std::vector<Entry>& entries() const { return entries_; }
    const Entry* find(const std::string& enc) const;
    std::uint64_t registryFingerprint() const { return fingerprint_; }
    bool rootWinnable() const { return rootWinnable_; }
    int rootNimber() const { return rootNimber_; }  // -1 when unknown

private:
    friend WinDB loadWin(std::istream& in);
    std::vector<Entry> entries_;
    std::unordered_map<std::string, std::size_t> index_;
    std::uint64_t fingerprint_ = 0;
    bool rootWinnable_ = false;
    int rootNimber_ = -1;
};

WinDB loadWin(std::istream& in);
WinDB loadWinFromFile(const std::string& path);

// A hash of the collections registry as quickCanon sees it. Quick-canon encodings are only
// comparable between runs that share it; a win file records the one it was built under. (Stored
// values stay TRUE under any registry -- a different registry only means different positions get
// looked up.)
std::uint64_t registryFingerprint();

}  // namespace stalks
