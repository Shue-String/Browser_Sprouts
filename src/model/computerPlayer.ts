import { analyzeIfAuto, winSeed, winChoose, winWarmUp, UNKNOWN_VALUE, type ChildInfo } from '../engine/stalks';
import { record, quickSeedEntries } from './positionCache';

/**
 * The computer player's move choice, over the engine's children of the live position (the same
 * list the Position Browser shows). It only orders children; main.ts plays them, drawn in, in this
 * order until one draws — a child whose stroke can't be synthesized is skipped, not fatal.
 *
 *   random — an immediately winning child (one that ends the game) if any, else any child.
 *   smart  — a nimber-0 child if one can be found, else any child. Known zeros first; then the
 *            children the cache doesn't value are valued on demand when the engine's automatic
 *            size gate allows it (largest minimal subposition ≤ 10 lives, analyze.cpp
 *            kAutoLives2); the ones too big for that go to the winnability solver (WinSolver,
 *            stalks/src/winnability.hpp), which hunts for one of them with value 0 without valuing
 *            them. All of it stops at the caller's deadline (main.ts COMPUTER_THINK_MS).
 *
 * Each tier is shuffled, and later tiers repeat nothing already offered.
 */
export type ComputerStrength = 'random' | 'smart';

/** A child with no moves left: making it wins on the spot. */
function endsGame(c: ChildInfo): boolean {
  return c.maxMoves === 0 || c.enc.split('+').every(p => p === 'N');
}

function shuffled<T>(xs: readonly T[]): T[] {
  const out = xs.slice();
  for (let i = out.length - 1; i > 0; i--) {
    const j = Math.floor(Math.random() * (i + 1));
    [out[i], out[j]] = [out[j], out[i]];
  }
  return out;
}

/** The child's nimber, valuing it now if the engine analyzes it automatically; null if too big. */
async function nimberOf(c: ChildInfo): Promise<number | null> {
  if (c.nimber !== UNKNOWN_VALUE) return c.nimber;
  const result = await analyzeIfAuto(c.enc);
  if (!result.ok) return null;
  record(result);
  return result.nimber;
}

/** On-demand valuation counters, filled in by computerMoveOrder for the debug timing readout. */
export interface ValuationStats {
  valued: number;      // children valued with analyze() (not already known)
  tooBig: number;      // of those, how many the engine declined (stay unknown)
  ms: number;          // total time spent in those analyze() calls (not the yields between them)
  timedOut: boolean;   // the deadline cut valuation (or the solver) short
  /** The winnability solver's part, when the too-big children went to it. */
  win?: {
    children: number;  // children handed to it
    ms: number;        // time from handing it the children to its answer
    outcome: 'zero' | 'none' | 'timeout' | 'error';
    positions: number; // positions it has seen, cumulative across turns (it keeps what it learns)
    expanded: number;  // of those, enumerated (cumulative)
  };
}

/** Hand the solver the browser's quick-canon seed once it has been fetched (its first request
 *  starts the fetch, so an early turn may run unseeded). Values are intrinsic to positions, so a
 *  seed built under an older collections registry is still true; it just matches less. */
let winSeeded = false;
function ensureWinSeed(): void {
  if (winSeeded) return;
  const minimal = Object.entries(quickSeedEntries()).filter(([enc]) => !enc.includes('+'));
  if (minimal.length === 0) return;
  winSeeded = true;
  winSeed(minimal.map(([enc, m]) => [enc, m.nimber]));
}

/** Get Smart's solver ready before its first turn: start its worker and the seed fetch, so neither
 *  comes out of the thinking time. */
export function prepareSmart(): void {
  winWarmUp();
  ensureWinSeed();
}

/** Search `kids` for a nimber-0 child with the winnability solver (in its worker) until one is
 *  found, none can be, or `deadline` passes. Returns the zero child, if found. */
async function winSearch(kids: ChildInfo[], deadline: number, stats?: ValuationStats): Promise<ChildInfo | null> {
  ensureWinSeed();
  const win: NonNullable<ValuationStats['win']> = { children: kids.length, ms: 0, outcome: 'timeout', positions: 0, expanded: 0 };
  if (stats) stats.win = win;
  const t0 = performance.now();
  const step = await winChoose(kids.map(c => c.enc), Math.max(0, deadline - t0));
  win.ms = performance.now() - t0;
  if (!step) { win.outcome = 'error'; return null; }
  win.positions = step.positions;
  win.expanded = step.expanded;
  if (step.state === 'zero') { win.outcome = 'zero'; return kids[step.child] ?? null; }
  if (step.state === 'none') { win.outcome = 'none'; return null; }
  if (stats) stats.timedOut = true;
  return null;
}

/**
 * The children to try, best first. Lazy, so Smart values only as many unknown children as it
 * takes to reach one that draws. `stats`, when given, accumulates the on-demand valuation cost.
 * `deadline` (a performance.now() time) stops valuation: once it passes, the children not yet
 * valued are offered unranked. An analyze() call already under way is synchronous and can't be cut,
 * so the deadline is checked between calls.
 */
export async function* computerMoveOrder(children: ChildInfo[], strength: ComputerStrength, stats?: ValuationStats, deadline = Infinity): AsyncGenerator<ChildInfo> {
  const playable = children.filter(c => c.move);
  const offered = new Set<ChildInfo>();
  const offer = function* (tier: ChildInfo[]): Generator<ChildInfo> {
    for (const c of tier) if (!offered.has(c)) { offered.add(c); yield c; }
  };
  if (strength === 'random') {
    yield* offer(shuffled(playable.filter(endsGame)));
  } else {
    // Known zeros first (no engine work), then the rest valued one at a time, then the ones too
    // big to value searched by the winnability solver.
    yield* offer(shuffled(playable.filter(c => c.nimber === 0)));
    const tooBig: ChildInfo[] = [];
    let outOfTime = false;
    for (const c of shuffled(playable.filter(c => c.nimber === UNKNOWN_VALUE))) {
      // analyze() is synchronous WASM behind a promise: give the frame loop (and the thinking
      // clock) a turn between children — the browser paints between tasks once a frame is due.
      await new Promise(r => setTimeout(r, 0));
      if (performance.now() >= deadline) {
        if (stats) stats.timedOut = true;
        outOfTime = true;
        break;
      }
      const t0 = performance.now();
      const nimber = await nimberOf(c);
      if (stats) {
        stats.valued++;
        if (nimber === null) stats.tooBig++;
        stats.ms += performance.now() - t0;
      }
      if (nimber === 0) yield* offer([c]);
      if (nimber === null) tooBig.push(c);
    }
    if (!outOfTime && tooBig.length > 0) {
      const zero = await winSearch(tooBig, deadline, stats);
      if (zero) yield* offer([zero]);
    }
  }
  yield* offer(shuffled(playable));
}
