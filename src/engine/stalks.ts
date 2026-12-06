/**
 * Frontend wrapper around the Stalks engine compiled to WebAssembly (stalks/build_wasm.bat →
 * ./stalks.js). The generated module is loaded lazily and once; if it hasn't been built yet the
 * dynamic import fails and we degrade gracefully to an `engine-unavailable` result so the rest of
 * the app keeps working.
 */
import type { StalksModule } from './stalksWasm.js';
import WinWorker from './winWorker.ts?worker&inline';
import type { WinRequest, WinReply } from './winWorker';

// --- Result shapes: a typed mirror of analyze.cpp's JSON ------------------------------------

/** How a child edge was reached (mirrors stalks::MoveKind: 0=Enclosure, 1=Join, 2=InteriorPseudo). */
export enum MoveKind {
  Enclosure = 0,
  Join = 1,
  InteriorPseudo = 2,
}

/**
 * Identifies which move on the parent position reaches a given child, in the engine's abstract
 * component/region/boundary index space (not live game VertexIds — see moves.hpp MoveTag).
 * boundary/mask are enclosure-only; b1/b2 are join-only; i/j are used by both. InteriorPseudo
 * moves only populate component/region/boundary/i (the pseudo token's position). `movetype` is the
 * packed special-point movetype for this edge (moves.hpp::packMovetypes) -- 0 when the parent has
 * no special point (ALPHA, ...) at all.
 */
export interface MoveInfo {
  kind: MoveKind;
  component: number;
  region: number;
  boundary: number;
  mask: number;
  b1: number;
  b2: number;
  i: number;
  j: number;
  movetype: number;
}

/**
 * A play-child of a position. nimber/minMoves/maxMoves are the UNKNOWN_VALUE sentinel (-1) when
 * the child hasn't been valued -- see AnalysisErr.children, populated for oversized ('too-large')
 * positions where valuing every child is too expensive; render -1 as "?". `quickCanon` (the
 * child's own quick-canon representative) is only populated in that same unvalued case.
 */
export interface ChildInfo {
  enc: string;
  nimber: number;
  subposCount: number;
  minMoves: number;
  maxMoves: number;
  /** The child's own lives count (Position::lives2()/2 in the engine) -- a structural property,
   * cheap regardless of whether the child was valued. */
  lives: number;
  move?: MoveInfo;
  quickCanon?: QuickCanon;
}

/** Sentinel for "not yet computed" in ChildInfo/GraphNodeMeta fields -- mirrors the engine's Node
 * placeholder sentinel (see stalks/src/graph.hpp). Real nimber/minMoves/maxMoves are always >= 0. */
export const UNKNOWN_VALUE = -1;

/**
 * Quick-canon (Collections) representative of a position: rep encoding + nimber offset.
 * `minMoves`/`maxMoves`, when present, are the quick-canon GameGraph node's own move-count bounds —
 * populated only for "whole position" usages (AnalysisOk.quickCanon, QuickAnalysisOk.quickCanon),
 * never on the cheap per-child tags (ChildInfo.quickCanon). These are NOT real game-length bounds:
 * the quick-canon tree isn't a game tree, and playing a position out for real still takes exactly as
 * many moves as the exact-canon minMoves/maxMoves already say. What they measure instead: under
 * optimal play, Collections equivalence lets a player who knows the theory pre-commit to a
 * whole future move sequence without actively choosing each move as it comes up. Quick-canon
 * minMoves/maxMoves count how many moves in an optimal-play line still require active
 * calculation/choice (until a fully general strategy, if one exists, is found) — i.e. the exact-canon
 * tree collapsed down to just its genuine decision points. Comparing this against the exact-canon
 * bounds for real n-spot games is itself the research question: a much smaller quick-canon number is
 * a signal of real strategic compression, not just an equivalent relabeling.
 */
export interface QuickCanon {
  enc: string;
  offset: number; // 0 or 1; nimber(position) === nimber(rep) ^ offset
  minMoves?: number;
  maxMoves?: number;
}

/** A play-child reduced by quickCanon, deduped by (enc, offset). nimber is the child's true value. */
export interface QuickChildInfo {
  enc: string;
  offset: number;
  nimber: number;
  subposCount: number;
}

export interface GraphNodeMeta {
  enc: string;
  nimber: number;
  minMoves: number;
  maxMoves: number;
  subposCount: number;
  children: string[];
}

export interface AnalysisOk {
  ok: true;
  canon: string;
  nimber: number;
  minMoves: number;
  maxMoves: number;
  subposCount: number;
  /** This position's own lives count (Position::lives2()/2 in the engine). Optional since
   * reconstructed AnalysisOk values (e.g. positionBrowser.ts's cache-backed path) don't always have
   * it on hand; real engine results always populate it. */
  lives?: number;
  nimberBreakdown: number[];
  children: ChildInfo[];
  quickCanon: QuickCanon;
  quickChildren: QuickChildInfo[];
  graphMeta: GraphNodeMeta[];
}

export interface AnalysisErr {
  ok: false;
  reason: 'parse-error' | 'too-large' | 'needs-calculation' | 'engine-unavailable';
  message?: string;
  canon?: string;
  maxLives2?: number;
  quickCanon?: QuickCanon; // present on 'needs-calculation' so the two-button page can show the rep
  children?: ChildInfo[]; // present on 'too-large' -- cheap to enumerate; values are UNKNOWN_VALUE
}

export type AnalysisResult = AnalysisOk | AnalysisErr;

/**
 * Result of an on-demand quick-canon nimber calculation (the "Calculate Nimber" button). `nimber` is
 * the real Grundy value; `quickCanon.minMoves`/`maxMoves` are populated too — see QuickCanon's doc
 * comment for what they mean (not real game-length bounds, but a measure of how many moves still
 * require active calculation under optimal play once collections-equivalent positions collapse).
 */
export interface QuickAnalysisOk {
  ok: true;
  reason: 'quick';
  canon: string;
  nimber: number;
  quickCanon: QuickCanon;
  quickChildren: QuickChildInfo[];
}

export type QuickAnalysisResult = QuickAnalysisOk | AnalysisErr;

// --- Lazy module loading --------------------------------------------------------------------

let modPromise: Promise<StalksModule> | null = null;
/** Set once modPromise resolves — lets callers that can tolerate "not ready yet" go sync. */
let resolvedMod: StalksModule | null = null;

function getModule(): Promise<StalksModule> {
  if (!modPromise) {
    modPromise = import('./stalksWasm.js')
      .then(m => m.default())
      .then(mod => { resolvedMod = mod; return mod; })
      .catch(err => {
        modPromise = null; // allow a later retry (e.g. after the wasm is built)
        throw err;
      });
  }
  return modPromise;
}

/**
 * Kick off the WASM module load without waiting on it. Safe to call multiple times
 * (idempotent — getModule caches the promise). Call once at app startup so canonSync
 * has a chance to be ready by the time gates that need it fire.
 */
export function preloadModule(): void {
  void getModule().catch(() => {});
}

/**
 * Synchronous canon(), available only once the module has finished loading (see
 * preloadModule). Returns null if not yet loaded/unavailable — callers must have a
 * fallback for that case (e.g. the pre-canon TS string compare) since load timing
 * isn't guaranteed, especially on the very first moves of a session.
 */
/** True once canonSync() can answer (the module has finished loading). */
export function canonReady(): boolean {
  return !!resolvedMod;
}

export function canonSync(enc: string): string | null {
  if (!resolvedMod) return null;
  try {
    return resolvedMod.canon(enc);
  } catch {
    return null;
  }
}

/**
 * As canonSync, but also compresses DisaPoints ('3') -- a display-only convenience for callers
 * that want the more compact notation and can tolerate two graph-distinct positions rendering
 * identically (see canonFullOnly in analyze.cpp). Returns null if not yet loaded/unavailable.
 */
export function canonFullSync(enc: string): string | null {
  if (!resolvedMod) return null;
  try {
    return resolvedMod.canonFull(enc);
  } catch {
    return null;
  }
}

/** Canonicalization result carrying per-character provenance — see canonicalizeTrackedProvenanceSync. */
export interface TrackedProvenanceResult {
  enc: string;
  /** src[m] = index into the INPUT string's char/charInfo array that the m-th output char descends from. */
  src: number[];
}

/**
 * Synchronous canonicalization of an already-decompressed encoding (see
 * encodePositionDecompressed in encoding.ts — no pseudo-points), with provenance mapping each
 * canonical character back to the index of the input character it descends from. Lets a caller with
 * its own per-input-char vertex binding (e.g. EncodingResult.charInfo) build a canonical-string ->
 * live-vertex binding without the engine ever seeing a live VertexId. Only available once the module
 * has finished loading (see preloadModule); returns null if not yet loaded or on any parse/engine
 * error — callers must have a fallback (e.g. showing the uncanonicalized text).
 */
export function canonicalizeTrackedProvenanceSync(enc: string): TrackedProvenanceResult | null {
  if (!resolvedMod) return null;
  try {
    const raw = JSON.parse(resolvedMod.canonicalizeTrackedProvenance(enc)) as
      | { ok: true; enc: string; src: number[] }
      | { ok: false; reason: string; message?: string };
    if (!raw.ok) return null;
    return { enc: raw.enc, src: raw.src };
  } catch {
    return null;
  }
}

/** Analyze an encoding. Never rejects — engine/parse problems come back as an `ok:false` result. */
export async function analyze(enc: string): Promise<AnalysisResult> {
  return runAnalysis(mod => mod.analyze(enc));
}

/**
 * analyze() for a caller that only wants the value when the engine computes it automatically (the
 * computer player): a position over the size gate comes back declined with just its reason, canon
 * and maxLives2 — no quickCanon or children, which analyze() would enumerate (canonicalizing every
 * grandchild) for the Position Browser. Never rejects.
 */
export async function analyzeIfAuto(enc: string): Promise<AnalysisResult> {
  return runAnalysis(mod => mod.analyzeIfAuto(enc));
}

async function runAnalysis(call: (mod: StalksModule) => string): Promise<AnalysisResult> {
  let mod: StalksModule;
  try {
    mod = await getModule();
  } catch {
    return unavailable();
  }
  try {
    return JSON.parse(call(mod)) as AnalysisResult;
  } catch (e) {
    return { ok: false, reason: 'parse-error', message: e instanceof Error ? e.message : String(e) };
  }
}

/** Result of quickCanonOf: the quick-canon representative + offset of an arbitrary encoding. */
export type QuickCanonOfResult =
  | { ok: true; enc: string; offset: number }
  | { ok: false; reason: 'parse-error' | 'engine-error' | 'engine-unavailable'; message?: string };

/**
 * Standalone quick-canon (Collections) lookup for an ARBITRARY encoding -- unlike
 * `AnalysisOk.quickCanon`/`quickChildren`, which only cover a position's own value and its own
 * children, this works on any encoding a caller already has in hand (e.g. one specific T-child's
 * own canon() pulled out of a fully-valued `children: ChildInfo[]` list). Used to dedupe such a
 * list down to one representative per quick-canon equivalence class -- see
 * collect.ts/collectGenetics.ts's T-row declutter. `enc` need not be decompressed. Never rejects.
 */
export async function quickCanonOf(enc: string): Promise<QuickCanonOfResult> {
  let mod: StalksModule;
  try {
    mod = await getModule();
  } catch {
    return { ok: false, reason: 'engine-unavailable', message: 'Stalks engine not built yet.' };
  }
  try {
    return JSON.parse(mod.quickCanonOf(enc)) as QuickCanonOfResult;
  } catch (e) {
    return { ok: false, reason: 'parse-error', message: e instanceof Error ? e.message : String(e) };
  }
}

// --- Winnability solver (the computer player's move choice) ----------------------------------
//
// The solver runs in a Web Worker with its own engine instance (winWorker.ts): one choice is one
// uninterrupted search of up to the caller's time limit, which is what the solver's budgeted rounds
// need, and the page stays responsive meanwhile. The worker is started on first use, and keeps
// what it learns between choices.

/** One choice's answer: `child` indexes the list given to winChoose (state 'zero'). */
export interface WinStep {
  state: 'zero' | 'none' | 'pending';
  child: number;
  positions: number;   // positions the solver has seen (cumulative across choices)
  expanded: number;    // positions whose moves it has enumerated (cumulative)
}

let winWorker: Worker | null = null;
let winSeedText: string | null = null;          // re-sent to a replacement worker
let winNextId = 0;
const winPending = new Map<number, (r: WinReply) => void>();
let winBusy = 0;                                 // choices in flight

function worker(): Worker {
  if (winWorker) return winWorker;
  const w = new WinWorker();
  w.onmessage = (ev: MessageEvent<WinReply>) => {
    const done = winPending.get(ev.data.id);
    winPending.delete(ev.data.id);
    done?.(ev.data);
  };
  w.onerror = () => dropWorker();
  winWorker = w;
  if (winSeedText !== null) w.postMessage({ id: winNextId++, kind: 'seed', text: winSeedText } satisfies WinRequest);
  return w;
}

/** Terminate the worker (its knowledge goes with it); anything waiting on it resolves as failed. */
function dropWorker(): void {
  winWorker?.terminate();
  winWorker = null;
  winBusy = 0;
  for (const [id, done] of winPending) done({ id, ok: false, message: 'worker stopped' });
  winPending.clear();
}

function request(req: WinRequest): Promise<WinReply> {
  return new Promise(resolve => {
    winPending.set(req.id, resolve);
    worker().postMessage(req);
  });
}

/** Start the solver's worker ahead of its first choice (instantiating its engine takes a moment). */
export function winWarmUp(): void {
  worker();
}

/** Give the solver known quick-canon nimbers (keyed by quick-canon representative). The worker
 *  restarts its solver on a new seed. */
export function winSeed(entries: Iterable<[string, number]>): void {
  const lines: string[] = [];
  for (const [enc, nimber] of entries) lines.push(`${enc} ${nimber}`);
  winSeedText = lines.join('\n');
  if (winWorker) void request({ id: winNextId++, kind: 'seed', text: winSeedText });
}

/**
 * Search `encs` (any canon form) for a child of value 0, for up to `ms` ms (an expansion under way
 * finishes first). Null on an engine error. A choice still running from an abandoned turn would
 * hold the worker until its own time ran out, so starting a new one stops that worker instead.
 */
export async function winChoose(encs: string[], ms: number): Promise<WinStep | null> {
  if (winBusy > 0) dropWorker();
  winBusy++;
  const r = await request({ id: winNextId++, kind: 'choose', encs, ms });
  winBusy = Math.max(0, winBusy - 1);
  if (!r.ok || r.state === undefined) return null;
  return { state: r.state, child: r.child ?? -1, positions: r.positions ?? 0, expanded: r.expanded ?? 0 };
}

/** Engine-unavailable error, shared by the on-demand entry points. */
function unavailable(): AnalysisErr {
  return {
    ok: false,
    reason: 'engine-unavailable',
    message: 'Stalks engine not built yet — run stalks\\build_wasm.bat.',
  };
}

/**
 * On-demand full (exact) game-tree analysis, up to 16 lives — the "Calculate Game Tree" button.
 * Same result shape as analyze(); may take a few moments for large positions. Never rejects.
 */
export async function analyzeFull(enc: string): Promise<AnalysisResult> {
  let mod: StalksModule;
  try {
    mod = await getModule();
  } catch {
    return unavailable();
  }
  try {
    return JSON.parse(mod.analyzeFull(enc)) as AnalysisResult;
  } catch (e) {
    return { ok: false, reason: 'parse-error', message: e instanceof Error ? e.message : String(e) };
  }
}

/**
 * On-demand quick-canon nimber, up to 16 lives — the "Calculate Nimber" button. Returns the exact
 * Grundy value plus the quick-canon representative and children. Never rejects.
 */
export async function analyzeNimber(enc: string): Promise<QuickAnalysisResult> {
  let mod: StalksModule;
  try {
    mod = await getModule();
  } catch {
    return unavailable();
  }
  try {
    return JSON.parse(mod.analyzeNimber(enc)) as QuickAnalysisResult;
  } catch (e) {
    return { ok: false, reason: 'parse-error', message: e instanceof Error ? e.message : String(e) };
  }
}

/** Canonicalize an encoding to its bracketless canon form. Returns '' if unavailable/invalid. */
export async function canon(enc: string): Promise<string> {
  try {
    const mod = await getModule();
    return mod.canon(enc);
  } catch {
    return '';
  }
}

/** As canon, but also compresses DisaPoints -- see canonFullSync's doc comment. Returns '' if
 * unavailable/invalid. */
export async function canonFull(enc: string): Promise<string> {
  try {
    const mod = await getModule();
    return mod.canonFull(enc);
  } catch {
    return '';
  }
}

// --- Tracked move application (M2: engine computes the child from a move) --------------------
//
// The engine takes a decompressed parent encoding plus per-token provenance and a move descriptor,
// applies the move, cleans up + canonicalizes, and returns the decompressed-canonical child
// encoding with provenance carried through. This replaces deriving the child encoding from live
// geometry: geometry becomes a checker, not the source of truth. See project_encoding_canon_rework.

/** Provenance sentinels (mirror stalks::GEN_SRC / the untracked default in position.hpp). */
export const GEN_SRC = -2; // token GENERATED by the move (the new midpoint vertex); no parent
// -1 = untracked: provenance not maintained for this token (never minted here).

/**
 * Per-token provenance parallel to a Position's serialization: src[component][region][boundary][k]
 * is the srcId of the k-th token of that boundary. serialize() emits exactly one character per
 * token (a letter/'9' for a membrane, a digit otherwise), so PosSrc zips against the encoding by
 * walking both in the same component/region/boundary/token order. A srcId is GEN_SRC, -1 (untracked), or
 * the caller's parent live VertexId.
 */
export type PosSrc = number[][][][];

/** TS mirror of stalks::TrackedCanon: the decompressed-canonical child + parallel provenance. */
export interface TrackedChild {
  enc: string;
  src: PosSrc;
}

/**
 * Which move to apply, in the PARENT's decompressed-canonical index space (component/region/
 * boundary/endpoint indices, NOT live VertexIds — the forward-translation layer maps a drawn move
 * into these indices via the maintained parent map). Enclosure connects two endpoints on one
 * boundary of one region (i === j is a self-connection, legal for spots/appendages) and splits the
 * region; `mask` distributes the region's other boundaries between the two arc sides (bit k set =>
 * the k-th other boundary, skipping `boundary`, goes with the appended side). Join connects two
 * endpoints on two DIFFERENT boundaries b1, b2 of one region and fuses them (no mask).
 */
export type MoveDescriptor =
  | {
      kind: MoveKind.Enclosure;
      component: number;
      region: number;
      boundary: number;
      i: number;
      j: number;
      mask: number;
    }
  | {
      kind: MoveKind.Join;
      component: number;
      region: number;
      b1: number;
      b2: number;
      i: number;
      j: number;
    };

type TrackedResultRaw =
  | { ok: true; enc: string; src: PosSrc }
  | { ok: false; reason: string; message?: string };

export type TrackedResult =
  | { ok: true; child: TrackedChild }
  | { ok: false; reason: string; message?: string };

/**
 * Apply one move to a decompressed parent, returning the decompressed-canonical child encoding and
 * provenance. `parentEnc` MUST be the decompressed encoding whose token walk `parentSrc` is
 * parallel to (the frontend maintains that decompressed form + map). Never rejects — engine/parse
 * problems come back as an `ok:false` result.
 */
export async function applyMoveTracked(
  parentEnc: string,
  parentSrc: PosSrc,
  move: MoveDescriptor,
): Promise<TrackedResult> {
  let mod: StalksModule;
  try {
    mod = await getModule();
  } catch {
    return { ok: false, reason: 'engine-unavailable', message: 'Stalks engine not built yet.' };
  }
  // a/b carry (boundary, unused) for enclosure and (b1, b2) for join; mask is enclosure-only.
  const a = move.kind === MoveKind.Enclosure ? move.boundary : move.b1;
  const b = move.kind === MoveKind.Enclosure ? 0 : move.b2;
  const mask = move.kind === MoveKind.Enclosure ? move.mask : 0;
  try {
    const raw = JSON.parse(
      mod.applyMoveTracked(
        parentEnc,
        JSON.stringify(parentSrc),
        move.kind,
        move.component,
        move.region,
        a,
        b,
        move.i,
        move.j,
        mask,
      ),
    ) as TrackedResultRaw;
    if (!raw.ok) return { ok: false, reason: raw.reason, message: raw.message };
    return { ok: true, child: { enc: raw.enc, src: raw.src } };
  } catch (e) {
    return { ok: false, reason: 'parse-error', message: e instanceof Error ? e.message : String(e) };
  }
}
