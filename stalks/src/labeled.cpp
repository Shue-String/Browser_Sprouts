#include "labeled.hpp"

#include "boundary.hpp"

#include <algorithm>

namespace stalks {

LComp toLabeled(const Component& c, const CompSrc* src) {
    const auto idx = c.pairIndex();
    LComp lc;
    lc.nextLabel = static_cast<int>(c.pairings.size());
    lc.regions.resize(c.regions.size());
    for (std::size_t r = 0; r < c.regions.size(); ++r) {
        lc.regions[r].resize(c.regions[r].size());
        for (std::size_t b = 0; b < c.regions[r].size(); ++b) {
            const Bnd& w = c.regions[r][b];
            std::vector<int> jointAt(w.size(), -1);
            for (const auto& [open, close] : jointPairs(w)) {
                jointAt[static_cast<std::size_t>(open)] = lc.nextJoint;
                jointAt[static_cast<std::size_t>(close)] = lc.nextJoint;
                ++lc.nextJoint;
            }
            LBnd& lb = lc.regions[r][b];
            lb.reserve(w.size());
            std::uint32_t occ = 0;
            for (std::size_t k = 0; k < w.size(); ++k) {
                Slot s;
                s.tok = w[k];
                if (src)
                    s.srcId = (*src)[r][b][k];
                if (w[k] == MEMB) {
                    const int pi = idx[r][b][occ++];
                    s.label = (pi >= 0) ? pi : lc.nextLabel++;
                } else if (isJoint(w[k])) {
                    s.jointId = jointAt[k];
                }
                lb.push_back(s);
            }
        }
    }
    return lc;
}

Bnd emitBnd(const LBnd& w, std::size_t shift) {
    const std::size_t n = w.size();
    Bnd out;
    out.reserve(n);
    std::vector<int> seen;  // joint ids already emitted; a walk holds only a few
    std::size_t at = n ? shift % n : 0;
    for (std::size_t i = 0; i < n; ++i) {
        const Slot& s = w[at];
        if (++at == n)
            at = 0;
        if (s.jointId >= 0) {
            if (std::find(seen.begin(), seen.end(), s.jointId) == seen.end()) {
                seen.push_back(s.jointId);
                out.push_back(JOINTSTART);
            } else {
                out.push_back(JOINTEND);
            }
        } else if (s.label >= 0) {
            out.push_back(MEMB);
        } else {
            out.push_back(s.tok);
        }
    }
    return out;
}

Component fromLabeled(const std::vector<LRegion>& regions, CompSrc* srcOut, bool requirePaired) {
    struct Occurrences {
        int count = 0;
        MRef first{}, second{};
    };
    std::vector<Occurrences> byLabel;

    Component out;
    out.regions.resize(regions.size());
    if (srcOut)
        srcOut->assign(regions.size(), {});
    for (std::uint32_t r = 0; r < regions.size(); ++r) {
        out.regions[r].resize(regions[r].size());
        if (srcOut)
            (*srcOut)[r].resize(regions[r].size());
        for (std::uint32_t b = 0; b < regions[r].size(); ++b) {
            const LBnd& w = regions[r][b];
            out.regions[r][b] = emitBnd(w);
            std::uint32_t occ = 0;
            for (const Slot& s : w) {
                if (s.label < 0)
                    continue;
                if (static_cast<std::size_t>(s.label) >= byLabel.size())
                    byLabel.resize(static_cast<std::size_t>(s.label) + 1);
                Occurrences& o = byLabel[static_cast<std::size_t>(s.label)];
                (o.count == 0 ? o.first : o.second) = MRef{r, b, occ};
                ++o.count;
                ++occ;
            }
            if (srcOut) {
                std::vector<int>& bsrc = (*srcOut)[r][b];
                bsrc.reserve(w.size());
                for (const Slot& s : w)
                    bsrc.push_back(s.srcId);
            }
        }
    }
    for (const Occurrences& o : byLabel) {
        if (o.count == 2)
            out.pairings.push_back({o.first, o.second});
        else if (o.count > 2 || (o.count == 1 && requirePaired))
            throw EncodingError("internal: membrane label with a wrong occurrence count");
    }
    return out;
}

namespace {

// Collapse distals to a fixpoint (chops can cascade). Among several adjacent pairs the lowest
// joint id goes first. The surviving scab keeps the first visit's slot and provenance (the two
// visits are one vertex).
bool chop(LBnd& w) {
    bool changed = false;
    while (true) {
        const std::size_t n = w.size();
        if (n < 2)
            break;
        int bestId = -1;
        std::size_t first = 0, second = 0;
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t next = (k + 1 == n) ? 0 : k + 1;
            const int id = w[k].jointId;
            if (id < 0 || id != w[next].jointId || (bestId >= 0 && id >= bestId))
                continue;
            bestId = id;
            first = std::min(k, next);
            second = std::max(k, next);
        }
        if (bestId < 0)
            break;
        const int keepSrc = w[first].srcId;
        w.erase(w.begin() + static_cast<std::ptrdiff_t>(second));
        w[first] = Slot{SCAB, -1, -1, keepSrc};
        changed = true;
    }
    return changed;
}

}  // namespace

void cleanup(LComp& c, bool specialsDie) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& reg : c.regions)
            for (auto& w : reg)
                if (chop(w))
                    changed = true;
        for (auto& reg : c.regions) {
            const auto before = reg.size();
            std::erase_if(reg, [](const LBnd& w) { return w.empty(); });
            if (reg.size() != before)
                changed = true;
        }
        {
            const auto before = c.regions.size();
            std::erase_if(c.regions, [](const LRegion& r) { return r.empty(); });
            if (c.regions.size() != before)
                changed = true;
        }
        for (std::size_t r = 0; r < c.regions.size(); ++r) {
            const LRegion& reg = c.regions[r];
            if (reg.size() != 1 || reg[0].size() != 1)
                continue;
            const Slot s = reg[0][0];
            if (s.tok == SCAB || (specialsDie && isSpecialPoint(s.tok))) {  // isolated: dead
                c.regions.erase(c.regions.begin() + static_cast<std::ptrdiff_t>(r));
                changed = true;
                break;
            }
            if (s.label >= 0) {  // lone membrane: decay
                c.regions.erase(c.regions.begin() + static_cast<std::ptrdiff_t>(r));
                for (auto& reg2 : c.regions)
                    for (auto& w2 : reg2)
                        for (auto& s2 : w2)
                            if (s2.label == s.label) {
                                s2.tok = SCAB;
                                s2.label = -1;
                            }
                changed = true;
                break;
            }
        }
    }
}

}  // namespace stalks
