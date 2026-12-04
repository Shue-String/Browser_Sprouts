#define _CRT_SECURE_NO_WARNINGS  // getenv for the STALKS_CANON_CAP override

#include "canon.hpp"

#include "boundary.hpp"
#include "encoding.hpp"
#include "labeled.hpp"
#include "unionfind.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

namespace stalks {

namespace {

// The labeled working form (Slot / LComp, toLabeled / fromLabeled, cleanup) is shared with the
// move engine -- see labeled.hpp. Unlike a move's cleanup, canonicalization leaves an isolated
// special point in place (specialsDie = false): reducing a decompressed position only has to
// collapse the degeneracies decompression can expose -- most importantly a lone DisaPoint region
// ["3"], which decompresses to a lone membrane and must decay to two scabs.

// Decompress a component and clean it up to a stable decompressed form.
Component reduceDecompressed(const Component& c) {
    if (c.dead)
        return c;
    LComp lc = toLabeled(c.decompressed());
    cleanup(lc, /*specialsDie=*/false);
    return fromLabeled(lc);
}

// Tracked reduce: as reduceDecompressed but carrying provenance. Requires already-decompressed
// input (the move pipeline's output has no pseudo-points), so it skips the decompress step --
// token-order-identity for pseudo-free input -- and threads srcId through cleanup.
Component reduceDecompressedTracked(const Component& c, const CompSrc& src, CompSrc& srcOut) {
    if (c.dead) {
        srcOut = src;
        return c;
    }
    LComp lc = toLabeled(c, &src);
    cleanup(lc, /*specialsDie=*/false);
    return fromLabeled(lc, &srcOut);
}

// ---------------------------------------------------------------------------
// Structured key for choosing between candidate compressions: regions ordered by
// (#boundaries, membrane-agnostic canonical boundary values), so that "fewer boundaries"
// dominates. This picks [23] over [2,3] and the like.
// ---------------------------------------------------------------------------
std::string bndString(const Bnd& b) {
    const Bnd rot = canonicalRotation(b);
    std::string s;
    s.reserve(rot.size());
    for (Token t : rot)
        s.push_back(tokenChar(t));
    return s;
}

using RegionKey = std::pair<std::size_t, std::vector<std::string>>;
using CompKey = std::vector<RegionKey>;

CompKey compKey(const Component& c) {
    CompKey key;
    key.reserve(c.regions.size());
    for (const auto& reg : c.regions) {
        std::vector<std::string> bs;
        bs.reserve(reg.size());
        for (const auto& b : reg)
            bs.push_back(bndString(b));
        std::sort(bs.begin(), bs.end());
        key.emplace_back(reg.size(), std::move(bs));
    }
    std::sort(key.begin(), key.end());
    return key;
}

// ---------------------------------------------------------------------------
// Organ detection on the labeled form.
// ---------------------------------------------------------------------------
struct RegionInfo {
    int total = 0;               // living slots across all boundaries
    int membranes = 0;
    int scabs = 0;
    std::vector<int> membLabels;
};

RegionInfo regionInfo(const LComp& lc, int r) {
    RegionInfo ri;
    for (const auto& b : lc.regions[static_cast<std::size_t>(r)]) {
        for (const Slot& s : b) {
            ++ri.total;
            if (s.label >= 0) {
                ++ri.membranes;
                ri.membLabels.push_back(s.label);
            } else if (s.tok == SCAB) {
                ++ri.scabs;
            }
        }
    }
    return ri;
}

// Labels of the run of `len` cyclically consecutive slots starting at `sp`, if they are
// all membranes and the positions are distinct; empty otherwise.
std::vector<int> runLabels(const LBnd& b, int sp, int len) {
    const int n = static_cast<int>(b.size());
    if (len > n)
        return {};
    std::vector<int> out;
    for (int t = 0; t < len; ++t) {
        const Slot& s = b[static_cast<std::size_t>((sp + t) % n)];
        if (s.label < 0)
            return {};
        out.push_back(s.label);
    }
    return out;
}

// Apply one compression: replace the run of `len` membranes at `sp` with a single pseudo
// token (in place when the run does not wrap; otherwise rotate it to the front first, so
// the surrounding tokens keep their positions in the common case), and delete the interior
// regions.
Component applyCompress(LComp lc, int hr, int hb, int sp, int len, Token pseudo,
                        std::vector<int> interiors) {
    LBnd& b = lc.regions[static_cast<std::size_t>(hr)][static_cast<std::size_t>(hb)];
    const int n = static_cast<int>(b.size());
    if (sp + len > n) {
        std::rotate(b.begin(), b.begin() + sp, b.end());
        sp = 0;
    }
    b.erase(b.begin() + sp, b.begin() + sp + len);
    b.insert(b.begin() + sp, Slot{pseudo, -1, -1});
    std::sort(interiors.begin(), interiors.end(), std::greater<int>());
    for (int r : interiors)
        lc.regions.erase(lc.regions.begin() + r);
    return fromLabeled(lc);
}

// The single membrane label in region `r` other than `except` (region has exactly two).
int otherMembraneLabel(const RegionInfo& ri, int except) {
    for (int l : ri.membLabels)
        if (l != except)
            return l;
    return -1;
}

// Every one-organ compression of `c`, as resulting components. With `disapoints` false,
// DisaPoints are left decompressed (they are the only pseudo-point whose compression is
// lossy -- it identifies graph-distinct positions -- so base/structural canonization skips
// them; Hollow/Split/Triplet are bijective re-encodings and always safe).
std::vector<Component> allCompressions(const Component& c, bool disapoints) {
    std::vector<Component> out;
    const LComp lc = toLabeled(c);
    const int R = static_cast<int>(lc.regions.size());

    // Per-region totals and, per membrane label, the (up to two) regions holding it. Both are
    // consulted for every membrane slot below, so they are gathered in one pass up front.
    std::vector<RegionInfo> info;
    info.reserve(lc.regions.size());
    std::vector<std::array<int, 2>> regionsOf(static_cast<std::size_t>(lc.nextLabel), {-1, -1});
    for (int r = 0; r < R; ++r) {
        info.push_back(regionInfo(lc, r));
        for (int l : info.back().membLabels) {
            auto& held = regionsOf[static_cast<std::size_t>(l)];
            (held[0] < 0 ? held[0] : held[1]) = r;
        }
    }
    // The region holding the other occurrence of `label` (validate guarantees it is not `hr`
    // itself), or -1 for an unpaired membrane.
    auto partnerRegion = [&](int label, int hr) {
        const auto& held = regionsOf[static_cast<std::size_t>(label)];
        if (held[0] >= 0 && held[0] != hr)
            return held[0];
        if (held[1] >= 0 && held[1] != hr)
            return held[1];
        return -1;
    };
    auto regionOf = [&](int r) -> const RegionInfo& { return info[static_cast<std::size_t>(r)]; };

    for (int hr = 0; hr < R; ++hr) {
        for (int hb = 0; hb < static_cast<int>(lc.regions[static_cast<std::size_t>(hr)].size());
             ++hb) {
            const LBnd& b = lc.regions[static_cast<std::size_t>(hr)][static_cast<std::size_t>(hb)];
            const int n = static_cast<int>(b.size());
            for (int sp = 0; sp < n; ++sp) {
                if (b[static_cast<std::size_t>(sp)].label < 0)
                    continue;

                // Triplet: three consecutive membranes -> one region of exactly three.
                if (const auto r3 = runLabels(b, sp, 3); !r3.empty()) {
                    const int I = partnerRegion(r3[0], hr);
                    if (I >= 0 && partnerRegion(r3[1], hr) == I && partnerRegion(r3[2], hr) == I) {
                        const RegionInfo& ri = regionOf(I);
                        if (ri.total == 3 && ri.membranes == 3)
                            out.push_back(applyCompress(lc, hr, hb, sp, 3, TRIP, {I}));
                    }
                }

                // Two consecutive membranes: hollow (shared interior) or split.
                if (const auto r2 = runLabels(b, sp, 2); !r2.empty()) {
                    const int I1 = partnerRegion(r2[0], hr);
                    const int I2 = partnerRegion(r2[1], hr);
                    if (I1 >= 0 && I1 == I2) {
                        const RegionInfo& ri = regionOf(I1);
                        if (ri.total == 2 && ri.membranes == 2)
                            out.push_back(applyCompress(lc, hr, hb, sp, 2, HOLL, {I1}));
                    } else if (I1 >= 0 && I2 >= 0) {
                        const RegionInfo& ri1 = regionOf(I1);
                        const RegionInfo& ri2 = regionOf(I2);
                        if (ri1.total == 2 && ri1.membranes == 2 && ri2.total == 2 &&
                            ri2.membranes == 2) {
                            const int lx1 = otherMembraneLabel(ri1, r2[0]);
                            const int lx2 = otherMembraneLabel(ri2, r2[1]);
                            if (lx1 >= 0 && lx1 == lx2)
                                out.push_back(applyCompress(lc, hr, hb, sp, 2, SPLIT, {I1, I2}));
                        }
                    }
                }

                // DisaPoint: a single membrane whose other side is exactly one scab plus
                // that membrane (the interior may be "2A" or "2","A").
                if (disapoints) {
                    const int L = b[static_cast<std::size_t>(sp)].label;
                    const int I = partnerRegion(L, hr);
                    if (I >= 0) {
                        const RegionInfo& ri = regionOf(I);
                        if (ri.total == 2 && ri.membranes == 1 && ri.scabs == 1)
                            out.push_back(applyCompress(lc, hr, hb, sp, 1, DISA, {I}));
                    }
                }
            }
        }
    }
    return out;
}

} // namespace

Component recompress(const Component& c, bool disapoints) {
    if (c.dead)
        return c;
    Component cur = c;
    while (true) {
        std::vector<Component> cands = allCompressions(cur, disapoints);
        if (cands.empty())
            break;
        std::size_t best = 0;
        CompKey bestKey = compKey(cands[0]);
        for (std::size_t i = 1; i < cands.size(); ++i) {
            CompKey k = compKey(cands[i]);
            if (k < bestKey) {
                bestKey = std::move(k);
                best = i;
            }
        }
        cur = std::move(cands[best]);
    }
    return cur;
}

Position recompress(const Position& p, bool disapoints) {
    Position out;
    out.components.reserve(p.components.size());
    for (const auto& c : p.components)
        out.components.push_back(recompress(c, disapoints));
    return out;
}

namespace {

// ---------------------------------------------------------------------------
// Canonization of a single minimal subposition.
//
// A minimal subposition's valid encodings differ only by: choice of walk start per
// boundary (rotation), ordering of boundaries within a region, ordering of regions,
// membrane lettering, and the global chirality (the mirror image is a distinct drawing,
// so canon takes the lesser of the two). There is no independent per-region direction
// freedom for a fixed drawing. canonAlgo's steps 2-4 pin the coarse order using the
// membrane-agnostic (9) skeleton; steps 5-11 resolve the residual symmetry and assign
// letters by first occurrence. We reproduce the same canonical representative by
// enumerating the residue the agnostic skeleton leaves open -- rotations that tie for the
// minimal agnostic value, orderings of equal-agnostic boundaries/regions, and the mirror
// -- and taking the lexicographically least first-occurrence-lettered serialization.
// Because every candidate shares the same (#boundaries-first) region/boundary skeleton,
// raw string order coincides with the structured order the definition calls for.
// ---------------------------------------------------------------------------

// Length-prefixed key so that plain lexicographic comparison reproduces numeric order
// (a boundary/region "value" is an integer, so a shorter string is the smaller number:
// "4" < "19999" < "1772388"). Membranes as letters act as high-base digits, which the
// ASCII order ('A' > '9' > '0') already respects.
std::string pad4(std::size_t n) {
    std::string s = std::to_string(n);
    return std::string(s.size() < 4 ? 4 - s.size() : 0, '0') + s;
}
std::string numKey(const std::string& s) { return pad4(s.size()) + ":" + s; }

// A boundary with no membrane pairing and no joint (label < 0 and jointId < 0 on every slot) --
// e.g. a bare SPOT/SCAB/HOLL/DISA/SPLIT/TRIP token, or any other memb/joint-free content -- carries
// no identity beyond its own token stream: nothing elsewhere in the position refers back to it
// (unlike a membrane, whose pairing partner cares which physical boundary it is, or a joint, whose
// two visits must stay matched). So two such boundaries sharing the same agnostic key are not just
// tied for canonical purposes, they are BYTE-IDENTICAL -- physically swapping them can never be
// observed in any emitted candidate. groupedPermutations uses this to skip permuting them.
bool isTrivialBnd(const LBnd& lb) {
    for (const Slot& s : lb)
        if (s.label >= 0 || s.jointId >= 0)
            return false;
    return true;
}

// All orderings of `ids` (sorted by `keys`) that permute only within equal-key runs. `trivial`,
// when given, marks (by id) boundaries with no membrane/joint identity (see isTrivialBnd): a
// same-key run made entirely of such ids collapses to ONE representative order instead of
// enumerating up to n! permutations, since every physical assignment within the run emits an
// identical result. This is what keeps e.g. an n-isolated-spot start position's per-region
// boundary-order search from blowing up factorially (n spots = n identical trivial boundaries in
// one region) while leaving membrane/joint-bearing runs -- where physical identity genuinely
// matters -- fully enumerated exactly as before.
std::vector<std::vector<int>> groupedPermutations(std::vector<std::pair<std::string, int>> keyed,
                                                   const std::vector<bool>* trivial = nullptr) {
    std::sort(keyed.begin(), keyed.end());
    std::vector<std::vector<int>> result{{}};
    std::size_t i = 0;
    while (i < keyed.size()) {
        std::size_t j = i + 1;
        while (j < keyed.size() && keyed[j].first == keyed[i].first)
            ++j;
        std::vector<int> run;
        for (std::size_t k = i; k < j; ++k)
            run.push_back(keyed[k].second);
        std::sort(run.begin(), run.end());
        std::vector<std::vector<int>> perms;
        const bool allTrivial =
            trivial && std::all_of(run.begin(), run.end(), [&](int id) {
                return (*trivial)[static_cast<std::size_t>(id)];
            });
        if (allTrivial) {
            perms.push_back(run);  // interchangeable -- any one order stands in for all n!
        } else {
            do {
                perms.push_back(run);
            } while (std::next_permutation(run.begin(), run.end()));
        }
        std::vector<std::vector<int>> next;
        next.reserve(result.size() * perms.size());
        for (const auto& base : result)
            for (const auto& p : perms) {
                std::vector<int> v = base;
                v.insert(v.end(), p.begin(), p.end());
                next.push_back(std::move(v));
            }
        result = std::move(next);
        i = j;
    }
    return result;
}

// Emit one candidate layout (region order, per-region boundary order, per-boundary shift).
Component buildCandidate(const LComp& lc, const std::vector<int>& regionOrder,
                         const std::vector<std::vector<int>>& bndOrder,
                         const std::vector<std::vector<int>>& shift,
                         CompSrc* srcOut = nullptr) {
    LComp out;
    out.regions.reserve(regionOrder.size());
    for (int ri : regionOrder) {
        LRegion reg;
        reg.reserve(bndOrder[static_cast<std::size_t>(ri)].size());
        for (int bi : bndOrder[static_cast<std::size_t>(ri)]) {
            LBnd lb = lc.regions[static_cast<std::size_t>(ri)][static_cast<std::size_t>(bi)];
            const int sh = shift[static_cast<std::size_t>(ri)][static_cast<std::size_t>(bi)];
            std::rotate(lb.begin(), lb.begin() + sh, lb.end());
            reg.push_back(std::move(lb));
        }
        out.regions.push_back(std::move(reg));
    }
    return fromLabeled(out, srcOut);
}

// Candidate-space cap: above this many agnostic-tie layouts, canonMinimal uses the exact
// prefix-pruned search instead of the full odometer (same lexicographic minimum, without
// enumerating the whole product). The search proved both exact (byte-identical to the
// odometer on every test position and all n<=5 graph counts) AND far faster (it never
// materializes the region-permutation product and prunes early: 5-spot graph 467s -> 16s), so
// the default cap is 0 -- the search is the primary path and the odometer survives only for
// brute-force verification (canonicalizeBrute) and A/B testing. Override via STALKS_CANON_CAP:
// a huge value forces the odometer everywhere, 0 forces the search everywhere.
double candidateCap() {
    static const double cap = [] {
        const char* e = std::getenv("STALKS_CANON_CAP");
        return e ? std::atof(e) : 0.0;
    }();
    return cap;
}

// Candidate-space threshold above which the exact prefix-pruned search engages automorphism
// (orbit) pruning. Small searches are fast un-pruned, and the pruning's bookkeeping would only
// add overhead there; the factorial blow-up on symmetric positions has a large space, so gating
// on it confines the machinery to where it pays. STALKS_CANON_ORBIT overrides: "0" disables
// pruning entirely (A/B against the un-pruned search / odometer / brute); a positive value sets
// the threshold ("1" forces pruning on for essentially any branching search).
// Pruning only ever skips a branch provably automorphic to one already explored, so the canonical
// form is identical whatever the threshold.
double orbitThreshold() {
    static const double t = [] {
        const char* e = std::getenv("STALKS_CANON_ORBIT");
        if (!e)
            return 1024.0;
        const double v = std::atof(e);
        return v > 0.0 ? v : 1e18;  // "0" (or non-numeric) => effectively never
    }();
    return t;
}

// Factorial as a double (group sizes are small; used only to size the candidate space
// without materializing all the region permutations).
double factorialD(std::size_t n) {
    double f = 1.0;
    for (std::size_t i = 2; i <= n; ++i)
        f *= static_cast<double>(i);
    return f;
}

// Canonicalize one component that is assumed to already be a single minimal subposition
// (pairing-connected). Returns the canonical labeled component. With slackOff, only the
// deterministic agnostic-sorted layout is emitted (canonAlgo through step 9): reproducible,
// but not proven to be the lexicographic minimum. Otherwise the true lexicographic minimum is
// returned -- via the full odometer for a small candidate space, or an exact prefix-pruned
// search once that space exceeds candidateCap() (the search replaces the old non-minimal slack
// truncation, so a huge symmetric position is now canonicalized exactly rather than truncated).
std::string structKey(const Component& c);

// `srcIn` (null in the untracked path) tags input tokens with provenance; `srcOut` receives the
// winning layout's provenance, parallel to the returned component. srcIn REQUIRES
// recompressFirst=false (recompress reorders/compresses, breaking the parallel with c0); the
// tracked path only ever canonicalizes the decompressed form, which passes recompressFirst=false.
Component canonMinimal(const Component& c0, bool slackOff, bool recompressFirst = true,
                       bool brute = false, bool structural = true,
                       const CompSrc* srcIn = nullptr, CompSrc* srcOut = nullptr) {
    if (srcIn && recompressFirst)
        throw EncodingError("tracked canonMinimal requires recompressFirst=false");
    // `structural` compresses only Hollow/Split/Triplet (bijective, and it removes the
    // symmetric all-membrane regions that otherwise explode the enumeration below); the full
    // form also compresses DisaPoints, matching the paper's canonAlgo (a Collections-layer,
    // count-reducing canonical form).
    Component c = recompressFirst ? recompress(c0, /*disapoints=*/!structural) : c0;
    if (c.dead) {
        if (srcOut)
            srcOut->clear();
        return c;
    }

    std::string bestKey;  // structured numeric key (valid across differing skeletons)
    Component bestComp;
    CompSrc bestSrc;  // provenance of bestComp (captured in lockstep with bestKey improvements)

    // Chirality freedom is per region: each region's boundary walks may be read in reverse
    // (canonAlgo step 3). Rather than enumerate all 2^R reversal subsets, we force each
    // region to its agnostic-minimal orientation (a reversal that lowers the region's
    // membrane-agnostic value can only lower the labeled value too) and enumerate only the
    // regions whose two orientations tie (symmetric regions), whose orientation the labeling
    // must resolve. The membrane pairings lock any cross-region consequences implicitly: an
    // inconsistent orientation just yields a higher-valued, non-winning candidate.
    const LComp base = toLabeled(c, srcIn);
    const std::size_t R = base.regions.size();

    // Membrane occurrence counts by label (2 = paired -> emitted as a letter, 1 = unpaired ->
    // '9'), for the exact-search emitter below; reversal does not touch labels, so compute once.
    int maxLabel = -1;
    for (const auto& reg : base.regions)
        for (const auto& b : reg)
            for (const Slot& s : b)
                maxLabel = std::max(maxLabel, s.label);
    std::vector<int> labelCount(static_cast<std::size_t>(maxLabel + 1), 0);
    for (const auto& reg : base.regions)
        for (const auto& b : reg)
            for (const Slot& s : b)
                if (s.label >= 0)
                    ++labelCount[static_cast<std::size_t>(s.label)];

    // The agnostic (every membrane a 9) canonical rotation of each boundary in both orientations:
    // its value string and every shift achieving it. It depends only on the boundary and its
    // orientation, so it is computed once here and shared by the orientation test just below and
    // by every reversal mask's layout search.
    struct BndRot {
        std::string val;
        std::vector<int> shifts;
    };
    std::vector<std::vector<std::array<BndRot, 2>>> rot(R);
    for (std::size_t r = 0; r < R; ++r) {
        rot[r].resize(base.regions[r].size());
        for (std::size_t b = 0; b < base.regions[r].size(); ++b)
            for (std::size_t rev = 0; rev < 2; ++rev) {
                LBnd lb = base.regions[r][b];
                if (rev)
                    std::reverse(lb.begin(), lb.end());
                CanonRotation cr = canonicalRotationShifts(emitBnd(lb));
                BndRot& br = rot[r][b][rev];
                br.val.reserve(cr.canon.size());
                for (Token t : cr.canon)
                    br.val.push_back(tokenChar(t));
                br.shifts = std::move(cr.shifts);
            }
    }

    auto regionAgKey = [&](std::size_t r, std::size_t rev) {
        std::vector<std::string> vals;
        for (const auto& br : rot[r])
            vals.push_back(numKey(br[rev].val));
        std::sort(vals.begin(), vals.end());
        return vals;
    };

    std::uint32_t forcedMask = 0;
    std::vector<std::size_t> freeRegions;
    for (std::size_t r = 0; r < R; ++r) {
        const auto fwd = regionAgKey(r, 0);
        const auto rev = regionAgKey(r, 1);
        if (rev < fwd)
            forcedMask |= (1u << r);
        else if (fwd == rev)
            freeRegions.push_back(r);
    }
    std::vector<std::uint32_t> revMasks;
    if (freeRegions.size() <= 16) {
        for (std::uint32_t sub = 0; sub < (1u << freeRegions.size()); ++sub) {
            std::uint32_t m = forcedMask;
            for (std::size_t i = 0; i < freeRegions.size(); ++i)
                if ((sub >> i) & 1u)
                    m |= (1u << freeRegions[i]);
            revMasks.push_back(m);
        }
    } else {
        // More symmetric regions than there are orientation subsets worth enumerating: only the
        // forced orientations are searched, so the result may not be the true minimum. No real
        // position is expected to get here -- say so loudly (once) if one ever does.
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr,
                         "STALKS CANON WARNING: %zu orientation-symmetric regions (limit 16) in one "
                         "subposition; their orientations were NOT searched, so its canonical form "
                         "may not be minimal. Position: %s\n",
                         freeRegions.size(), serialize(c).c_str());
        }
        revMasks = {forcedMask};
    }

    for (std::uint32_t revMask : revMasks) {
        LComp lc = base;
        for (std::size_t r = 0; r < R; ++r)
            if ((revMask >> r) & 1u)
                for (auto& b : lc.regions[r])
                    std::reverse(b.begin(), b.end());

        // Per-boundary: agnostic canonical value string and the shifts achieving it (see `rot`).
        // In brute mode every rotation is a candidate (reference implementation, no pruning).
        std::vector<std::vector<std::string>> agVal(R);
        std::vector<std::vector<std::vector<int>>> shifts(R);
        for (std::size_t r = 0; r < R; ++r) {
            const std::size_t rev = (revMask >> r) & 1u;
            agVal[r].resize(lc.regions[r].size());
            shifts[r].resize(lc.regions[r].size());
            for (std::size_t b = 0; b < lc.regions[r].size(); ++b) {
                agVal[r][b] = rot[r][b][rev].val;
                if (brute) {
                    std::vector<int> all(lc.regions[r][b].size());
                    std::iota(all.begin(), all.end(), 0);
                    shifts[r][b] = std::move(all);
                } else {
                    shifts[r][b] = rot[r][b][rev].shifts;
                }
            }
        }

        // Per-region: boundary-order candidates (permute equal-agnostic boundaries; in brute
        // mode permute all) and a region sort key (#boundaries, then sorted agnostic values).
        std::vector<std::vector<std::vector<int>>> bndPerms(R);
        std::vector<std::pair<std::string, int>> regionKeyed;
        regionKeyed.reserve(R);
        for (std::size_t r = 0; r < R; ++r) {
            std::vector<std::pair<std::string, int>> keyed;
            std::vector<bool> trivialBnd(lc.regions[r].size(), false);
            for (std::size_t b = 0; b < lc.regions[r].size(); ++b) {
                keyed.emplace_back(brute ? std::string() : numKey(agVal[r][b]),
                                   static_cast<int>(b));
                if (!brute)
                    trivialBnd[b] = isTrivialBnd(lc.regions[r][static_cast<std::size_t>(b)]);
            }
            bndPerms[r] = groupedPermutations(keyed, brute ? nullptr : &trivialBnd);

            std::vector<std::string> sortedVals;
            for (auto& [v, _] : keyed)
                sortedVals.push_back(v);
            std::sort(sortedVals.begin(), sortedVals.end());
            std::string key = pad4(lc.regions[r].size());
            for (auto& v : sortedVals)
                key += v;
            regionKeyed.emplace_back(brute ? std::string() : std::move(key),
                                     static_cast<int>(r));
        }
        // Region groups (equal region key), ascending: the region-order freedom is a
        // permutation within each group. Compute the groups (cheap) rather than materializing
        // every region permutation, so the exact search can run even when that product is huge.
        std::vector<std::pair<std::string, int>> regionKeyedSorted = regionKeyed;
        std::sort(regionKeyedSorted.begin(), regionKeyedSorted.end());
        std::vector<std::vector<int>> regionGroups;
        for (std::size_t i = 0; i < regionKeyedSorted.size();) {
            std::size_t j = i + 1;
            while (j < regionKeyedSorted.size() &&
                   regionKeyedSorted[j].first == regionKeyedSorted[i].first)
                ++j;
            std::vector<int> grp;
            for (std::size_t k = i; k < j; ++k)
                grp.push_back(regionKeyedSorted[k].second);
            std::sort(grp.begin(), grp.end());
            regionGroups.push_back(std::move(grp));
            i = j;
        }

        // Odometer dimensions: region order (product of per-group factorials), each region's
        // boundary order, each shift.
        double space = 1.0;
        for (const auto& grp : regionGroups)
            space *= factorialD(grp.size());
        for (std::size_t r = 0; r < R; ++r) {
            space *= static_cast<double>(bndPerms[r].size());
            for (std::size_t b = 0; b < lc.regions[r].size(); ++b)
                space *= static_cast<double>(shifts[r][b].size());
        }
        // Explicit slack (caller asked for a fast, reproducible-but-unminimized labeling):
        // group-sorted region order, first boundary order, first shift -- canonAlgo through
        // step 9, one candidate.
        if (!brute && slackOff) {
            std::vector<int> regionOrder;
            for (const auto& grp : regionGroups)
                for (int m : grp)
                    regionOrder.push_back(m);
            std::vector<std::vector<int>> bndOrder(R), shiftVal(R);
            for (std::size_t r = 0; r < R; ++r) {
                bndOrder[r] = bndPerms[r].front();
                shiftVal[r].resize(lc.regions[r].size());
                for (std::size_t b = 0; b < lc.regions[r].size(); ++b)
                    shiftVal[r][b] = shifts[r][b].front();
            }
            CompSrc candSrc;
            Component cand =
                buildCandidate(lc, regionOrder, bndOrder, shiftVal, srcOut ? &candSrc : nullptr);
            std::string k = structKey(cand);
            if (bestKey.empty() || k < bestKey) {
                bestKey = std::move(k);
                bestComp = std::move(cand);
                if (srcOut)
                    bestSrc = std::move(candSrc);
            }
            continue;
        }

        // Exact prefix-pruned search over the SAME candidate space as the odometer below
        // (region orders within equal-key groups, boundary orders within equal-key groups,
        // agnostic-min rotations), used once that space is too large to enumerate outright.
        // Every layout of a fixed position emits every token exactly once and numKey adds a
        // fixed per-boundary overhead, so all keys share one length -- hence a partial key
        // that already exceeds the best full key (compared over its own length) can never be
        // completed to something smaller, and pruning on that prefix is sound. Returns the true
        // lexicographic minimum, so it replaces (not approximates) the removed slack truncation.
        if (!brute && space > candidateCap()) {
            // Slot -> region group, walking the groups in ascending key order.
            std::vector<int> slotGroup(R);
            for (std::size_t g = 0, s = 0; g < regionGroups.size(); ++g)
                for (std::size_t t = 0; t < regionGroups[g].size(); ++t)
                    slotGroup[s++] = static_cast<int>(g);

            // Per-region internal layouts: every (boundary order) x (shift per boundary). A
            // region has few boundaries, so this stays small.
            struct Layout {
                std::vector<int> bndOrder;
                std::vector<int> shiftVal;  // indexed by original boundary index
            };

            // Signature of a laid-out region capturing exactly what emitChunk consumes, but with
            // paired membranes rendered as their raw pairing-label id (not the context-dependent
            // letter). Two layouts of one region with equal signatures therefore emit an identical
            // chunk AND mutate letterOf identically in every lettering context, so one stands in
            // for the other (Layer 1 dedup). It is also the key that maps an automorphism's image
            // layout back to the retained representative (Layer 2). Unpaired membranes collapse to
            // '9' (their identity affects neither the key nor the built Component).
            auto sigOf = [&](int r, const std::vector<int>& bndOrder,
                             const std::vector<int>& shiftVal) {
                std::string sig;
                for (int bi : bndOrder) {
                    LBnd lb = lc.regions[static_cast<std::size_t>(r)][static_cast<std::size_t>(bi)];
                    std::rotate(lb.begin(),
                                lb.begin() + shiftVal[static_cast<std::size_t>(bi)], lb.end());
                    std::map<int, bool> seenJoint;
                    for (const Slot& s : lb) {
                        if (s.label >= 0) {
                            if (labelCount[static_cast<std::size_t>(s.label)] == 2) {
                                sig.push_back('M');
                                sig += std::to_string(s.label);
                                sig.push_back('.');
                            } else {
                                sig.push_back('9');
                            }
                        } else if (s.jointId >= 0) {
                            sig.push_back(seenJoint.emplace(s.jointId, true).second ? '7' : '8');
                        } else {
                            sig.push_back(tokenChar(s.tok));
                        }
                    }
                    sig.push_back('|');
                }
                return sig;
            };

            // Deduped layout set per region (Layer 1), remembering each kept layout's signature
            // and a signature->index map (Layer 2 uses it to match an automorphism's image layout
            // back to the retained atom). Dropping duplicate-signature layouts leaves the search
            // result unchanged -- they emit the same key and build the same Component -- and shrinks
            // the atom set the orbit pruning below reasons over.
            std::vector<std::vector<Layout>> layouts(R);
            std::vector<std::map<std::string, int>> sigToLayout(R);
            for (std::size_t r = 0; r < R; ++r) {
                const std::size_t nb = lc.regions[r].size();
                for (const auto& bo : bndPerms[r]) {
                    std::vector<int> idx(nb, 0);
                    while (true) {
                        Layout L;
                        L.bndOrder = bo;
                        L.shiftVal.resize(nb);
                        for (std::size_t b = 0; b < nb; ++b)
                            L.shiftVal[b] = shifts[r][b][static_cast<std::size_t>(idx[b])];
                        const std::string sig = sigOf(static_cast<int>(r), L.bndOrder, L.shiftVal);
                        if (sigToLayout[r]
                                .emplace(sig, static_cast<int>(layouts[r].size()))
                                .second)
                            layouts[r].push_back(std::move(L));
                        std::size_t b = 0;
                        for (; b < nb; ++b) {
                            if (++idx[b] < static_cast<int>(shifts[r][b].size()))
                                break;
                            idx[b] = 0;
                        }
                        if (b == nb)
                            break;
                    }
                }
            }

            // Emit one region's key chunk given the current lettering (mirrors structKey +
            // fromLabeled exactly, so the accumulated prefix equals structKey's prefix of the
            // completed candidate). Updates letterOf/next for membranes seen first here.
            auto emitChunk = [&](int r, const Layout& L, std::vector<char>& letterOf,
                                 char& next) -> std::string {
                std::string chunk = pad4(lc.regions[r].size());
                for (int bi : L.bndOrder) {
                    LBnd lb = lc.regions[r][static_cast<std::size_t>(bi)];
                    std::rotate(lb.begin(),
                                lb.begin() + L.shiftVal[static_cast<std::size_t>(bi)], lb.end());
                    std::string bs;
                    std::map<int, bool> seenJoint;
                    for (const Slot& s : lb) {
                        if (s.label >= 0) {
                            if (labelCount[static_cast<std::size_t>(s.label)] == 2) {
                                char& ch = letterOf[static_cast<std::size_t>(s.label)];
                                if (ch == 0)
                                    ch = next++;
                                bs.push_back(ch);
                            } else {
                                bs.push_back('9');
                            }
                        } else if (s.jointId >= 0) {
                            bs.push_back(seenJoint.emplace(s.jointId, true).second ? '7' : '8');
                        } else {
                            bs.push_back(tokenChar(s.tok));
                        }
                    }
                    chunk += numKey(bs);
                }
                return chunk;
            };

            // --- Automorphism (orbit) pruning (Layer 2) ---------------------------------------
            // Atoms are (region, deduped-layout) pairs; the DFS branches over exactly these. When
            // two complete leaves emit the same key, their slot-wise correspondence is a structural
            // automorphism of the subposition; we extract it as a permutation of atoms. At each
            // node we then skip any candidate that a prefix-fixing automorphism maps an
            // already-explored sibling onto -- its subtree yields an identical set of completion
            // keys. Sound because only genuine automorphisms prune, and only relative to the fixed
            // prefix; the worst case (a wrong image) only ever prunes less. Generators are
            // discovered incrementally within this search (per reversal mask), which is enough to
            // collapse the factorial blow-up on highly symmetric positions.
            // Engage orbit pruning only on searches large enough for the automorphism blow-up to
            // matter (`space` is the un-pruned candidate-space upper bound computed above). Small
            // searches -- rigid positions and low-symmetry ones -- run the plain prefix-pruned DFS
            // with none of the bookkeeping below, which is where the pruning would otherwise be a
            // net loss.
            const bool orbit = space > orbitThreshold();
            std::vector<int> atomBase(R + 1, 0);
            for (std::size_t r = 0; r < R; ++r)
                atomBase[r + 1] = atomBase[r] + static_cast<int>(layouts[r].size());
            const int nAtoms = atomBase[R];
            std::vector<int> atomRegion(static_cast<std::size_t>(nAtoms), 0);
            for (std::size_t r = 0; r < R; ++r)
                for (int a = atomBase[r]; a < atomBase[r + 1]; ++a)
                    atomRegion[static_cast<std::size_t>(a)] = static_cast<int>(r);
            auto atomId = [&](int r, int li) {
                return atomBase[static_cast<std::size_t>(r)] + li;
            };

            std::vector<std::vector<int>> gens;  // automorphisms as atom permutations (+ inverses)
            std::unordered_map<std::string, std::vector<int>>
                leafByKey;  // key -> first leaf's atom sequence

            // Compose the automorphism witnessed by two equal-key leaves into a full atom
            // permutation. At each slot region rA (layout la) corresponds to region rB (layout lb);
            // the k-th boundary of la's order maps to the k-th of lb's, with a rotation offset that
            // carries la onto lb. Applying that boundary map + offset to every layout of rA yields
            // its image layout in rB, matched back to the retained atom by signature. Returns an
            // empty vector (skip this generator -- always sound) if any image is unexpectedly
            // absent from the retained set.
            auto makeGen = [&](const std::vector<int>& leafA,
                               const std::vector<int>& leafB) -> std::vector<int> {
                std::vector<int> sigma(static_cast<std::size_t>(nAtoms), -1);
                for (std::size_t i = 0; i < leafA.size(); ++i) {
                    const int aA = leafA[i], aB = leafB[i];
                    const int rA = atomRegion[static_cast<std::size_t>(aA)];
                    const int rB = atomRegion[static_cast<std::size_t>(aB)];
                    const Layout& la = layouts[static_cast<std::size_t>(rA)]
                                              [static_cast<std::size_t>(aA - atomBase[rA])];
                    const Layout& lb = layouts[static_cast<std::size_t>(rB)]
                                              [static_cast<std::size_t>(aB - atomBase[rB])];
                    const std::size_t nb = lc.regions[static_cast<std::size_t>(rA)].size();
                    std::vector<int> bmap(nb, -1);  // rA boundary index -> rB boundary index
                    for (std::size_t k = 0; k < nb; ++k)
                        bmap[static_cast<std::size_t>(la.bndOrder[k])] = lb.bndOrder[k];
                    std::vector<int> off(nb, 0);  // rotation carrying la's boundary onto lb's
                    for (std::size_t j = 0; j < nb; ++j) {
                        const int Lj = static_cast<int>(
                            lc.regions[static_cast<std::size_t>(rA)][j].size());
                        off[j] = ((lb.shiftVal[static_cast<std::size_t>(bmap[j])] - la.shiftVal[j])
                                      % Lj + Lj) % Lj;
                    }
                    const std::size_t nL = layouts[static_cast<std::size_t>(rA)].size();
                    for (int li2 = 0; li2 < static_cast<int>(nL); ++li2) {
                        const Layout& L2 = layouts[static_cast<std::size_t>(rA)]
                                                  [static_cast<std::size_t>(li2)];
                        std::vector<int> bo2(nb), sh2(nb, 0);
                        for (std::size_t k = 0; k < nb; ++k)
                            bo2[k] = bmap[static_cast<std::size_t>(L2.bndOrder[k])];
                        for (std::size_t j = 0; j < nb; ++j) {
                            const int Lj = static_cast<int>(
                                lc.regions[static_cast<std::size_t>(rA)][j].size());
                            sh2[static_cast<std::size_t>(bmap[j])] =
                                (L2.shiftVal[j] + off[j]) % Lj;
                        }
                        const auto it = sigToLayout[static_cast<std::size_t>(rB)].find(
                            sigOf(rB, bo2, sh2));
                        if (it == sigToLayout[static_cast<std::size_t>(rB)].end())
                            return {};
                        sigma[static_cast<std::size_t>(atomId(rA, li2))] = atomId(rB, it->second);
                    }
                }
                return sigma;
            };
            auto addGen = [&](std::vector<int> sigma) {
                std::vector<int> inv(static_cast<std::size_t>(nAtoms));
                for (int a = 0; a < nAtoms; ++a)
                    inv[static_cast<std::size_t>(sigma[static_cast<std::size_t>(a)])] = a;
                gens.push_back(std::move(sigma));
                gens.push_back(std::move(inv));
            };

            std::vector<char> used(R, 0);
            std::vector<int> chosenReg;
            std::vector<Layout> chosenLay;
            std::vector<int> chosenAtom;  // placed prefix as atom ids (for orbit fixing/extraction)
            chosenReg.reserve(R);
            chosenLay.reserve(R);
            chosenAtom.reserve(R);

            // Mark the orbit of `start` under the generators that fix every placed atom, by BFS.
            auto markOrbit = [&](int start, std::vector<char>& covered) {
                std::vector<int> stack{start};
                covered[static_cast<std::size_t>(start)] = 1;
                while (!stack.empty()) {
                    const int x = stack.back();
                    stack.pop_back();
                    for (const auto& sigma : gens) {
                        bool fixes = true;
                        for (int p : chosenAtom)
                            if (sigma[static_cast<std::size_t>(p)] != p) {
                                fixes = false;
                                break;
                            }
                        if (!fixes)
                            continue;
                        const int y = sigma[static_cast<std::size_t>(x)];
                        if (!covered[static_cast<std::size_t>(y)]) {
                            covered[static_cast<std::size_t>(y)] = 1;
                            stack.push_back(y);
                        }
                    }
                }
            };

            std::function<void(std::size_t, std::vector<char>, char, const std::string&)> dfs =
                [&](std::size_t slot, std::vector<char> letterOf, char next,
                    const std::string& prefix) {
                    if (slot == R) {
                        if (bestKey.empty() || prefix < bestKey) {
                            std::vector<std::vector<int>> bndOrder(R), shiftVal(R);
                            for (std::size_t s = 0; s < R; ++s) {
                                const std::size_t m = static_cast<std::size_t>(chosenReg[s]);
                                bndOrder[m] = chosenLay[s].bndOrder;
                                shiftVal[m] = chosenLay[s].shiftVal;
                            }
                            CompSrc candSrc;
                            bestComp = buildCandidate(lc, chosenReg, bndOrder, shiftVal,
                                                      srcOut ? &candSrc : nullptr);
                            bestKey = prefix;
                            if (srcOut)
                                bestSrc = std::move(candSrc);
                        }
                        if (orbit) {
                            // A second leaf with the same key witnesses an automorphism; turn the
                            // first-vs-this correspondence into a generator for future pruning.
                            if (auto it = leafByKey.find(prefix); it != leafByKey.end()) {
                                std::vector<int> sigma = makeGen(it->second, chosenAtom);
                                if (!sigma.empty())
                                    addGen(std::move(sigma));
                            } else {
                                leafByKey.emplace(prefix, chosenAtom);
                            }
                        }
                        return;
                    }
                    const int g = slotGroup[slot];
                    std::vector<int> explored;  // representatives already taken at this node
                    for (int m : regionGroups[static_cast<std::size_t>(g)]) {
                        if (used[static_cast<std::size_t>(m)])
                            continue;
                        for (int li = 0;
                             li < static_cast<int>(layouts[static_cast<std::size_t>(m)].size());
                             ++li) {
                            const int aid = orbit ? atomId(m, li) : 0;
                            if (orbit && !gens.empty() && !explored.empty()) {
                                // Skip if a prefix-fixing automorphism maps an already-taken
                                // representative onto this atom (identical subtree). Recompute the
                                // covered set each time so generators discovered mid-loop apply.
                                std::vector<char> covered(static_cast<std::size_t>(nAtoms), 0);
                                for (int e : explored)
                                    markOrbit(e, covered);
                                if (covered[static_cast<std::size_t>(aid)])
                                    continue;
                            }
                            const Layout& L =
                                layouts[static_cast<std::size_t>(m)][static_cast<std::size_t>(li)];
                            std::vector<char> lo = letterOf;
                            char nx = next;
                            const std::string np = prefix + emitChunk(m, L, lo, nx);
                            if (orbit)
                                explored.push_back(aid);  // representative (a loser prunes its
                                                          // automorphic siblings too -- same chunk)
                            // Prune: this prefix already loses to the best full key.
                            if (!bestKey.empty() && bestKey.compare(0, np.size(), np) < 0)
                                continue;
                            used[static_cast<std::size_t>(m)] = 1;
                            chosenReg.push_back(m);
                            chosenLay.push_back(L);
                            if (orbit)
                                chosenAtom.push_back(aid);
                            dfs(slot + 1, std::move(lo), nx, np);
                            if (orbit)
                                chosenAtom.pop_back();
                            chosenReg.pop_back();
                            chosenLay.pop_back();
                            used[static_cast<std::size_t>(m)] = 0;
                        }
                    }
                };

            dfs(0, std::vector<char>(static_cast<std::size_t>(maxLabel + 1), 0), 'A', pad4(R));
            continue;
        }

        // Full residue enumeration (odometer): exact, for brute mode or a small candidate space.
        const std::vector<std::vector<int>> regionPerms = groupedPermutations(regionKeyed);

        auto emit = [&](int regionPermIdx, const std::vector<int>& bndPermIdx,
                        const std::vector<std::vector<int>>& shiftIdx) {
            std::vector<std::vector<int>> bndOrder(R);
            std::vector<std::vector<int>> shiftVal(R);
            for (std::size_t r = 0; r < R; ++r) {
                bndOrder[r] = bndPerms[r][static_cast<std::size_t>(bndPermIdx[r])];
                shiftVal[r].resize(lc.regions[r].size());
                for (std::size_t b = 0; b < lc.regions[r].size(); ++b)
                    shiftVal[r][b] = shifts[r][b][static_cast<std::size_t>(shiftIdx[r][b])];
            }
            CompSrc candSrc;
            Component cand =
                buildCandidate(lc, regionPerms[static_cast<std::size_t>(regionPermIdx)], bndOrder,
                               shiftVal, srcOut ? &candSrc : nullptr);
            std::string k = structKey(cand);
            if (bestKey.empty() || k < bestKey) {
                bestKey = std::move(k);
                bestComp = std::move(cand);
                if (srcOut)
                    bestSrc = std::move(candSrc);
            }
        };

        std::vector<int> bndPermIdx(R, 0);
        std::vector<std::vector<int>> shiftIdx(R);
        for (std::size_t r = 0; r < R; ++r)
            shiftIdx[r].assign(lc.regions[r].size(), 0);

        for (std::size_t rp = 0; rp < regionPerms.size(); ++rp) {
            // Reset inner odometers.
            std::fill(bndPermIdx.begin(), bndPermIdx.end(), 0);
            for (auto& v : shiftIdx)
                std::fill(v.begin(), v.end(), 0);
            while (true) {
                emit(static_cast<int>(rp), bndPermIdx, shiftIdx);
                // Advance the combined (boundary-order, shift) odometer.
                bool carry = true;
                for (std::size_t r = 0; r < R && carry; ++r) {
                    for (std::size_t b = 0; b < lc.regions[r].size() && carry; ++b) {
                        if (++shiftIdx[r][b] < static_cast<int>(shifts[r][b].size()))
                            carry = false;
                        else
                            shiftIdx[r][b] = 0;
                    }
                    if (carry) {
                        if (++bndPermIdx[r] < static_cast<int>(bndPerms[r].size()))
                            carry = false;
                        else
                            bndPermIdx[r] = 0;
                    }
                }
                if (carry)
                    break;
            }
        }
    }
    if (srcOut)
        *srcOut = std::move(bestSrc);
    return bestComp;
}

// Structured numeric key of an already-canonical component, for ordering minimal
// subpositions: region count, then per region the boundary count and its length-prefixed
// lettered boundary values. Plain lexicographic comparison of the key reproduces the
// paper's ordering (subpositions by region count; regions by boundary count then value).
std::string structKey(const Component& c) {
    if (c.dead)
        return "\xff";
    const auto pairIdx = c.pairIndex();
    std::vector<char> letterOfPair(c.pairings.size(), 0);
    char next = 'A';
    std::string k = pad4(c.regions.size());
    for (std::uint32_t r = 0; r < c.regions.size(); ++r) {
        k += pad4(c.regions[r].size());
        for (std::uint32_t b = 0; b < c.regions[r].size(); ++b) {
            std::string bs;
            std::uint32_t occ = 0;
            for (Token t : c.regions[r][b]) {
                if (t == MEMB) {
                    const int pi = pairIdx[r][b][occ++];
                    if (pi < 0) {
                        bs.push_back('9');
                    } else {
                        if (letterOfPair[static_cast<std::size_t>(pi)] == 0)
                            letterOfPair[static_cast<std::size_t>(pi)] = next++;
                        bs.push_back(letterOfPair[static_cast<std::size_t>(pi)]);
                    }
                } else {
                    bs.push_back(tokenChar(t));
                }
            }
            k += numKey(bs);
        }
    }
    return k;
}

// Split a component into its pairing-connected pieces (the minimal subpositions), each paired
// with the matching slice of `src` (empty when `src` is null). Piece order is deterministic but
// not meaningful; canonicalize's final sort re-derives it.
std::vector<std::pair<Component, CompSrc>> splitMinimal(const Component& c, const CompSrc* src) {
    if (c.dead)
        return {{c, src ? *src : CompSrc{}}};
    const std::size_t n = c.regions.size();
    UnionFind uf(n);
    for (const auto& [a, b] : c.pairings)
        uf.unite(static_cast<int>(a.region), static_cast<int>(b.region));

    std::map<int, std::vector<std::uint32_t>> groups;
    for (std::uint32_t r = 0; r < n; ++r)
        groups[uf.find(static_cast<int>(r))].push_back(r);

    std::vector<std::pair<Component, CompSrc>> out;
    std::vector<std::uint32_t> newIndex(n, 0);
    for (auto& [root, regs] : groups) {
        Component piece;
        CompSrc psrc;
        for (std::uint32_t nr = 0; nr < regs.size(); ++nr) {
            newIndex[regs[nr]] = nr;
            piece.regions.push_back(c.regions[regs[nr]]);
            if (src)
                psrc.push_back((*src)[regs[nr]]);
        }
        for (const auto& [a, b] : c.pairings)
            if (uf.find(static_cast<int>(a.region)) == root)
                piece.pairings.push_back({{newIndex[a.region], a.boundary, a.occ},
                                          {newIndex[b.region], b.boundary, b.occ}});
        out.emplace_back(std::move(piece), std::move(psrc));
    }
    return out;
}

} // namespace

namespace {

// canonMinimal() is a pure function of (piece content, slackOff, recompressFirst, brute,
// structural): its search never reads or mutates anything outside its own arguments (env-var
// knobs like STALKS_CANON_CAP/STALKS_CANON_ORBIT only pick which internal algorithm runs -- the
// resulting canonical form is proven identical either way, see candidateCap/orbitThreshold's own
// doc comments). Measured recurrence of the exact raw (pre-canon) piece across Quick-mode builds:
// n=5 canonicalizeFull pieces repeat 91% of the time, canonicalize's (structural-only) 32%; at
// n=6, overall hit rate 68.75% (2,648,463 hits / 3,852,303 lookups) -- small shapes recur heavily
// (matches earlier region-shape recurrence data: 2-token regions recur ~1000x, collapsing to ~1x
// by 10+ tokens). So it's cached here, process-lifetime, keyed on exactly those five inputs (the
// serialized piece stands in for its content). Never invalidated:
// nothing about a piece's canonical form can change after the fact. Measured wall-clock effect on
// a real Quick-mode GameGraph build: n=5 25.9s -> 14.7s (-43%), n=6 ~541s -> 356s (-34%); verified
// byte-identical output both sizes (515/515 stalks_tests, n=5 and n=6 quick-reduction mileage CSVs
// unchanged).
// A canonical minimal subposition with its structKey, which orders it among its siblings.
struct CanonPiece {
    Component comp;
    std::string key;
};

std::unordered_map<std::string, CanonPiece>& canonMinimalCache() {
    static std::unordered_map<std::string, CanonPiece> cache;
    return cache;
}

std::string canonMinimalCacheKey(bool structural, bool slackOff, bool brute, bool recompressFirst,
                                  const Component& piece) {
    std::string key;
    key.push_back(structural ? 'S' : 'F');
    key.push_back(slackOff ? '1' : '0');
    key.push_back(brute ? '1' : '0');
    key.push_back(recompressFirst ? '1' : '0');
    key.push_back('|');
    key += serialize(piece);
    return key;
}

Position canonicalizeImpl(const Position& p, bool slackOff, bool compressed, bool brute = false,
                          bool structural = true) {
    std::vector<CanonPiece> minimals;
    for (const auto& comp : p.components) {
        if (comp.dead)
            continue;
        // Reduce to a stable form first (decompress + cleanup): this collapses degenerate
        // compressed cells such as a lone DisaPoint. canonMinimal then recompresses to the
        // requested level (structural Hollow/Split/Triplet, or full incl. DisaPoints), or not
        // at all for the decompressed graph.
        const Component reduced = reduceDecompressed(comp);
        for (auto& [piece, pieceSrc] : splitMinimal(reduced, nullptr)) {
            (void)pieceSrc;
            auto& cache = canonMinimalCache();
            const std::string key = canonMinimalCacheKey(structural, slackOff, brute, compressed, piece);
            auto it = cache.find(key);
            if (it == cache.end()) {
                Component result =
                    canonMinimal(piece, slackOff, /*recompressFirst=*/compressed, brute, structural);
                std::string order = structKey(result);
                it = cache.emplace(key, CanonPiece{std::move(result), std::move(order)}).first;
            }
            minimals.push_back(it->second);
        }
    }
    Position out;
    if (minimals.empty()) {
        Component dead;
        dead.dead = true;
        out.components.push_back(std::move(dead));
        return out;
    }
    std::sort(minimals.begin(), minimals.end(),
              [](const CanonPiece& a, const CanonPiece& b) { return a.key < b.key; });
    out.components.reserve(minimals.size());
    for (auto& m : minimals)
        out.components.push_back(std::move(m.comp));
    return out;
}

} // namespace

Position canonicalize(const Position& p, bool slackOff) {
    return canonicalizeImpl(p, slackOff, /*compressed=*/true, /*brute=*/false, /*structural=*/true);
}

Position canonicalizeFull(const Position& p, bool slackOff) {
    return canonicalizeImpl(p, slackOff, /*compressed=*/true, /*brute=*/false, /*structural=*/false);
}

Position canonicalizeDecompressed(const Position& p, bool slackOff) {
    return canonicalizeImpl(p, slackOff, /*compressed=*/false);
}

TrackedCanon canonicalizeDecompressedTracked(const TrackedCanon& in) {
    // Mirrors canonicalizeImpl(compressed=false) but threads provenance: reduce (skipping the
    // pseudo-free-identity decompress), split, and canonMinimal all carry a parallel CompSrc, and
    // the final subposition sort moves each component's provenance with it. Token form is
    // identical to canonicalizeDecompressed(in.pos) (srcId never affects a key/emit path).
    struct M {
        Component comp;
        CompSrc src;
        std::string key;  // structKey(comp)
    };
    std::vector<M> minimals;
    for (std::size_t i = 0; i < in.pos.components.size(); ++i) {
        const Component& comp = in.pos.components[i];
        if (comp.dead)
            continue;
        CompSrc reducedSrc;
        const Component reduced = reduceDecompressedTracked(comp, in.src[i], reducedSrc);
        for (auto& [piece, pieceSrc] : splitMinimal(reduced, &reducedSrc)) {
            CompSrc canonSrc;
            Component canon =
                canonMinimal(piece, /*slackOff=*/false, /*recompressFirst=*/false, /*brute=*/false,
                             /*structural=*/true, &pieceSrc, &canonSrc);
            std::string key = structKey(canon);
            minimals.push_back({std::move(canon), std::move(canonSrc), std::move(key)});
        }
    }
    TrackedCanon out;
    if (minimals.empty()) {
        Component dead;
        dead.dead = true;
        out.push_back(std::move(dead), CompSrc{});
        return out;
    }
    std::sort(minimals.begin(), minimals.end(),
              [](const M& a, const M& b) { return a.key < b.key; });
    for (auto& m : minimals)
        out.push_back(std::move(m.comp), std::move(m.src));
    return out;
}

Position canonicalizeBrute(const Position& p) {
    return canonicalizeImpl(p, /*slackOff=*/false, /*compressed=*/false, /*brute=*/true);
}

} // namespace stalks
