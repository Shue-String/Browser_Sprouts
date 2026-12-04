#pragma once
#include "position.hpp"

#include <cstddef>
#include <vector>

// The labeled working form shared by the move engine (moves.cpp) and the canonicalizer
// (canon.cpp). Internal to the engine: nothing outside src/ should need it.
//
// Tokens carry index-free identities so that walk surgery, rotation and reordering never have to
// remap occurrence indices or Dyck positions: a membrane carries the id shared by its two
// occurrences (`label`), a joint visit carries its pair id (`jointId`). The 7/8 joint tokens and
// the Component pairings are re-derived on emit.

namespace stalks {

struct Slot {
    Token tok = 0;
    int label = -1;    // membrane pairing id (>= 0); -1 otherwise
    int jointId = -1;  // joint pair id (>= 0); -1 otherwise
    // Provenance: an opaque caller id (a live VertexId in the frontend; GEN_SRC for a vertex a move
    // generates; -1 untracked). It rides every transformation but no key or emit path reads it, so
    // it can never change a canonical form.
    int srcId = -1;
};
using LBnd = std::vector<Slot>;
using LRegion = std::vector<LBnd>;

struct LComp {
    std::vector<LRegion> regions;
    int nextLabel = 0;  // every label in use is below this
    int nextJoint = 0;  // every joint id in use is below this
};

// Build the labeled form. A paired membrane's label is its index in c.pairings; an unpaired one
// gets a fresh label of its own. `src` (parallel to c.regions) stamps each slot's provenance.
LComp toLabeled(const Component& c, const CompSrc* src = nullptr);

// The tokens of `w` read cyclically from `shift`, with joints re-emitted as 7/8 in first-seen
// order and every membrane as a bare MEMB.
Bnd emitBnd(const LBnd& w, std::size_t shift = 0);

// Emit a Component: tokens via emitBnd, pairings from the labels (ascending label order). A label
// seen once is an unpaired membrane, which is an error when `requirePaired`. `srcOut` receives the
// provenance parallel to the emitted tokens (one token per slot).
Component fromLabeled(const std::vector<LRegion>& regions, CompSrc* srcOut = nullptr,
                      bool requirePaired = false);
inline Component fromLabeled(const LComp& lc, CompSrc* srcOut = nullptr) {
    return fromLabeled(lc.regions, srcOut);
}

// Cleanup to a fixpoint: chop (a joint whose two visits are cyclically adjacent is a distal and
// collapses to one scab), drop empty boundaries and regions, decay (a membrane alone in a region:
// the region dies and the other occurrence becomes a scab in place), and isolation (a scab alone
// in a region is dead). With `specialsDie`, a special point alone in a region dies the same way.
void cleanup(LComp& c, bool specialsDie);

}  // namespace stalks
