#pragma once
// Shared genome classification for a single-alpha position, factored out of
// collect_alpha_genetics.cpp so tools/unregistered_left_sides.cpp can report the same genome
// without re-deriving the movetype-classification loop.
#include "position.hpp"
#include "specfile.hpp"
#include "tokens.hpp"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace stalks_tools {

// Maximum recursion depth for nested [T] genomes -- depth 0 is the position itself, 1 its
// T-children's own full genomes, maxFoldDepth() the last level with a full [T] expansion (one level
// beyond that truncates to the bare 4-gene tuple). Single-sourced in src/data/collectionElements.json's
// "maxFoldDepth" (mirrors collectAlpha.ts's own MAX_GENOME_DEPTH), read at runtime via
// genome_defs.hpp; exposed here so a caller of this header (e.g. double_crit_genome.cpp) doesn't
// need genome_defs.hpp just for this one value.
int maxFoldDepth();

// Comma-joined values with no wrapping braces/brackets, for embedding inside a set or array
// literal.
std::string setStrBare(const std::set<int>& s);

// The (R, D, {L}, {Z}) genome of a single-alpha position, per the engine's own movetype
// classification (moves.hpp's specialPointMovetypes; movetype 1->R, 2->D, 3->L, 4->Z, 5->T --
// see collect_alpha_genetics.cpp's top-of-file doc comment for the full mapping). T itself is not
// part of the genome bucket key and is not computed here.
struct AlphaGenome {
    int R = 0;
    int D = 0;
    std::set<int> L;
    std::set<int> Z;
};

// Classifies `p` (a canonicalized position with `target` as its one LIVE special point -- other
// special points, if any, must already be resolved/gone, as is always true of a genuine
// single-alpha position) using `db` to resolve each move's child value. `target` defaults to ALPHA
// for every existing single-alpha call site; double_crit_genome.cpp passes whichever crit token
// remains live after the OTHER crit of a two-crit position has been resolved away, reusing this
// same classification rather than a parallel copy of it. `db` must be a SpecDB that solved a
// supergraph containing `p` -- every move's child is then necessarily already in it (see
// collect_alpha_genetics.cpp's own doc comment on this). Returns nullopt if R or D was never
// classified (movetype 1/2 not found on any edge) -- shouldn't happen for a genuine single-crit
// position reachable in `db`. Prints a warning to stderr (at most once per call) if some child is
// missing from `db`.
std::optional<AlphaGenome> classifyAlphaGenome(const stalks::Position& p, const stalks::SpecDB& db,
                                                stalks::Token target = stalks::ALPHA);

// The movetype-5 ("T", untouched) children of `p` with respect to `target` -- the same children
// classifyAlphaGenome's own loop would see, re-enumerated here since case 5 isn't part of that
// function's own (R,D,{L},{Z}) result. Exported (not file-local) so double_crit_genome.cpp can
// reuse it for the single-crit recursion at its Ra/Rb/Da/Db/La/Lb/Za/Zb slots.
std::vector<stalks::Position> tChildrenOf(const stalks::Position& p, stalks::Token target = stalks::ALPHA);

// "(R,D,{L},{Z})" -- the human-facing genome-bucket key text.
std::string genomeKey(const AlphaGenome& g);

// The FULL "(R,D,{L},{Z},[T])" genome text, T-children folded to their shorthand name when
// recognized (see the named-genome table in alpha_genome.cpp, derived from the same
// src/data/collectionElements.json (via collectionGenomes.generated.json) that src/model/collectAlpha.ts's GENOME_DEFS reads) -- mirrors collect.ts's
// genomeParts/foldToName convention: a T-child recurses one level with its OWN full [T] computed,
// and bottoms out at a bare 4-gene tuple two levels down (matching collectAlpha.ts's
// MAX_GENOME_DEPTH), since none of the currently-named genomes need deeper nesting to be
// recognized. T-children are deduped and sorted by their own plain text, same as collect.ts.
//
// Unlike collectAlpha.ts's TS pipeline, this classifies directly on `p`'s own real (structural)
// child positions via SpecDB::value() -- which already folds any sum/split child's components
// together -- rather than computing genomes on a quick-canon representative with an explicit
// "oplus" split tag. For the tiny left sides this is meant to audit, that distinction is not
// expected to matter in practice; a mismatch against the live Collect pane's own genome text would
// only be possible for a T-child that itself happens to be a disconnected sum.
// `target` defaults to ALPHA for every existing single-alpha call site; see classifyAlphaGenome's
// own doc comment for why double_crit_genome.cpp passes something else.
std::string fullGenomeText(const stalks::Position& p, const stalks::SpecDB& db,
                            stalks::Token target = stalks::ALPHA);

// True iff `p`'s own full recursive fold (fullGenomeText at depth 0) is itself a name, not a bare
// "(...)" tuple -- i.e. `p` IS a named genome outright, not just containing one as a T-child.
// Mirrors collect.ts's isNamedGenome (checked "as if Quick-Genome were on", which fullGenomeText
// always is -- see foldToName's own use in genomeTextAt).
bool isNamedGenome(const stalks::Position& p, const stalks::SpecDB& db);

// `p`'s own display name: its exact fold (isNamedGenome) if it has one -- every T-child accounted
// for, recursively -- else nullopt. Mirrors collect.ts's resolvedGenomeName exactly (synchronous
// here -- no fire-once-and-settle needed, since this always has a live SpecDB to resolve against
// immediately). The old Collection fallback (matching on bare core + "every extra T-child
// is itself in SOME Collection", via the now-removed isInAdvancedCollection) let unrelated
// named genomes excuse an extra T-child regardless of relevance to the family actually being
// searched -- exactly the gap that let a false positive (Aa|6,2A, claimed S_2⊕3) through undetected
// in 2026-08-30's earlier session. Removed to match collect.ts's own fix -- this is now purely the
// exact-fold check, no engine-side fallback at all.
std::optional<std::string> resolvedGenomeName(const stalks::Position& p, const stalks::SpecDB& db);

// True iff `candidate` "goes yellow" when searched for the named family `searchedFamilyName` (e.g.
// "S_1", "S_1⊕1"). First checks that `candidate`'s own (R,D,{L},{Z}) core equals `family`'s core
// exactly (added 2026-09-27 -- every existing caller already pre-filtered to core-matching families
// before this point, e.g. via allFamilyNamesForCoreKey/allFamiliesForCoreKey, so this was always
// implicitly true and never enforced here; a caller that skips that pre-filter, such as a batch audit
// testing every candidate against every named family directly, got false YES verdicts whenever the
// two families just happened to share a generic T-child set despite having completely different
// heads -- see [[feedback_use_yellow_line_for_collection_matching]]). Then mirrors collect.ts's
// renderRequiredLine/computeRowInfos exactly: every one of the family's own lowest-order T-children
// (family.tChildPlains) must appear among `candidate`'s own top-level T-children (by
// resolvedGenomeName), AND every top-level T-child must be accounted for -- either itself satisfying
// that requirement, or carrying a direct one-level "bypass" (one of ITS OWN T-children, i.e. a
// grandchild of `candidate`, whose exact fold equals `searchedFamilyName` itself, not any
// AC-recursion -- see collect.ts's findBypassMatches). Throws if `searchedFamilyName` isn't a
// NAMED_FAMILIES entry -- ONLY the 32 hand-authored S_1-S_32 (+shifts) families have one; a
// registry-only fold (S_33+, the vast majority of the registry as of 2026-09-20) has no
// tChildPlains to check against at all. A caller that resolves `searchedFamilyName` itself (e.g. by
// walking resolvedGenomeName over an arbitrary descendant node, not a known top-level search target)
// MUST check hasNamedFamilyEntry first and treat a miss as unclassifiable, not call this blindly --
// see check_ttree_extras.cpp's checkWholeTree for the pattern (found the hard way 2026-09-21: it
// crashed on ~53% of a real batch before this check was added).
bool isYellowCandidate(const stalks::Position& candidate, const stalks::SpecDB& db,
                        const std::string& searchedFamilyName);

// True iff `name` has a hand-authored NAMED_FAMILIES entry (one of the 32 S_1-S_32 families, at any
// shift) -- i.e. whether isYellowCandidate can actually be called with `name` as the
// searchedFamilyName without throwing. A registry-only fold (S_33+) returns false: those families
// are defined by live quickCanon() registry membership, not a static genome tuple with declared
// required T-children, so there is nothing for isYellowCandidate to check.
bool hasNamedFamilyEntry(const std::string& name);

// Every name hasNamedFamilyEntry accepts -- each hand-authored family at every shift 0..maxShift,
// in collectionElements.json's order -- i.e. every valid isYellowCandidate searchedFamilyName.
std::vector<std::string> allNamedFamilyNames();

// `p`'s own full genome text "(R,D,{L},{Z},[T])", T deduped and sorted. Unlike fullGenomeText, the
// ROOT is never folded to a name -- a registered rep's own quickCanon reduction is itself, so
// fullGenomeText(rep) would just print the family name (the "self-fold" bug, see
// project_collect_collections_panel); only its T-children are folded. "(UNCLASSIFIABLE)" when
// classifyAlphaGenome can't classify `p`. Shared by genome_for_reps and classify_candidates.
std::string rootGenomeText(const stalks::Position& p, const stalks::SpecDB& db);

// Testing-only: forces the internal registry-name index's one-time lazy build to happen now, with
// no collections.hpp setExcludedRegistryKey exclusion active. Call this BEFORE ever setting an
// exclusion in a leave-one-out test -- otherwise the index's first build runs UNDER that exclusion
// and gets poisoned (see this function's own definition for the full story).
void warmRegistryNameIndex();

// The NAMED_FAMILIES entry (by name) whose bare (R,D,{L},{Z}) core equals `coreKey` exactly (e.g.
// `genomeKey(*classifyAlphaGenome(p, db))`), or nullopt if no family has that core. Same
// first-match-wins resolution order as the rest of this file's NAMED_FAMILIES lookups (legacy fold
// keys, then each family's shift-0 form, then shift 1..kMaxShift) -- exposed so callers outside this file
// (e.g. tools/find_yellow_candidates.cpp) can discover which family a position's own core belongs to
// without re-deriving the NAMED_FAMILIES table.
std::optional<std::string> familyNameForCoreKey(const std::string& coreKey);

// EVERY named family whose bare (R,D,{L},{Z}) core equals `coreKey`, not just the first
// (priority-order) match familyNameForCoreKey returns -- several distinct (family, shift) pairs
// legitimately share the same bare core and differ only in required T-genes (S_1/S_15, S_6/S_8/
// S_17/S_20, S_7/S_10, S_12/S_25, S_14/S_26, S_21/S_24, at every shift -- see the 2026-09-02
// findBypassMatches/lookupGenome fix in src/ui/collect.ts for how this was first discovered).
// familyNameForCoreKey's first-match-wins is correct for DISPLAY/folding, but a discovery scan
// that tests a core-matching candidate against only the highest-priority name can never find a new
// member of a lower-priority sibling -- confirmed 2026-09-03: a real find_yellow_candidates.exe run
// found core-matching candidates for 47 families and zero went yellow anywhere except the two
// collision-immune bypass-only families (S_1/S_1⊕1), with several documented collision-losers never
// appearing in the checked list at all. Callers doing DISCOVERY (not display) should use this and
// try isYellowCandidate against every name returned, not just familyNameForCoreKey's single pick.
std::vector<std::string> allFamilyNamesForCoreKey(const std::string& coreKey);

// Exactly one special-point character present in `enc`, and it's specifically alpha ('a') -- see
// tokens.hpp's tokenChar/charToken convention (special points are the only lowercase letters this
// format's decoded text ever contains; membranes use uppercase A-V). Shared by collect_alpha_genetics,
// find_yellow_candidates, and unregistered_left_sides -- all three scan the same single-alpha
// population.
bool isSingleAlpha(const std::string& enc);

// Distinct lowercase crit-port letters ('a'-'z') appearing in a roster's authored left-side text.
int distinctPortLetters(const std::string& s);

// Undoes the Collect pane's Greek-alpha display substitution (U+03B1 -> ascii 'a') so text copied
// straight from the browser's history list can be fed back to the engine's own parser, which
// expects ascii. Shared by yellow_check and double_crit_probe -- both accept pasted candidate text.
std::string alphaGreekToAscii(const std::string& s);

// Strips the roster/paper decoration ('[', ']', '/', whitespace) a candidate is typically wrapped
// in (e.g. "[17a8/") down to the bare component text `parsePosition` expects once re-wrapped in
// "[...]" (see yellow_check.cpp's own convention). Applies alphaGreekToAscii first.
std::string toEmbeddable(const std::string& raw);

// The canonical serialized form of every single-crit family's own rep, built by substituting the
// rep's one crit port with the real ALPHA token and running it through quickCanon -- i.e. exactly
// the form a genuine member of that family reduces to under quickCanon. Double-crit reps are
// skipped (distinctPortLetters != 1): they require two distinct crit ports, which no single-alpha
// position (exactly one special-point token) can ever supply, so they can never match here.
//
// MUST be quickCanon, not plain canonicalize(): canonicalize() unconditionally DEcompresses any
// DisaPoint/Hollow/Split/Triplet token already present in its input before recompressing
// structural-only (see collections.cpp's own doc comment on this), so a rep that is ITSELF written
// with a compressed token -- "3a" (C_3), "4a" (C_4), "34a" (S_9) -- would canonicalize() back to
// its decompressed multi-region expansion instead of staying "3a"/"4a"/"34a". quickCanon's own
// final step DOES recompress (applyDisaPoints), and a position already in rep form is a fixpoint
// for it (verified: quickCanon("[3a]") == "3a"), so this matches what qc.rep actually equals for a
// genuine member. Shared by find_yellow_candidates and unregistered_left_sides (both need the same
// "is this left side already registered" rep-set membership check).
std::set<std::string> buildRepCanonSet();

}  // namespace stalks_tools
