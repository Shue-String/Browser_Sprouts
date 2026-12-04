#include "savefile.hpp"

#include "canon.hpp"
#include "collections.hpp"
#include "encoding.hpp"
#include "packed_io.hpp"
#include "topo_order.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <functional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace stalks {

namespace {

constexpr char kMagic[4] = {'S', 'P', 'R', 'T'};
constexpr std::uint8_t kVersion = 1;

// Total lives of a stored minimal node, from its encoding (parsed once per node at save time).
// Used only to order nodes; the exact value is irrelevant, only that a child's is strictly smaller.
int livesOf(const std::string& enc) { return parsePosition(enc).lives2(); }

// The minimal-node component list a child edge points at: the child itself if it is minimal, or the
// child's subposition parts if it is a sum. Every returned node is a stored (minimal) node.
std::vector<const Node*> childComponents(const Node* child) {
    if (child->isSum())
        return {child->subpositions.begin(), child->subpositions.end()};
    return {child};
}

// The minimal (single-subposition) nodes reachable from `root` via child + subposition links.
// Every component a stored edge references is itself reachable (children of a reachable node, and a
// sum child's subpositions, are all followed), so the returned set is closed under edge references.
std::vector<const Node*> reachableMinimal(const Node* root) {
    std::vector<const Node*> out;
    std::unordered_set<const Node*> seen;
    std::vector<const Node*> stack{root};
    seen.insert(root);
    while (!stack.empty()) {
        const Node* n = stack.back();
        stack.pop_back();
        if (!n->isSum())
            out.push_back(n);
        for (const Node::Edge& e : n->edges)
            if (seen.insert(e.node).second)
                stack.push_back(e.node);
        for (const Node* s : n->subpositions)
            if (seen.insert(s).second)
                stack.push_back(s);
    }
    return out;
}

// Write a set of minimal nodes (and their edges) as a complete .sprout stream. `mins` must be closed
// under edge references -- every component of every edge is itself in `mins` -- which holds both for
// a whole graph's minimal nodes and for the reachable-from-a-root subset.
std::size_t writeMinimal(const GameGraph& g, std::vector<const Node*> mins, std::ostream& out) {
    // Order by ascending lives, tie-broken on the encoding for a reproducible byte stream, then
    // repair into a true topological order (every edge's components before the node). Lives alone
    // is not enough: a registry rewrite can send a child edge to a representative with EQUAL lives
    // (e.g. "2AB|2,4,AB" -> "2,233", both 12), which the tie-break could place after its parent.
    // The repair (dependencyOrder) leaves an already-valid order untouched.
    std::vector<int> lives(mins.size());
    for (std::size_t i = 0; i < mins.size(); ++i)
        lives[i] = livesOf(mins[i]->enc);

    std::vector<std::size_t> sorted(mins.size());
    for (std::size_t i = 0; i < sorted.size(); ++i)
        sorted[i] = i;
    std::sort(sorted.begin(), sorted.end(), [&](std::size_t a, std::size_t b) {
        if (lives[a] != lives[b])
            return lives[a] < lives[b];
        return mins[a]->enc < mins[b]->enc;
    });

    std::unordered_map<const Node*, std::size_t> slotOf;
    slotOf.reserve(mins.size() * 2);
    for (std::size_t i = 0; i < mins.size(); ++i)
        slotOf.emplace(mins[i], i);
    const std::vector<std::size_t> order = dependencyOrder(sorted, [&](std::size_t slot) {
        std::vector<std::size_t> deps;
        for (const Node::Edge& e : mins[slot]->edges)
            for (const Node* comp : childComponents(e.node))
                deps.push_back(slotOf.at(comp));
        return deps;
    });

    std::unordered_map<const Node*, std::size_t> indexOf;
    indexOf.reserve(mins.size() * 2);
    for (std::size_t rank = 0; rank < order.size(); ++rank)
        indexOf.emplace(mins[order[rank]], rank);

    const bool quick = (g.mode() == GameGraph::Mode::Quick);

    out.write(kMagic, sizeof(kMagic));
    putByte(out, kVersion);
    putByte(out, quick ? 1 : 0);
    putVarint(out, mins.size());

    for (std::size_t rank = 0; rank < order.size(); ++rank) {
        const Node* n = mins[order[rank]];
        putPackedString(out, n->enc);
        putVarint(out, n->edges.size());
        for (std::size_t c = 0; c < n->edges.size(); ++c) {
            std::vector<std::size_t> parts;  // each < rank (topologically earlier)
            for (const Node* comp : childComponents(n->edges[c].node))
                parts.push_back(indexOf.at(comp));
            putEdgeParts(out, rank, parts);
            if (quick)
                putByte(out, static_cast<std::uint8_t>(n->childOffset(c) & 3));
        }
    }
    return mins.size();
}

}  // namespace

std::size_t saveGraph(const GameGraph& g, std::ostream& out) {
    std::vector<const Node*> mins;
    for (const Node& n : g.nodes())
        if (!n.isSum())
            mins.push_back(&n);
    return writeMinimal(g, std::move(mins), out);
}

std::size_t saveSubgraph(const GameGraph& g, const Node* root, std::ostream& out) {
    return writeMinimal(g, reachableMinimal(root), out);
}

std::size_t saveGraphToFile(const GameGraph& g, const std::string& path) {
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("savefile: cannot open '" + path + "' for writing");
    return saveGraph(g, out);
}

std::size_t saveSubgraphToFile(const GameGraph& g, const Node* root, const std::string& path) {
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("savefile: cannot open '" + path + "' for writing");
    return saveSubgraph(g, root, out);
}

GameGraph::Mode scanSave(std::istream& in,
                         const std::function<void(std::size_t, const SaveNode&)>& onNode) {
    char magic[4];
    if (!in.read(magic, sizeof(magic)) || std::memcmp(magic, kMagic, sizeof(magic)) != 0)
        throw std::runtime_error("savefile: bad magic");
    const std::uint8_t version = getByte(in);
    if (version != kVersion)
        throw std::runtime_error("savefile: unsupported version");
    const bool quick = (getByte(in) == 1);

    const std::uint64_t count = getVarint(in);
    SaveNode node;
    for (std::uint64_t i = 0; i < count; ++i) {
        node.enc = getPackedString(in);
        node.edges.clear();
        const std::uint64_t childCount = getVarint(in);
        for (std::uint64_t c = 0; c < childCount; ++c) {
            SaveEdge e;
            e.parts = getEdgeParts(in, static_cast<std::size_t>(i));
            if (quick)
                e.offset = getByte(in) & 3;
            node.edges.push_back(std::move(e));
        }
        onNode(static_cast<std::size_t>(i), node);
    }
    return quick ? GameGraph::Mode::Quick : GameGraph::Mode::Exact;
}

SolvedDB loadGraph(std::istream& in) {
    SolvedDB db;
    db.mode_ = scanSave(in, [&](std::size_t i, const SaveNode& node) {
        // Recompute this node's value from its edges: mex over child nimbers, 1 + best move bounds.
        std::set<int> vals;
        int minChild = 0, maxChild = 0;
        bool haveChild = false;
        for (const SaveEdge& e : node.edges) {
            int nim = e.offset, mn = 0, mx = 0;  // the child value: XOR nimbers, sum move bounds
            for (std::size_t p : e.parts) {
                const SolvedDB::Value& cv = db.entries_[p].val;
                nim ^= cv.nimber;
                mn += cv.minMoves;
                mx += cv.maxMoves;
            }
            vals.insert(nim);
            minChild = haveChild ? std::min(minChild, mn) : mn;
            maxChild = haveChild ? std::max(maxChild, mx) : mx;
            haveChild = true;
        }

        SolvedDB::Value v;
        if (haveChild) {
            int m = 0;
            while (vals.count(m))
                ++m;
            v.nimber = m;
            v.minMoves = 1 + minChild;
            v.maxMoves = 1 + maxChild;
        }  // else terminal: 0/0/0

        db.index_.emplace(node.enc, i);
        db.entries_.push_back(SolvedDB::Entry{node.enc, v});
    });
    return db;
}

SolvedDB loadGraphFromFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("savefile: cannot open '" + path + "' for reading");
    return loadGraph(in);
}

const SolvedDB::Value* SolvedDB::findMinimal(const std::string& enc) const {
    const auto it = index_.find(enc);
    return it == index_.end() ? nullptr : &entries_[it->second].val;
}

bool SolvedDB::value(const Position& p, Value& out, int* offsetOut) const {
    Position rep;
    int offset = 0;
    if (mode_ == GameGraph::Mode::Quick) {
        const QuickCanonResult r = quickCanon(p);
        rep = r.rep;
        offset = r.offset;
    } else {
        rep = canonicalize(p);
    }
    if (offsetOut)
        *offsetOut = offset;

    Value acc;
    for (const Component& comp : rep.components) {
        Position one;
        one.components.push_back(comp);
        const Value* v = findMinimal(serialize(one));
        if (!v)
            return false;
        acc.nimber ^= v->nimber;
        acc.minMoves += v->minMoves;
        acc.maxMoves += v->maxMoves;
    }
    out = acc;
    return true;
}

}  // namespace stalks
