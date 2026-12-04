#include "moves.hpp"

#include "boundary.hpp"
#include "canon.hpp"
#include "encoding.hpp"
#include "labeled.hpp"
#include "unionfind.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <utility>

namespace stalks {

namespace {

// Moves work on the labeled form (labeled.hpp): tokens tagged with index-free membrane and joint
// identities, so walk surgery never has to remap occurrence indices or Dyck positions.

Slot memb(int label, int srcId = -1) { return Slot{MEMB, label, -1, srcId}; }

// The labeled form of a component a move is about to be made in. A move needs every membrane
// paired and no compressed pseudo-points -- except on the interior-move path (allowPseudo), where
// pseudo-points ride along as opaque slots.
LComp labeled(const Component& c, bool allowPseudo = false, const CompSrc* src = nullptr) {
    if (c.dead)
        throw EncodingError("cannot move in a dead component");
    LComp lc = toLabeled(c, src);
    if (lc.nextLabel != static_cast<int>(c.pairings.size()))
        throw EncodingError("move engine requires fully paired membranes (no bare 9s)");
    if (!allowPseudo)
        for (const auto& reg : lc.regions)
            for (const auto& w : reg)
                for (const Slot& s : w)
                    if (isPseudo(s.tok))
                        throw EncodingError("decompress pseudo-points before generating moves");
    return lc;
}

// Slacked pre-canon rotation: rotate `w` to its lexicographically least emitted form (first
// minimal shift on ties -- deterministic, not proven minimal across membrane labelings) and
// return that form.
Bnd normalizeWalk(LBnd& w) {
    Bnd bestKey = emitBnd(w);
    std::size_t best = 0;
    for (std::size_t s = 1; s < w.size(); ++s) {
        Bnd key = emitBnd(w, s);
        if (key < bestKey) {
            bestKey = std::move(key);
            best = s;
        }
    }
    if (best)
        std::rotate(w.begin(), w.begin() + static_cast<std::ptrdiff_t>(best), w.end());
    return bestKey;
}

// A region together with its emitted form (one Bnd per walk, in order) -- what regions are
// compared by. Carried along so no walk is re-emitted just to be compared.
struct KeyedRegion {
    LRegion reg;
    std::vector<Bnd> key;
};

// Rotate every walk canonically and sort the walks by emitted form.
KeyedRegion normalizedCopy(LRegion reg) {
    struct KeyedWalk {
        Bnd key;
        LBnd w;
    };
    std::vector<KeyedWalk> walks;
    walks.reserve(reg.size());
    for (auto& w : reg) {
        Bnd key = normalizeWalk(w);
        walks.push_back({std::move(key), std::move(w)});
    }
    std::sort(walks.begin(), walks.end(),
              [](const KeyedWalk& a, const KeyedWalk& b) { return a.key < b.key; });
    KeyedRegion out;
    out.reg.reserve(walks.size());
    out.key.reserve(walks.size());
    for (auto& kw : walks) {
        out.key.push_back(std::move(kw.key));
        out.reg.push_back(std::move(kw.w));
    }
    return out;
}

// Normalize a region in place -- walks rotated canonically and sorted, and the whole region
// mirrored if the mirrored form sorts strictly lower (old lesserOrder / flipReversedRegions) --
// and return its emitted form.
std::vector<Bnd> normalizeRegion(LRegion& reg) {
    LRegion mirror = reg;
    for (auto& w : mirror)
        std::reverse(w.begin(), w.end());
    KeyedRegion fwd = normalizedCopy(std::move(reg));
    KeyedRegion rev = normalizedCopy(std::move(mirror));
    KeyedRegion& best = (rev.key < fwd.key) ? rev : fwd;
    reg = std::move(best.reg);
    return std::move(best.key);
}

// Split into pairing-connected components (the oplus decomposition), sort each one's regions per
// the pre-canon rules (boundary count, then emitted form -- `keys`, parallel to ic.regions), and
// emit. Components come out ordered by the smallest region index they contain; each is paired
// with its provenance.
std::vector<std::pair<Component, CompSrc>> splitAndEmit(LComp&& ic,
                                                       std::vector<std::vector<Bnd>>&& keys) {
    const std::size_t n = ic.regions.size();
    if (n == 0) {
        Component dead;
        dead.dead = true;
        return {{std::move(dead), CompSrc{}}};
    }
    UnionFind uf(n);
    std::vector<int> firstRegionOfLabel(static_cast<std::size_t>(ic.nextLabel), -1);
    for (std::size_t r = 0; r < n; ++r)
        for (const auto& w : ic.regions[r])
            for (const Slot& s : w)
                if (s.label >= 0) {
                    if (static_cast<std::size_t>(s.label) >= firstRegionOfLabel.size())
                        firstRegionOfLabel.resize(static_cast<std::size_t>(s.label) + 1, -1);
                    int& first = firstRegionOfLabel[static_cast<std::size_t>(s.label)];
                    if (first < 0)
                        first = static_cast<int>(r);
                    else
                        uf.unite(first, static_cast<int>(r));
                }

    std::vector<int> groupOfRoot(n, -1);
    std::vector<std::vector<KeyedRegion>> groups;
    for (std::size_t r = 0; r < n; ++r) {
        int& g = groupOfRoot[static_cast<std::size_t>(uf.find(static_cast<int>(r)))];
        if (g < 0) {
            g = static_cast<int>(groups.size());
            groups.emplace_back();
        }
        groups[static_cast<std::size_t>(g)].push_back(
            {std::move(ic.regions[r]), std::move(keys[r])});
    }

    std::vector<std::pair<Component, CompSrc>> out;
    out.reserve(groups.size());
    for (auto& regs : groups) {
        std::sort(regs.begin(), regs.end(), [](const KeyedRegion& a, const KeyedRegion& b) {
            if (a.reg.size() != b.reg.size())
                return a.reg.size() < b.reg.size();
            return a.key < b.key;
        });
        std::vector<LRegion> ordered;
        ordered.reserve(regs.size());
        for (auto& kr : regs)
            ordered.push_back(std::move(kr.reg));
        CompSrc src;
        Component c = fromLabeled(ordered, &src, /*requirePaired=*/true);
        out.emplace_back(std::move(c), std::move(src));
    }
    return out;
}

// Common move tail: cleanup to fixpoint, normalize every region, split into pairing-connected
// components. Each emitted piece carries its provenance (parallel to its regions). Consumes `ic`.
std::vector<std::pair<Component, CompSrc>> finishComponent(LComp& ic) {
    cleanup(ic, /*specialsDie=*/true);
    std::vector<std::vector<Bnd>> keys;
    keys.reserve(ic.regions.size());
    for (auto& reg : ic.regions)
        keys.push_back(normalizeRegion(reg));
    return splitAndEmit(std::move(ic), std::move(keys));
}

// Drop provenance from a finishComponent result (for the untracked public API).
std::vector<Component> stripSrc(std::vector<std::pair<Component, CompSrc>>&& v) {
    std::vector<Component> out;
    out.reserve(v.size());
    for (auto& [c, s] : v) {
        (void)s;
        out.push_back(std::move(c));
    }
    return out;
}

// Splice the pieces produced by a move on component `comp` back into a full position,
// dropping dead pieces unless the whole child is dead (then a single phi remains).
Position spliceChild(const Position& p, std::size_t comp,
                     const std::vector<Component>& pieces) {
    Position child;
    for (std::size_t q = 0; q < p.components.size(); ++q) {
        if (q == comp) {
            for (const auto& pc : pieces)
                if (!pc.dead)
                    child.components.push_back(pc);
        } else if (!p.components[q].dead) {
            child.components.push_back(p.components[q]);
        }
    }
    if (child.components.empty()) {
        Component dead;
        dead.dead = true;
        child.components.push_back(dead);
    }
    return child;
}

// spliceChild carrying provenance: the moved component's tracked pieces bring their own CompSrc;
// every other (live) component carries its parent provenance parent.src[q] through unchanged.
// Fills `child` (component + provenance pushed together via TrackedCanon::push_back, so they
// can't drift apart).
void spliceChildTracked(const TrackedCanon& parent, std::size_t comp,
                        const std::vector<std::pair<Component, CompSrc>>& pieces,
                        TrackedCanon& child) {
    const Position& p = parent.pos;
    for (std::size_t q = 0; q < p.components.size(); ++q) {
        if (q == comp) {
            for (const auto& [pc, ps] : pieces)
                if (!pc.dead)
                    child.push_back(pc, ps);
        } else if (!p.components[q].dead) {
            child.push_back(p.components[q], parent.src[q]);
        }
    }
    if (child.pos.components.empty()) {
        Component dead;
        dead.dead = true;
        child.push_back(std::move(dead), CompSrc{});
    }
}

// Every interior move on a compressed pseudo-point of `p` (paper rewrites (3q*)=(q*), (4q*)=(q*),
// (5q*)=(2q*), (6q*)=(3q*)), applied to the compressed form directly: fn(raw child, tag).
template <class Fn>
void forEachInteriorMove(const Position& p, Fn&& fn) {
    for (std::size_t k = 0; k < p.components.size(); ++k) {
        const Component& c = p.components[k];
        if (c.dead)
            continue;
        std::optional<LComp> base;  // labeled on the first pseudo-point; each move takes a copy
        for (std::uint32_t r = 0; r < c.regions.size(); ++r) {
            for (std::uint32_t b = 0; b < c.regions[r].size(); ++b) {
                const Bnd& w = c.regions[r][b];
                for (int pos = 0; pos < static_cast<int>(w.size()); ++pos) {
                    const Token t = w[static_cast<std::size_t>(pos)];
                    if (!isPseudo(t))
                        continue;
                    if (!base)
                        base = labeled(c, /*allowPseudo=*/true);
                    LComp ic = *base;
                    LBnd& tw = ic.regions[r][b];
                    switch (t) {
                        case DISA:
                        case HOLL:  // (3q*)=(q*), (4q*)=(q*): the pseudo-point is removed
                            tw.erase(tw.begin() + pos);
                            break;
                        case SPLIT:  // (5q*)=(2q*)
                            tw[static_cast<std::size_t>(pos)] = Slot{SCAB, -1, -1};
                            break;
                        default:  // TRIP: (6q*)=(3q*)
                            tw[static_cast<std::size_t>(pos)] = Slot{DISA, -1, -1};
                            break;
                    }
                    fn(spliceChild(p, k, stripSrc(finishComponent(ic))),
                       MoveTag{MoveKind::InteriorPseudo, k, r, b, 0, 0, 0, pos, 0});
                }
            }
        }
    }
}

// Gathers the children of one parent: each raw (post-move) position is canonicalized and
// validated, and the first move reaching each distinct (child, packed special-point movetype) is
// kept. `tagBase` is the position the moves' indices refer to (for enclosure/join/external moves,
// the decompressed parent).
class ChildCollector {
public:
    ChildCollector(const Position& parent, const Position& tagBase)
        : parent_(parent), tagBase_(tagBase), special_(hasSpecialPoint(parent)) {}

    void add(Position&& raw, const MoveTag& tag) {
        Position child = canonicalize(raw);
        child.validate();
        int packed = 0;
        if (special_)
            packed = packMovetypes(
                specialPointMovetypes(parent_, edgeTagFromMoveTag(tagBase_, tag), child));
        if (seen_.insert({serialize(child), packed}).second)
            children.emplace_back(std::move(child), tag);
    }

    // The collected children without their tags.
    std::vector<Position> positions() {
        std::vector<Position> out;
        out.reserve(children.size());
        for (auto& [child, tag] : children) {
            (void)tag;
            out.push_back(std::move(child));
        }
        return out;
    }

    std::vector<std::pair<Position, MoveTag>> children;

private:
    const Position& parent_;
    const Position& tagBase_;
    bool special_;
    std::set<std::pair<std::string, int>> seen_;
};

} // namespace

MoveTag moveTag(std::size_t component, const Enclosure& m) {
    return MoveTag{MoveKind::Enclosure, component, m.region, m.boundary, m.mask, 0, 0, m.i, m.j};
}
MoveTag moveTag(std::size_t component, const Join& m) {
    return MoveTag{MoveKind::Join, component, m.region, 0, 0, m.b1, m.b2, m.i, m.j};
}
MoveTag moveTag(std::size_t component, const External& m) {
    return MoveTag{MoveKind::External, component, 0, 0, 0, 0, 0, 0, 0, m};
}

// Enclosure surgery on an already-labeled component (taken by value: the surgery consumes it).
// The returned pieces carry provenance parallel to their regions.
static std::vector<std::pair<Component, CompSrc>> applyEnclosureOn(LComp ic, const Enclosure& m) {
    if (m.region >= ic.regions.size())
        throw EncodingError("enclosure region index out of range");
    LRegion& reg = ic.regions[m.region];
    if (m.boundary >= reg.size())
        throw EncodingError("enclosure boundary index out of range");
    const LBnd w = reg[m.boundary];
    const int n = static_cast<int>(w.size());
    int i = m.i;
    int j = m.j;
    if (i > j)
        std::swap(i, j);
    if (i < 0 || j >= n)
        throw EncodingError("enclosure endpoint out of range");
    const std::size_t others = reg.size() - 1;
    if (others >= 32 || m.mask >= (1u << others))
        throw EncodingError("enclosure mask out of range");

    std::set<int> deadLabels;
    LBnd L, R;

    if (i == j) {
        // Self-connection. The two arcs are the endpoint's two sides of the new loop.
        const Slot p = w[static_cast<std::size_t>(i)];
        if (p.tok == SPOT) {
            if (n != 1)
                throw EncodingError("spot on a multi-token boundary");
            // Spot and the generated vertex both become membrane pairs: [AB / AB]. The spot
            // survives (its membrane keeps its srcId); the loop's midpoint is generated.
            const int pl = ic.nextLabel++;
            const int g = ic.nextLabel++;
            L = {memb(pl, p.srcId), memb(g, GEN_SRC)};
            R = {memb(pl, p.srcId), memb(g, GEN_SRC)};
        } else if (p.tok == APPE) {
            // The appendage is full (dead); the loop's inside holds only the generated
            // membrane, the outside keeps the walk with gen at the appendage's slot.
            const int g = ic.nextLabel++;
            L = {memb(g, GEN_SRC)};
            R = w;
            R[static_cast<std::size_t>(i)] = memb(g, GEN_SRC);
        } else {
            throw EncodingError("only spots and appendages can self-connect");
        }
    } else {
        const Slot p1 = w[static_cast<std::size_t>(i)];
        const Slot p2 = w[static_cast<std::size_t>(j)];
        if (p1.jointId >= 0 && p1.jointId == p2.jointId)
            throw EncodingError("cannot connect a joint to its own other side");

        LBnd arc1(w.begin() + i + 1, w.begin() + j);
        LBnd arc2(w.begin() + j + 1, w.end());
        arc2.insert(arc2.end(), w.begin(), w.begin() + i);

        // Endpoint consumption, derived from corner geometry: the cut splits the
        // endpoint's corner between the two new regions. An appendage (deg 1 -> 2)
        // keeps one corner on each side and becomes a membrane pair; scabs, membranes
        // and joint halves reach full degree and die. A consumed membrane also kills
        // its partner occurrence cross-region; a consumed joint half kills the other
        // visit on this walk.
        std::set<int> deadJoints;
        auto consume = [&](const Slot& p) -> int {
            switch (p.tok) {
                case SPOT:
                    throw EncodingError("spot on a multi-token boundary");
                case APPE:
                    return ic.nextLabel++;
                case SCAB:
                    return -1;
                case MEMB:
                    deadLabels.insert(p.label);
                    return -1;
                default:  // joint half
                    deadJoints.insert(p.jointId);
                    return -1;
            }
        };
        const int rem1 = consume(p1);
        const int rem2 = consume(p2);
        auto scrub = [&](LBnd& a) {
            std::erase_if(a, [&](const Slot& it) {
                return it.jointId >= 0 && deadJoints.count(it.jointId) > 0;
            });
        };
        scrub(arc1);
        scrub(arc2);

        // Transmute: a joint with one visit on each arc now separates the two new
        // regions and becomes a membrane pair.
        std::set<int> inArc1;
        for (const auto& it : arc1)
            if (it.jointId >= 0)
                inArc1.insert(it.jointId);
        std::map<int, int> splitLabel;
        for (auto& it : arc2)
            if (it.jointId >= 0 && inArc1.count(it.jointId) > 0)
                splitLabel.try_emplace(it.jointId, 0);
        for (auto& [id, lbl] : splitLabel)
            lbl = ic.nextLabel++;
        auto transmute = [&](LBnd& a) {
            for (auto& it : a) {
                if (it.jointId >= 0) {
                    const auto found = splitLabel.find(it.jointId);
                    if (found != splitLabel.end())
                        it = memb(found->second, it.srcId);  // joint half survives -> keep srcId
                }
            }
        };
        transmute(arc1);
        transmute(arc2);

        // L: p1's remnant, arc1, p2's remnant, gen; R: p2's remnant, arc2, p1's
        // remnant, gen (consistent walk direction per region).
        const int g = ic.nextLabel++;
        if (rem1 >= 0)
            L.push_back(memb(rem1, p1.srcId));  // appendage endpoint survives -> keep srcId
        L.insert(L.end(), arc1.begin(), arc1.end());
        if (rem2 >= 0)
            L.push_back(memb(rem2, p2.srcId));
        L.push_back(memb(g, GEN_SRC));
        if (rem2 >= 0)
            R.push_back(memb(rem2, p2.srcId));
        R.insert(R.end(), arc2.begin(), arc2.end());
        if (rem1 >= 0)
            R.push_back(memb(rem1, p1.srcId));
        R.push_back(memb(g, GEN_SRC));
    }

    // Distribute the region's other boundaries per the mask; L replaces the old
    // region in place, R is appended (so other regions keep their indices).
    LRegion Lreg, Rreg;
    Rreg.push_back(std::move(R));
    std::uint32_t bit = 0;
    for (std::size_t b2 = 0; b2 < reg.size(); ++b2) {
        if (b2 == m.boundary) {
            Lreg.push_back(std::move(L));
            continue;
        }
        if ((m.mask >> bit) & 1u)
            Rreg.push_back(reg[b2]);
        else
            Lreg.push_back(reg[b2]);
        ++bit;
    }
    ic.regions[m.region] = std::move(Lreg);
    ic.regions.push_back(std::move(Rreg));

    // Consumed membranes take their partner occurrences with them.
    for (auto& reg2 : ic.regions)
        for (auto& w2 : reg2)
            std::erase_if(w2, [&](const Slot& it) {
                return it.label >= 0 && deadLabels.count(it.label) > 0;
            });

    return finishComponent(ic);
}

std::vector<Component> applyEnclosure(const Component& c, const Enclosure& m) {
    return stripSrc(applyEnclosureOn(labeled(c), m));
}

std::vector<std::pair<Component, CompSrc>>
applyEnclosureTracked(const Component& c, const CompSrc& src, const Enclosure& m) {
    return applyEnclosureOn(labeled(c, /*allowPseudo=*/false, &src), m);
}

Position applyEnclosure(const Position& p, std::size_t comp, const Enclosure& m) {
    if (comp >= p.components.size())
        throw EncodingError("component index out of range");
    return spliceChild(p, comp, applyEnclosure(p.components[comp], m));
}

TrackedCanon enclosureChildTracked(const TrackedCanon& parent, std::size_t comp,
                                   const Enclosure& m) {
    if (comp >= parent.pos.components.size())
        throw EncodingError("component index out of range");
    TrackedCanon child;
    spliceChildTracked(parent, comp,
                       applyEnclosureTracked(parent.pos.components[comp], parent.src[comp], m),
                       child);
    return canonicalizeDecompressedTracked(child);
}

// Whether `w` has no membrane and no joint tokens -- i.e. every token is plain, unpaired content
// (a bare SPOT/SCAB/appendage-as-passive-occupant/compressed pseudo-point). Such a boundary has no
// identity beyond its own content: nothing elsewhere references it (unlike a membrane, whose
// partner occurrence cares which physical boundary it is, or a joint, whose two visits must stay
// matched). Mirrors canon.cpp's isTrivialBnd at the pre-move raw-token level.
static bool swapSafeBnd(const Bnd& w) {
    for (Token t : w)
        if (t == MEMB || isJoint(t))
            return false;
    return true;
}

// Mask values to try when distributing a region's "other" boundaries (every boundary except
// `boundary`, in ascending index order -- matching applyEnclosureOn's bit assignment) between an
// enclosure move's two new regions. Naively every value in [0, 2^others) is a candidate -- but when
// several "other" boundaries are byte-identical AND swap-safe (see swapSafeBnd), which specific
// ones land on which side is unobservable in the result: only the COUNT assigned to each side can
// distinguish it (canonicalize() already treats a region's boundaries as an unordered multiset, so
// two masks differing only by which identical boundary got which bit produce the same canonical
// child). So a run of k identical swap-safe "others" collapses from 2^k sub-assignments to k+1 (one
// representative per count) instead of every subset; the full mask list is the cartesian product of
// that per-run reduction, covering every result up to relabeling the identical group -- exact, not
// an approximation. Non-swap-safe boundaries (and singleton runs) keep both bit values, exactly as
// before. This is what keeps e.g. an isolated-spot position's enclosure enumeration (every spot can
// self-enclose, distributing the OTHER n-1 identical spots) from blowing up as 2^(n-1) per spot.
static std::vector<std::uint32_t> enclosureMasks(const std::vector<Bnd>& reg, std::size_t boundary) {
    std::vector<std::size_t> otherBit;  // otherBit[bit] = region boundary index for that bit
    otherBit.reserve(reg.size() > 0 ? reg.size() - 1 : 0);
    for (std::size_t b2 = 0; b2 < reg.size(); ++b2)
        if (b2 != boundary)
            otherBit.push_back(b2);

    // Runs: identical-content swap-safe "others" share a run (their bits are interchangeable);
    // everything else is its own singleton run (both bit values matter).
    std::vector<std::vector<std::size_t>> runs;  // bit indices (into otherBit), per run
    std::map<Bnd, std::size_t> runOf;
    for (std::size_t bit = 0; bit < otherBit.size(); ++bit) {
        const Bnd& w = reg[otherBit[bit]];
        if (!swapSafeBnd(w)) {
            runs.push_back({bit});
            continue;
        }
        const auto [it, inserted] = runOf.try_emplace(w, runs.size());
        if (inserted)
            runs.push_back({});
        runs[it->second].push_back(bit);
    }

    // Cartesian product across runs: a singleton contributes both bit values; a run of size k > 1
    // contributes k+1 choices, one per count, using its first `count` bit-indices as the fixed
    // representative subset (any choice within the run is equivalent).
    std::vector<std::uint32_t> masks{0u};
    for (const auto& run : runs) {
        std::vector<std::uint32_t> choices;
        if (run.size() == 1) {
            choices = {0u, 1u << run[0]};
        } else {
            choices.reserve(run.size() + 1);
            std::uint32_t bits = 0;
            choices.push_back(bits);
            for (std::size_t i = 0; i < run.size(); ++i) {
                bits |= (1u << run[i]);
                choices.push_back(bits);
            }
        }
        std::vector<std::uint32_t> next;
        next.reserve(masks.size() * choices.size());
        for (std::uint32_t m : masks)
            for (std::uint32_t ch : choices)
                next.push_back(m | ch);
        masks = std::move(next);
    }
    return masks;
}

std::vector<Enclosure> enclosureMoves(const Component& c) {
    std::vector<Enclosure> out;
    if (c.dead)
        return out;
    for (std::uint32_t r = 0; r < c.regions.size(); ++r) {
        const std::size_t others = c.regions[r].size() - 1;
        if (others >= 32)
            throw EncodingError("too many boundaries in one region");
        for (std::uint32_t b = 0; b < c.regions[r].size(); ++b) {
            const Bnd& w = c.regions[r][b];
            const int n = static_cast<int>(w.size());
            for (Token t : w)
                if (isPseudo(t))
                    throw EncodingError("decompress pseudo-points before generating moves");
            const std::vector<std::uint32_t> masks = enclosureMasks(c.regions[r], b);
            std::vector<int> jid(w.size(), -1);
            const auto pairs = jointPairs(w);
            for (int k = 0; k < static_cast<int>(pairs.size()); ++k) {
                jid[static_cast<std::size_t>(pairs[k].first)] = k;
                jid[static_cast<std::size_t>(pairs[k].second)] = k;
            }
            for (int i = 0; i < n; ++i) {
                const Token ti = w[static_cast<std::size_t>(i)];
                if ((ti == SPOT && n == 1) || ti == APPE)
                    for (std::uint32_t mask : masks)
                        out.push_back({r, b, i, i, mask});
                if (ti == SPOT)
                    continue;
                for (int j = i + 1; j < n; ++j) {
                    if (w[static_cast<std::size_t>(j)] == SPOT)
                        continue;
                    if (jid[static_cast<std::size_t>(i)] >= 0 &&
                        jid[static_cast<std::size_t>(i)] == jid[static_cast<std::size_t>(j)])
                        continue;
                    for (std::uint32_t mask : masks)
                        out.push_back({r, b, i, j, mask});
                }
            }
        }
    }
    return out;
}

// Every distinct child of `p` reachable by a single enclosure move -- the enclosure-only
// counterpart of childrenAll. The live solver never calls this (graph.cpp expands moves directly
// and the analysis path goes through childrenAll); it lets the tests exercise the enclosure path
// on its own.
std::vector<Position> enclosureChildren(const Position& p) {
    ChildCollector kids(p, p);
    for (std::size_t k = 0; k < p.components.size(); ++k) {
        if (p.components[k].dead)
            continue;
        for (const auto& mv : enclosureMoves(p.components[k]))
            kids.add(applyEnclosure(p, k, mv), moveTag(k, mv));
    }
    return kids.positions();
}

// Join surgery on an already-labeled component (see applyEnclosureOn).
static std::vector<std::pair<Component, CompSrc>> applyJoinOn(LComp ic, const Join& m) {
    if (m.region >= ic.regions.size())
        throw EncodingError("join region index out of range");
    LRegion& reg = ic.regions[m.region];
    if (m.b1 >= reg.size() || m.b2 >= reg.size())
        throw EncodingError("join boundary index out of range");
    if (m.b1 == m.b2)
        throw EncodingError("join requires two distinct boundaries (use enclosure)");
    const LBnd w1 = reg[m.b1];
    const LBnd w2 = reg[m.b2];
    const int n1 = static_cast<int>(w1.size());
    const int n2 = static_cast<int>(w2.size());
    if (m.i < 0 || m.i >= n1 || m.j < 0 || m.j >= n2)
        throw EncodingError("join endpoint out of range");

    const Slot p1 = w1[static_cast<std::size_t>(m.i)];
    const Slot p2 = w2[static_cast<std::size_t>(m.j)];
    if (p1.tok == SPOT && n1 != 1)
        throw EncodingError("spot on a multi-token boundary");
    if (p2.tok == SPOT && n2 != 1)
        throw EncodingError("spot on a multi-token boundary");

    std::set<int> deadLabels;
    std::set<int> deadJoints;

    // The endpoint gains one edge. Its remaining corners dictate its fate (see the join
    // notes): a spot becomes a single appendage in place; a connected appendage becomes a
    // joint wrapping the rest of its own boundary (a distal -> scab when nothing is left,
    // handled by chop); scabs/membranes/joint-halves reach full degree and vanish. `open`
    // and `close` bracket the endpoint's own boundary remnant.
    auto consume = [&](const Slot& p, LBnd& open, LBnd& close) {
        switch (p.tok) {
            case SPOT:
                open = {Slot{APPE, -1, -1, p.srcId}};  // spot survives as an appendage
                close = {};
                break;
            case APPE: {
                const int jj = ic.nextJoint++;
                // Appendage survives as a joint wrapping its own remnant; both visits are it.
                open = {Slot{JOINTSTART, -1, jj, p.srcId}};
                close = {Slot{JOINTSTART, -1, jj, p.srcId}};
                break;
            }
            case SCAB:
                open = {};
                close = {};
                break;
            case MEMB:
                deadLabels.insert(p.label);
                open = {};
                close = {};
                break;
            default:  // joint half: the whole joint (both visits) is consumed
                deadJoints.insert(p.jointId);
                open = {};
                close = {};
                break;
        }
    };

    LBnd e1open, e1close, e2open, e2close;
    consume(p1, e1open, e1close);
    consume(p2, e2open, e2close);

    // b1 is the connector: rotate it to just after p1 (p1 removed), wrap with p1's
    // brackets. The generated joint g wraps this connector.
    LBnd brest1;
    brest1.reserve(static_cast<std::size_t>(n1 - 1));
    for (int k = 1; k < n1; ++k)
        brest1.push_back(w1[static_cast<std::size_t>((m.i + k) % n1)]);

    LBnd connector = e1open;
    connector.insert(connector.end(), brest1.begin(), brest1.end());
    connector.insert(connector.end(), e1close.begin(), e1close.end());

    // b2 is the host: keep its own remnant split around p2 (in place, so a joint of b2
    // wrapping p2 correctly wraps the whole splice).
    LBnd before2(w2.begin(), w2.begin() + m.j);
    LBnd after2(w2.begin() + m.j + 1, w2.end());

    const int gJ = ic.nextJoint++;
    LBnd merged;
    merged.insert(merged.end(), before2.begin(), before2.end());
    merged.insert(merged.end(), e2open.begin(), e2open.end());
    merged.push_back(Slot{JOINTSTART, -1, gJ, GEN_SRC});  // g first visit (generated joint)
    merged.insert(merged.end(), connector.begin(), connector.end());
    merged.push_back(Slot{JOINTSTART, -1, gJ, GEN_SRC});  // g second visit
    merged.insert(merged.end(), e2close.begin(), e2close.end());
    merged.insert(merged.end(), after2.begin(), after2.end());

    // A consumed joint-half takes its partner visit (which now lives in `merged`) along.
    std::erase_if(merged, [&](const Slot& it) {
        return it.jointId >= 0 && deadJoints.count(it.jointId) > 0;
    });

    // Replace b1 and b2 with the fused boundary; other boundaries of the region stay.
    LRegion newReg;
    newReg.push_back(std::move(merged));
    for (int b = 0; b < static_cast<int>(reg.size()); ++b)
        if (b != static_cast<int>(m.b1) && b != static_cast<int>(m.b2))
            newReg.push_back(reg[static_cast<std::size_t>(b)]);
    ic.regions[m.region] = std::move(newReg);

    // Consumed membranes take their partner occurrences (cross-region) with them.
    for (auto& reg2 : ic.regions)
        for (auto& w : reg2)
            std::erase_if(w, [&](const Slot& it) {
                return it.label >= 0 && deadLabels.count(it.label) > 0;
            });

    return finishComponent(ic);
}

std::vector<Component> applyJoin(const Component& c, const Join& m) {
    return stripSrc(applyJoinOn(labeled(c), m));
}

std::vector<std::pair<Component, CompSrc>>
applyJoinTracked(const Component& c, const CompSrc& src, const Join& m) {
    return applyJoinOn(labeled(c, /*allowPseudo=*/false, &src), m);
}

Position applyJoin(const Position& p, std::size_t comp, const Join& m) {
    if (comp >= p.components.size())
        throw EncodingError("component index out of range");
    return spliceChild(p, comp, applyJoin(p.components[comp], m));
}

TrackedCanon joinChildTracked(const TrackedCanon& parent, std::size_t comp, const Join& m) {
    if (comp >= parent.pos.components.size())
        throw EncodingError("component index out of range");
    TrackedCanon child;
    spliceChildTracked(parent, comp,
                       applyJoinTracked(parent.pos.components[comp], parent.src[comp], m), child);
    return canonicalizeDecompressedTracked(child);
}

std::vector<Join> joinMoves(const Component& c) {
    std::vector<Join> out;
    if (c.dead)
        return out;
    for (std::uint32_t r = 0; r < c.regions.size(); ++r) {
        const auto& reg = c.regions[r];
        for (std::uint32_t b1 = 0; b1 < reg.size(); ++b1) {
            for (Token t : reg[b1])
                if (isPseudo(t))
                    throw EncodingError("decompress pseudo-points before generating moves");
            for (std::uint32_t b2 = b1 + 1; b2 < reg.size(); ++b2) {
                const int n1 = static_cast<int>(reg[b1].size());
                const int n2 = static_cast<int>(reg[b2].size());
                for (int i = 0; i < n1; ++i)
                    for (int j = 0; j < n2; ++j)
                        out.push_back({r, b1, b2, i, j});
            }
        }
    }
    return out;
}

// Every distinct child of `p` reachable by a single join move -- the join-only counterpart of
// enclosureChildren (see there).
std::vector<Position> joinChildren(const Position& p) {
    ChildCollector kids(p, p);
    for (std::size_t k = 0; k < p.components.size(); ++k) {
        if (p.components[k].dead)
            continue;
        for (const auto& mv : joinMoves(p.components[k]))
            kids.add(applyJoin(p, k, mv), moveTag(k, mv));
    }
    return kids.positions();
}

// A movetype-1/2 move: 1-2 special points, each independently resolved to vanish (erased) or
// become a scab (transmuted in place), applied together in one pass, then cleaned up/normalized
// exactly as any other move. Scab transmutes happen before removals (index-preserving); removals
// happen in descending-index order per boundary, so an earlier removal never invalidates a later
// target's index in the same boundary.
static std::vector<Component> applyExternalOn(LComp ic, const External& m) {

    std::vector<ExternalTarget> targets{m.first};
    if (m.second.outcome != 0)
        targets.push_back(m.second);
    if (targets.size() == 2 && targets[0].region == targets[1].region &&
        targets[0].boundary == targets[1].boundary && targets[0].idx == targets[1].idx)
        throw EncodingError("external move targets cannot be the same position twice");

    for (const auto& t : targets) {
        if (t.region >= ic.regions.size())
            throw EncodingError("external region index out of range");
        const LRegion& reg = ic.regions[t.region];
        if (t.boundary >= reg.size())
            throw EncodingError("external boundary index out of range");
        const LBnd& w = reg[t.boundary];
        if (t.idx < 0 || static_cast<std::size_t>(t.idx) >= w.size())
            throw EncodingError("external token index out of range");
        if (!isSpecialPoint(w[static_cast<std::size_t>(t.idx)].tok))
            throw EncodingError("external move target is not a special point");
        if (t.outcome != 1 && t.outcome != 2)
            throw EncodingError("external move outcome must be 1 or 2");
    }

    for (const auto& t : targets)
        if (t.outcome == 2)
            ic.regions[t.region][t.boundary][static_cast<std::size_t>(t.idx)] =
                Slot{SCAB, -1, -1};

    std::vector<ExternalTarget> removals;
    for (const auto& t : targets)
        if (t.outcome == 1)
            removals.push_back(t);
    std::sort(removals.begin(), removals.end(), [](const ExternalTarget& a, const ExternalTarget& b) {
        if (a.region != b.region)
            return a.region < b.region;
        if (a.boundary != b.boundary)
            return a.boundary < b.boundary;
        return a.idx > b.idx;
    });
    for (const auto& t : removals) {
        LBnd& w = ic.regions[t.region][t.boundary];
        w.erase(w.begin() + t.idx);
    }

    return stripSrc(finishComponent(ic));
}
std::vector<Component> applyExternal(const Component& c, const External& m) {
    return applyExternalOn(labeled(c), m);
}

Position applyExternal(const Position& p, std::size_t comp, const External& m) {
    if (comp >= p.components.size())
        throw EncodingError("component index out of range");
    return spliceChild(p, comp, applyExternal(p.components[comp], m));
}

void forEachMove(const Position& d, const std::function<void(Position&&, const MoveTag&)>& fn,
                 bool externals) {
    for (std::size_t k = 0; k < d.components.size(); ++k) {
        const Component& c = d.components[k];
        if (c.dead)
            continue;
        // Labeled once, on the component's first move; every move's surgery takes its own copy.
        std::optional<LComp> base;
        auto fresh = [&]() -> LComp {
            if (!base)
                base = labeled(c);
            return *base;
        };
        for (const auto& mv : enclosureMoves(c))
            fn(spliceChild(d, k, stripSrc(applyEnclosureOn(fresh(), mv))), moveTag(k, mv));
        for (const auto& mv : joinMoves(c))
            fn(spliceChild(d, k, stripSrc(applyJoinOn(fresh(), mv))), moveTag(k, mv));
        if (externals)
            for (const auto& mv : externalMoves(c))
                fn(spliceChild(d, k, applyExternalOn(fresh(), mv)), moveTag(k, mv));
    }
}

std::vector<Position> interiorPseudoChildren(const Position& p) {
    ChildCollector kids(p, p);
    forEachInteriorMove(
        p, [&](Position&& raw, const MoveTag& tag) { kids.add(std::move(raw), tag); });
    return kids.positions();
}

// `EdgeTag` carries only the endpoint token types + selfConnect (no structural indices), while
// `MoveTag` carries the full structural indices used to apply the move. `decompressed` must be
// the same decompressed parent position `mt`'s indices were generated against (component/region/
// boundary/i/j, or the External targets) -- this is the shared derivation used by both
// `childrenAllTagged` (below) and, from Phase 3 on, `GameGraph::build()`'s own edge accumulation,
// so the two never fall out of sync with each other.
EdgeTag edgeTagFromMoveTag(const Position& decompressed, const MoveTag& mt) {
    EdgeTag tag;
    tag.kind = mt.kind;
    if (mt.kind == MoveKind::InteriorPseudo) {
        // Uniform tag: the pseudo token itself isn't surfaced here (matches prior behavior).
        tag.endpoint1 = 0;
        tag.endpoint2 = 0;
        tag.selfConnect = false;
    } else if (mt.kind == MoveKind::External) {
        const Component& c = decompressed.components[mt.component];
        auto tokenAt = [&](const ExternalTarget& t) -> Token {
            return c.regions[t.region][t.boundary][static_cast<std::size_t>(t.idx)];
        };
        tag.externalCount = 1;
        tag.externalToken1 = tokenAt(mt.external.first);
        tag.externalOutcome1 = mt.external.first.outcome;
        if (mt.external.second.outcome != 0) {
            tag.externalCount = 2;
            tag.externalToken2 = tokenAt(mt.external.second);
            tag.externalOutcome2 = mt.external.second.outcome;
        }
    } else {
        const Component& c = decompressed.components[mt.component];
        const std::uint32_t b1 = mt.kind == MoveKind::Enclosure ? mt.boundary : mt.b1;
        const std::uint32_t b2 = mt.kind == MoveKind::Enclosure ? mt.boundary : mt.b2;
        tag.endpoint1 = c.regions[mt.region][b1][static_cast<std::size_t>(mt.i)];
        tag.endpoint2 = c.regions[mt.region][b2][static_cast<std::size_t>(mt.j)];
        tag.selfConnect = mt.kind == MoveKind::Enclosure && mt.i == mt.j;
    }
    return tag;
}

// `childrenAllTagged` is just `EdgeTag`s re-derived from `childrenAllWithMoveTag`'s indices
// rather than re-walking the move space (the two enumerate the exact same child set in the exact
// same order: interior pseudo, then enclosure/join on the decompressed form).
std::vector<std::pair<Position, EdgeTag>> childrenAllTagged(const Position& p) {
    const Position d = p.decompressed();
    std::vector<std::pair<Position, EdgeTag>> out;
    for (auto& [child, mt] : childrenAllWithMoveTag(p))
        out.emplace_back(std::move(child), edgeTagFromMoveTag(d, mt));
    return out;
}

bool hasSpecialPoint(const Position& p) {
    for (const auto& c : p.components)
        for (const auto& reg : c.regions)
            for (const auto& b : reg)
                for (Token t : b)
                    if (isSpecialPoint(t))
                        return true;
    return false;
}

static bool positionHasToken(const Position& p, Token tok) {
    for (const auto& c : p.components)
        for (const auto& reg : c.regions)
            for (const auto& b : reg)
                for (Token t : b)
                    if (t == tok)
                        return true;
    return false;
}

std::vector<std::pair<Token, int>> specialPointMovetypes(const Position& parent, const EdgeTag& tag,
                                                          const Position& child) {
    std::vector<std::pair<Token, int>> out;
    for (const auto& c : parent.components)
        for (const auto& reg : c.regions)
            for (const auto& b : reg)
                for (Token t : b) {
                    if (!isSpecialPoint(t))
                        continue;
                    // Each special-point symbol has at most one occurrence (the "one life"
                    // rule), so no dedup is needed here.
                    int movetype;
                    if (tag.kind == MoveKind::External) {
                        if (tag.externalCount >= 1 && tag.externalToken1 == t)
                            movetype = tag.externalOutcome1;
                        else if (tag.externalCount >= 2 && tag.externalToken2 == t)
                            movetype = tag.externalOutcome2;
                        else
                            movetype = 5;  // present, not one of this move's targets
                    } else if (tag.endpoint1 == t || tag.endpoint2 == t) {
                        movetype = 3;
                    } else if (!positionHasToken(child, t)) {
                        movetype = 4;
                    } else {
                        movetype = 5;
                    }
                    out.emplace_back(t, movetype);
                }
    return out;
}

int packMovetypes(const std::vector<std::pair<Token, int>>& sparse) {
    int packed = 0;
    int digit = 1;
    for (int i = 0; i < MAX_SPECIAL_POINTS; ++i) {
        for (const auto& [tok, mt] : sparse)
            if (specialPointIndex(tok) == i)
                packed += mt * digit;
        digit *= 6;
    }
    return packed;
}

std::vector<External> externalMoves(const Component& c) {
    std::vector<External> out;
    if (c.dead)
        return out;
    struct Pt {
        std::uint32_t region;
        std::uint32_t boundary;
        int idx;
    };
    std::vector<Pt> pts;
    for (std::uint32_t r = 0; r < c.regions.size(); ++r)
        for (std::uint32_t b = 0; b < c.regions[r].size(); ++b) {
            const Bnd& w = c.regions[r][b];
            for (int i = 0; i < static_cast<int>(w.size()); ++i)
                if (isSpecialPoint(w[static_cast<std::size_t>(i)]))
                    pts.push_back({r, b, i});
        }
    for (const auto& pt : pts)
        for (int outcome = 1; outcome <= 2; ++outcome)
            out.push_back(External{ExternalTarget{pt.region, pt.boundary, pt.idx, outcome},
                                    ExternalTarget{}});
    for (std::size_t x = 0; x < pts.size(); ++x)
        for (std::size_t y = x + 1; y < pts.size(); ++y)
            for (int o1 = 1; o1 <= 2; ++o1)
                for (int o2 = 1; o2 <= 2; ++o2)
                    out.push_back(External{
                        ExternalTarget{pts[x].region, pts[x].boundary, pts[x].idx, o1},
                        ExternalTarget{pts[y].region, pts[y].boundary, pts[y].idx, o2}});
    return out;
}

std::vector<std::pair<Position, MoveTag>> childrenAllWithMoveTag(const Position& p) {
    const Position d = p.decompressed();
    ChildCollector kids(p, d);
    const auto add = [&](Position&& raw, const MoveTag& tag) { kids.add(std::move(raw), tag); };
    forEachInteriorMove(p, add);  // on the compressed form
    forEachMove(d, add);          // enclosures, joins, externals on the decompressed form
    return std::move(kids.children);
}

std::vector<Position> childrenAll(const Position& p) {
    std::vector<Position> out;
    for (auto& [child, tag] : childrenAllWithMoveTag(p)) {
        (void)tag;
        out.push_back(std::move(child));
    }
    return out;
}

} // namespace stalks
