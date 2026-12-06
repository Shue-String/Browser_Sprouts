// Hand-written types for the Emscripten-generated ./stalksWasm.js (from stalks/build_wasm.bat).
// The generated file is a committed build artifact; this declaration describes its shape so the
// TypeScript wrapper (stalks.ts) can import it without `any`. The name intentionally differs from
// the stalks.ts wrapper — a sibling stalks.js/stalks.d.ts would collide with stalks.ts under
// bundler/TS module resolution (./stalks.js would resolve to the wrapper, not the artifact).

/** The instantiated engine module. `analyze`/`canon` are the embind-bound C++ functions. */
export interface StalksModule {
  /** Analyze an encoding; returns a JSON string (see analyze.cpp / AnalysisResult in stalks.ts). */
  analyze(enc: string): string;
  /** As analyze, but a position over the automatic size gate comes back declined without the
   *  quick-canon rep or unvalued children (see analyzeIfAutoJson in analyze.hpp). */
  analyzeIfAuto(enc: string): string;
  /** On-demand full (exact) analysis up to 16 lives; same JSON shape as analyze's ok result. */
  analyzeFull(enc: string): string;
  /** On-demand quick-canon nimber up to 16 lives; returns a QuickAnalysis JSON (see stalks.ts). */
  analyzeNimber(enc: string): string;
  /** Canonicalize an encoding; returns the bracketless canonical serialization ("" on parse error). */
  canon(enc: string): string;
  /**
   * As canon, but also compresses DisaPoints ('3') -- canon's structural canon leaves those
   * decompressed since the compression is lossy for true graph identity. Display-only convenience
   * (see canonFullOnly in analyze.cpp); "" on parse error.
   */
  canonFull(enc: string): string;
  /**
   * Apply one tracked move to a decompressed parent and return the decompressed-canonical child
   * encoding plus provenance, as JSON (see applyMoveTracked in wasm_api.cpp / stalks.ts). `psrcJson`
   * is a 4-level nested int array [component][region][boundary][token] parallel to the parent.
   * kind: 0 = Enclosure (reads region, a=boundary, i, j, mask), 1 = Join (reads region, a=b1, b=b2,
   * i, j; mask ignored).
   */
  applyMoveTracked(
    parentEnc: string,
    psrcJson: string,
    kind: number,
    comp: number,
    region: number,
    a: number,
    b: number,
    i: number,
    j: number,
    mask: number,
  ): string;
  /**
   * Canonicalize an already-decompressed encoding (no pseudo-points) and return the canonical form
   * plus provenance mapping each canonical character back to its index in the INPUT string (see
   * canonicalizeTrackedProvenance in wasm_api.cpp / stalks.ts).
   */
  canonicalizeTrackedProvenance(enc: string): string;
  /**
   * Standalone quick-canon (Collections) lookup for an arbitrary encoding -- not just a
   * position's own children (see quickCanonOf in wasm_api.cpp / stalks.ts). Returns
   * {"ok":true,"enc":"<rep>","offset":0|1} or a parse/engine error.
   */
  quickCanonOf(enc: string): string;
  /** Load known quick-canon nimbers ("<enc> <nimber>" lines) into the winnability solver; returns the
   *  entry count (see winLoadSeed in wasm_api.cpp). */
  winLoadSeed(text: string): number;
  /** Begin a winnability move choice over newline-separated child encodings; JSON {ok,...}. */
  winChooseStart(childEncs: string): string;
  /** Search the current choice for up to `ms` ms; JSON {ok,state,child,positions,expanded}. */
  winChooseStep(ms: number): string;
}

/** Async factory: instantiates the WASM and resolves to the module. */
declare const createStalksModule: (overrides?: Record<string, unknown>) => Promise<StalksModule>;
export default createStalksModule;
