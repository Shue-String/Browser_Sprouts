#pragma once
#include "json.hpp"
#include "position.hpp"

#include <map>
#include <set>
#include <string>
#include <vector>

// Collections / quick-canon. See notes/advanced_collections_plan.md for the full
// design. In short: a canonicalization that swaps a region-chunk (a "left side") for its
// collection's canonical representative when the two are known to share a nimber for every
// compatible right side. A swap can flip the Grundy value by one, so the result carries a nimber
// offset a in {0,1} (the oplus-a tag). The exact structural canon (canon.hpp) is a separate path
// and is untouched by any of this.

namespace stalks {

// Result of quick-canonicalizing a position: an oplus-0 canonical representative plus the
// nimber offset. nimber(input) == nimber(rep) ^ offset. offset is always 0 or 1 (Pairing
// Theorem); it accumulates by XOR across a chain of recursive swaps.
struct QuickCanonResult {
    Position rep;
    int offset = 0;
};

// A "left side": the detached chunk left when its k crits are cut, with each crit marked as a
// distinct, ordered port. A crit is either a real membrane paired to a host elsewhere, or a
// special-point token (ALPHA, ...; see tokens.hpp) -- a special point already stands for
// "connects to somewhere outside this position," so it plays the identical structural role with
// no host to repoint. Canonicalized to a string key for registry lookup; the crit ports render
// as reserved sentinels so they never collide with ordinary content. The representation is
// crit-count-generic: single-region left sides with k=1 (single-crit) or k=2 (double-crit)
// ports, and multi-region ("crits on different organs") chunks with one.
//
// Membership is decided by the collection registry (src/data/collectionElements.json; see
// collections.cpp). Each collection names a canonical representative and an offset within its
// Pairing-Theorem pair. Matching a left side to a collection yields the rep to swap in and the
// offset to accumulate.

// Quick-canonicalize a position: run the collections pass to a fixpoint (each swap may expose
// a further reducible crit -- recursive collections), accumulating the offset by XOR. The
// returned rep is a fully canonical (serialize-ready) position in Advanced form (DisaPoints as
// '3'). A caller picks between this and the exact canonicalize pipeline explicitly (e.g.
// GameGraph::Mode).
QuickCanonResult quickCanon(const Position& p);

// Instrumentation: tallies how many times quickCanon's fixpoint loop actually APPLIED each
// distinct reduction (not merely considered it -- only the lexicographically-least candidate
// each round is applied, see quickCanon's tier-1 loop). Keyed by the reduced left side's own
// bracket/slash text, e.g. "[1a/" (S_2's own element, folds to S_1/S_2's shared rep "[2a/") or
// "[0,a/" (also S_2, a different element sharing the same rep); the crit-cell/scab-cell boundary-
// merge congruity (e.g. "[a,b/" -> "[ab/", and the k=3 variants "[a,bc/"/"[a,b,c/") is tracked the
// same way, keyed by its own (registry-free) canonical left-side text. Global and cumulative
// across calls -- callers doing a fresh count (e.g. one CSV per n) must resetQuickReductionCounts()
// first.
void resetQuickReductionCounts();
const std::map<std::string, long long>& quickReductionCounts();

// The same applied reductions as quickReductionCounts, one entry per application, in the order
// they were applied (so the first entry is the first reduction quickCanon made). Cleared together
// with the counts by resetQuickReductionCounts().
const std::vector<std::string>& quickReductionSequence();

// Testing-only hook for a true leave-one-out registry-necessity audit (see
// tools/audit_registry_necessity.cpp): while `key` (the exact "[" + display + "/" text a
// successful match would record via recordQuickReduction) is set, every one of steps 3-5
// (single-crit/double-crit/multi-region registry matching) treats a match against THAT SPECIFIC
// entry as if it weren't registered at all, falling through to whatever OTHER rule would apply
// next -- without needing a rebuild per candidate. Does not affect crit-cell/scab-cell congruity or
// DisaPoint compression (those aren't registry entries, nothing to exclude). Global and NOT
// thread-safe, same caveat as quickReductionCounts -- fine for these single-threaded offline tools,
// never call this from anything else. Pass an empty string to clear.
void setExcludedRegistryKey(const std::string& key);

// Offline-tool hook: while a sink is set, every chunk key that quickCanon's registry steps 3-5 LOOK
// UP -- every candidate they enumerate, matched or not, at every pass of the reduction loop, so also
// chunks only exposed by an earlier swap -- is inserted into it (same key space as
// candidateLeftSideKeys: multi-region keys prefixed "M|"). That is exactly when a left side
// registered as an element WOULD fire, so it can place a rep (never registered, so never
// recorded by quickReductionCounts) in the game. Global and NOT thread-safe, same caveat as
// setExcludedRegistryKey. Pass nullptr to clear.
void setCandidateObserver(std::set<std::string>* sink);

// Canonical registry key for a left side authored as an encoding string (e.g. "2a", "0,a",
// "12,a", or the double-crit "0,ba" -- the text between '[' and '/', crit membranes written as
// the ordered markers 'a','b',...). Exposed for tests and for seeding the registry. Throws
// EncodingError on malformed input.
std::string leftSideKey(const std::string& leftSideEncoding);

// Exposed for tests/inspection: the canonical left-side key of every single-crit detachable
// chunk (leaf region) across all components of `p`, in unspecified order. Operates on the
// position as given (no canonicalization). Each key is registry-lookup ready.
std::vector<std::string> detachableLeftSideKeys(const Position& p);

// As detachableLeftSideKeys, but for double-crit candidate regions (enumerateDoubleCrits: a region
// with exactly two membrane occurrences, both paired outward with distinct pairings -- see that
// function's own doc comment in collections.cpp). Exposed for the same reason: an offline audit
// tool needs to find candidate double-crit region shapes across real positions without pulling in
// collections.cpp's internals (Component, enumerateDoubleCrits itself) directly.
std::vector<std::string> detachableDoubleCritLeftSideKeys(const Position& p);

// Every left-side key a chunk of `p` presents to the registry finders, in ONE key space: the
// single-crit (enumerateCrits) and double-crit (enumerateDoubleCrits) keys as-is, the multi-region
// (enumerateMultiCrits) keys prefixed "M|". `p` is first put in quickCanon's own matching form
// (normalizeQuick), so these are exactly the keys steps 3-5 would look up -- no reduction is applied.
// Together with shapedLeftSideKey this answers "would a chunk shaped like <encoding> be matched as
// a collection element in this position?" for ANY encoding, e.g. a rep (which is never registered
// as an element, so quickCanon alone can never report where it first occurs).
std::set<std::string> candidateLeftSideKeys(const Position& p);

// The key, in candidateLeftSideKeys' space, of a left side authored as an encoding string (an
// element or a rep): multi-region iff the encoding contains '|', else single-/double-crit by its
// crit-port count. Throws EncodingError on malformed input.
std::string shapedLeftSideKey(const std::string& enc);

// Exposed for tests/inspection: every leftSideKey currently registered as a double-crit Advanced
// Collection member (doubleCritRegistry()'s own key set) -- lets an offline audit tool check
// candidate membership (from detachableDoubleCritLeftSideKeys) without depending on collections.cpp's
// internal CritMatch type.
std::set<std::string> registeredDoubleCritKeys();

// One authored Collection roster (one collection at one offset), exposed for tooling and tests.
// Built from src/data/collectionElements.json -- the same file the Collect pane's Collections
// panel reads directly.
struct CollectionRoster {
    std::string name;                  // e.g. "S_1", "S_2", "S_3", "S_4" -- extend as more are registered
    int offset = 0;                    // 0 or 1 (Pairing Theorem)
    std::vector<std::string> elements; // authored left-side encodings, exactly as written in the registry (pre-canonicalization), e.g. "2,a"
    std::string rep;                   // this collection's own shared reduction target (same left-side encoding convention, e.g. "2a"); empty when it shares its pair-partner's rep instead of having its own (S_1's offset-1 sibling shares S_1's; S_4 shares S_3's)
};

// Every currently-registered Collection, in the SAME authored (pre-canonicalization)
// form used to build the internal matching registries in collections.cpp -- single source of
// truth, so this can never drift from what quickCanon() actually matches.
std::vector<CollectionRoster> allCollectionRosters();

// The parsed src/data/collectionElements.json, read once on first call from the path CMake bakes in
// as STALKS_COLLECTION_ELEMENTS_JSON -- the native registry's runtime source, also shared by the
// tools (genome_defs.cpp) so the file is read and parsed only once per process. Native builds
// only: the WASM build has no filesystem path, defines no STALKS_COLLECTION_ELEMENTS_JSON, and
// compiles the registry from collection_elements.generated.hpp instead (so this is left undefined
// there -- calling it from browser code fails to link). Throws std::runtime_error naming the path
// if the file is missing or malformed.
const json::Value& collectionElementsJson();

} // namespace stalks
