/**
 * Test cases for moves the app can't draw: loadable save files (Load button) for positions where
 * some engine child is out of reach, <outDir>/cases.json (a machine-readable list of those
 * children) and <outDir>/REPORT.md (the same list for reading, with what gets drawn instead).
 *
 * Each position is tested exactly as the app will see it after Load: serialize -> deserialize ->
 * recomputeRegions -> layout relax. A child is judged two ways, matching the app's two routes to a
 * stroke (main.ts synthesizeVerifiedMove / precomputeChildrenMoves):
 *   candidates       — its own candidate strokes (resolveMoveVertices -> candidateStrokeStream):
 *                      'reached', 'unreached', 'untranslated' (the move has no live-vertex reading)
 *                      or 'illegal-endpoints' (it names a vertex with no free valence);
 *   anyRouterReading — whether ANY reading the router can draw on the position lands on it
 *                      (moveRouter allRoutedMoves, the Position Browser's background pass).
 * A child is recorded when either fails; it is UNDRAWABLE in the app when both do.
 *
 *   npx esbuild scripts/route/failureSaves.ts --bundle --platform=node --format=esm --outfile=<tmp>/f.mjs
 *   NO_MAIN=1 node <tmp>/f.mjs [games=25] [maxSpots=7] [seeds=4,5] [outDir=failureSaves]
 *   NO_MAIN=1 node <tmp>/f.mjs check [dir=failureSaves]
 *
 * `check` re-judges every recorded child of <dir>/cases.json against the current code and prints
 * what changed: the regression test for router / translation fixes. (Env ONLY=<file substring>
 * limits it to matching saves.)
 *
 * Each save's report entry also says whether Recreate (synthesizeMove, as the app runs it) can
 * replay the game's own move sequence back to that position.
 */
import { writeFileSync, mkdirSync, readFileSync } from 'node:fs';
import type { GameState } from '../../src/model/types';
import type { SpherePoint, RotationMatrix } from '../../src/math/sphere';
import { createInitialState, cloneState } from '../../src/model/gameState';
import { applyMove, recomputeRegions } from '../../src/model/moves';
import { encodePosition, encodePositionDecompressed, stateCanon } from '../../src/model/encoding';
import { analyze, canon, canonFull, MoveKind } from '../../src/engine/stalks';
import type { ChildInfo, MoveInfo } from '../../src/engine/stalks';
import { recomputeSpotLabels, labelledMoveCode, resolveLabelledMove } from '../../src/model/vertexLabels';
import { parseMoveSequence } from '../../src/model/moveCodeParse';
import type { ResolvedMove } from '../../src/model/moveCodeParse';
import { synthesizeMove } from '../../src/model/recreate';
import { serializeGameState, deserializeGameState } from '../../src/model/saveState';
import type { HistoryStepInput, SaveFileV2 } from '../../src/model/saveState';
import { strokeCrossesEdges } from '../../src/model/strokeSynthesis';
import { routeSpecsFor, faceMeshFor, routeOnMesh } from '../../src/model/moveRouter';
import type { RouteSpec } from '../../src/model/moveRouter';
import { enumerateAll, relax, parsedFor, edgeCrossings, mulberry32, pipelineSynth } from './routeHarness';

const IDENTITY = [1, 0, 0, 0, 1, 0, 0, 0, 1] as unknown as RotationMatrix;

type CandidateStatus = 'reached' | 'unreached' | 'untranslated' | 'illegal-endpoints';

/** One recorded child of a position: the engine's move, where it should land, and how it fared. */
interface CaseChild {
  enc: string;
  canon: string;
  move: MoveInfo;
  candidates: CandidateStatus;
  anyRouterReading: boolean;
  /** The move's live-vertex reading on the loaded board (absent when 'untranslated'). */
  lo?: number;
  hi?: number;
  brackets?: number[] | null;
}

/** One save file and the children of its position that some route couldn't reach. */
interface CaseEntry {
  file: string;
  seed: number;
  game: number;
  move: number;
  spots: number;
  position: string;
  /** Edge pairs that already cross in the loaded drawing (a layout bug: nothing near them is legal). */
  crossings: number;
  children: CaseChild[];
}

interface CasesFile {
  generated: string;
  games: number;
  maxSpots: number;
  seeds: number[];
  cases: CaseEntry[];
}

const undrawable = (c: CaseChild): boolean => c.candidates !== 'reached' && !c.anyRouterReading;
const failed = (c: CaseChild): boolean => c.candidates !== 'reached' || !c.anyRouterReading;

/** Exact canon, plus canonFull's compact spelling when it differs — the compact form merges
 *  positions that differ only by DisaPoint ('3') compression, so it can't show the difference. */
async function pretty(enc: string): Promise<string> {
  const exact = enc === 'N' ? 'N' : await canon(enc);
  const compact = exact === 'N' ? 'N' : await canonFull(exact);
  return compact && compact !== exact ? `${exact} (compact ${compact})` : exact;
}

function describeMove(mv: MoveInfo): string {
  return mv.kind === MoveKind.Enclosure
    ? `Enclosure comp ${mv.component} region ${mv.region} boundary ${mv.boundary} tokens ${mv.i}→${mv.j} mask ${mv.mask}`
    : `Join comp ${mv.component} region ${mv.region} boundary ${mv.b1} token ${mv.i} → boundary ${mv.b2} token ${mv.j}`;
}

/** Replays a labelled ("nL:") move sequence through Recreate's synthesizeMove, as the app does; the
 *  0-based index of the first move it can't reproduce, or -1 when every move replays. */
function recreateStopsAt(seqText: string): number {
  const seq = parseMoveSequence(seqText);
  const st = createInitialState(seq.spots);
  for (let i = 0; i < seq.moves.length; i++) {
    const parsed: ResolvedMove = resolveLabelledMove(seq.moves[i], st.spotLabels);
    const stroke = synthesizeMove(st, parsed, true);
    if (!stroke) return i;
    const before = cloneState(st);
    applyMove(st, { v1: parsed.lo, v2: parsed.hi, stroke });
    st.spotLabels = recomputeSpotLabels(before.spotLabels, before, st, parsed.lo, parsed.hi);
    relax(st);
  }
  return -1;
}

/** Every partition reading of the specs between one endpoint pair. */
function expandSpecs(specs: RouteSpec[], boundaryCount: number): RouteSpec[] {
  const out = new Map<string, RouteSpec>();
  for (const s of specs) {
    if (s.kind === 'join') { out.set(JSON.stringify([s.a, s.c]), s); continue; }
    const rest = [...Array(boundaryCount).keys()].filter(x => x !== s.a.b);
    if (rest.length > 7) { out.set(JSON.stringify([s.a, s.c, [...s.withArc]]), s); continue; }
    for (let mask = 0; mask < 1 << rest.length; mask++) {
      const withArc = new Set(rest.filter((_, t) => (mask >> t) & 1));
      out.set(JSON.stringify([s.a, s.c, [...withArc]]), { ...s, withArc });
    }
  }
  return [...out.values()];
}

/** A save's position as Load rebuilds it (`raw`), and as the app has it once the layout physics has
 *  settled (`loaded`) — the router needs that room, so the settled board is the one that is judged. */
function boardsOf(save: SaveFileV2): { raw: GameState; loaded: GameState } {
  const raw = deserializeGameState(save).state;
  recomputeRegions(raw);
  const loaded = cloneState(raw);
  relax(loaded);
  recomputeRegions(loaded);
  return { raw, loaded };
}

/** Judge one engine move on `loaded` both ways (see the file header). `reach` is enumerateAll(loaded). */
async function judge(
  loaded: GameState,
  enc: string,
  move: MoveInfo,
  reach: Map<string, unknown>,
): Promise<CaseChild> {
  const target = await canon(enc);
  const child: CaseChild = { enc, canon: target, move, candidates: 'untranslated', anyRouterReading: reach.has(target) };
  const p = parsedFor(loaded, { move } as ChildInfo);
  if (!p) return child;
  child.lo = p.lo; child.hi = p.hi; child.brackets = p.brackets;
  const deg = (v: number): number => loaded.vertices.get(v)?.degree ?? 9;
  const legal = p.lo === p.hi ? deg(p.lo) <= 1 : deg(p.lo) <= 2 && deg(p.hi) <= 2;
  child.candidates = !legal ? 'illegal-endpoints' : (await pipelineSynth(loaded, p, target)) ? 'reached' : 'unreached';
  return child;
}

/** Every distinct drawable-kind child of `loaded` (the Position Browser's list), judged. */
async function judgeAll(loaded: GameState): Promise<CaseChild[]> {
  const res = await analyze(encodePositionDecompressed(loaded).text || 'N'); // the Position Browser's analysis text (see main.ts liveAnalysisText)
  const reach = await enumerateAll(loaded);
  const out: CaseChild[] = [];
  const seen = new Set<string>();
  for (const c of res.children ?? []) {
    if (!c.move || c.move.kind === MoveKind.InteriorPseudo) continue;
    const tc = await canon(c.enc);
    if (seen.has(tc)) continue;
    seen.add(tc);
    out.push(await judge(loaded, c.enc, c.move, reach));
  }
  return out;
}

/** REPORT.md lines for one recorded child: the move, its translation, and what gets drawn instead. */
async function reportChild(loaded: GameState, c: CaseChild): Promise<string[]> {
  const verdict = undrawable(c) ? 'UNDRAWABLE' : c.anyRouterReading ? 'own candidates miss it; another router reading reaches it' : 'own candidates reach it; no router reading does';
  const lines = [`- **${await pretty(c.enc)}** — ${verdict} — engine move: ${describeMove(c.move)}`];
  if (c.candidates === 'untranslated' || c.lo === undefined || c.hi === undefined) {
    lines.push('  - hover couldn\'t translate this move to live vertices');
    return lines;
  }
  const ends = c.lo === c.hi ? `self-loop at vertex ${c.lo}` : `vertex ${c.lo} → vertex ${c.hi}`;
  const br = c.brackets ? `; bracketed (lo→hi side) boundaries containing [${c.brackets.join(', ')}]` : '';
  const legal = c.candidates !== 'illegal-endpoints';
  lines.push(`  - hover's translation: ${ends}${br}${legal ? '' : ' — **illegal for those vertices, so the translation itself is wrong**'}`);
  if (!legal || c.candidates === 'reached') return lines;
  // What every router reading between those endpoints actually produces.
  const p = parsedFor(loaded, { move: c.move } as ChildInfo)!;
  const outcomes = new Map<string, number>();
  let routeFails = 0, crossing = 0;
  for (const { region, specs } of routeSpecsFor(loaded, p)) {
    const mesh = faceMeshFor(loaded, region);
    for (const s of expandSpecs(specs, region.boundaries.length)) {
      const stroke = routeOnMesh(mesh, s);
      if (!stroke) { routeFails++; continue; }
      if (strokeCrossesEdges(loaded, stroke)) { crossing++; continue; }
      const t = cloneState(loaded);
      try { applyMove(t, { v1: p.lo, v2: p.hi, stroke }); } catch { continue; }
      const got = await pretty(await stateCanon(t));
      outcomes.set(got, (outcomes.get(got) ?? 0) + 1);
    }
  }
  const got = [...outcomes.keys()].map(o => `\`${o}\``).join(', ') || '(nothing)';
  const extra = `${routeFails ? `; ${routeFails} reading(s) failed to route` : ''}${crossing ? `; ${crossing} crossed an existing edge` : ''}`;
  lines.push(`  - every stroke between those endpoints gives instead: ${got}${extra}`);
  return lines;
}

function tally(children: CaseChild[]): string {
  const n = (f: (c: CaseChild) => boolean): number => children.filter(f).length;
  return `${n(undrawable)} undrawable (neither route); ${n(c => c.candidates !== 'reached')} missed by their own candidates ` +
    `(${n(c => c.candidates === 'unreached')} unreached, ${n(c => c.candidates === 'untranslated')} untranslated, ${n(c => c.candidates === 'illegal-endpoints')} illegal endpoints); ` +
    `${n(c => !c.anyRouterReading)} reached by no router reading`;
}

async function generate(args: string[]): Promise<void> {
  const [gamesArg, maxSpotsArg, seedsArg, outArg] = args;
  const games = Number(gamesArg ?? 25);
  const maxSpots = Number(maxSpotsArg ?? 7);
  const seeds = (seedsArg ?? '4,5').split(',').map(Number);
  const outDir = outArg ?? 'failureSaves';
  mkdirSync(outDir, { recursive: true });
  const report: string[] = [];
  const cases: CaseEntry[] = [];
  let positions = 0, childrenTotal = 0, brokenDrawings = 0;

  for (const seed of seeds) {
    Math.random = mulberry32(seed);
    for (let g = 0; g < games; g++) {
      const spots = 2 + Math.floor(Math.random() * (maxSpots - 1));
      const state = createInitialState(spots);
      const history: HistoryStepInput[] = [];
      const tokens: string[] = [];
      for (let m = 0; m < 3 * spots; m++) {
        const save = serializeGameState(state, IDENTITY, spots, tokens, null, history);
        const { raw, loaded } = boardsOf(save);
        const children = await judgeAll(loaded);
        if (children.length === 0) break;
        positions++;
        childrenTotal += children.length;
        const failing = children.filter(failed);

        if (failing.length > 0) {
          const name = `fail-s${seed}-g${g}-m${m}.json`;
          writeFileSync(`${outDir}/${name}`, JSON.stringify(save));
          const crossings = edgeCrossings(loaded);
          if (crossings.length) brokenDrawings++;
          const position = encodePosition(loaded).text;
          cases.push({ file: name, seed, game: g, move: m, spots, position, crossings: crossings.length, children: failing });
          report.push(`## ${name}`, '');
          report.push(`Position \`${position}\` — ${spots} spots, ${m} moves played  `);
          const seqText = `${spots}L:${tokens.join('/')}`;
          const stop = tokens.length ? recreateStopsAt(seqText) : -1;
          report.push(`Move sequence: \`${seqText}\` — Recreate replays it: ${stop < 0 ? 'yes, all moves' : `**no, stops at move ${stop + 1}** (\`${tokens[stop]}\`)`}`, '');
          if (crossings.length) {
            report.push(`**This drawing already has crossing edges** (layout-physics bug — no stroke near them can be legal): ${crossings.slice(0, 4).join('; ')}`, '');
          }
          for (const c of failing) report.push(...await reportChild(loaded, c));
          report.push('');
          console.log(`${name}: ${failing.length} recorded, ${failing.filter(undrawable).length} undrawable${crossings.length ? ' (drawing has crossings)' : ''}`);
        }

        // Advance with a random drawable child, recording history + tokens like live play.
        // (strokes must fit `state`'s own geometry, which is the raw reload, not the settled test copy)
        const options = [...(await enumerateAll(raw)).values()];
        if (options.length === 0) break;
        const pick = options[Math.floor(Math.random() * options.length)];
        const stroke: SpherePoint[] = pick.stroke.map(q => ({ ...q }));
        const before = cloneState(state);
        applyMove(state, { v1: pick.v1, v2: pick.v2, stroke });
        // Labelled codes, as live play records them: a save's moveSequence is the labelled form.
        state.spotLabels = recomputeSpotLabels(before.spotLabels, before, state, pick.v1, pick.v2);
        tokens.push(labelledMoveCode(before, pick.v1, pick.v2, state));
        history.push({ state: before, committed: { v1: pick.v1, v2: pick.v2, rawStroke: stroke } });
        relax(state);
      }
    }
  }

  const recorded = cases.flatMap(c => c.children);
  const summary = `${cases.length} save files from ${positions} positions in ${games} random games per seed (seeds ${seeds.join(', ')}; ≤${maxSpots} spots). ` +
    `Of ${childrenTotal} distinct children: ${tally(recorded)}. ${brokenDrawings} of these positions have crossing edges.`;
  const header = [
    "# Positions where some move can't be drawn", '',
    summary, '',
    'Load a file with the Load button. The recorded children are rows in the Position Browser\'s child list: ' +
      'hovering an undrawable one shows a red ring on its endpoints (with Debug → Pause Recreations on, also the strokes that were tried). ' +
      'Vertex numbers are the ids the board\'s id toggle shows. "Hover\'s translation" is how the app maps the engine\'s ' +
      'move onto live vertices — it can be wrong itself, so a failure there is a translation bug, not a drawing bug. ' +
      '`cases.json` holds the same children for `failureSaves.ts check`.', '',
  ];
  writeFileSync(`${outDir}/REPORT.md`, [...header, ...report].join('\n'));
  const file: CasesFile = { generated: new Date().toISOString(), games, maxSpots, seeds, cases };
  writeFileSync(`${outDir}/cases.json`, JSON.stringify(file, null, 1));
  console.log(summary);
}

/** Re-judge every recorded child against the current code and say what changed. */
async function check(dir: string): Promise<void> {
  const file = JSON.parse(readFileSync(`${dir}/cases.json`, 'utf8')) as CasesFile;
  const only = process.env.ONLY;
  const before: CaseChild[] = [], after: CaseChild[] = [];
  for (const entry of file.cases) {
    if (only && !entry.file.includes(only)) continue;
    const { loaded } = boardsOf(JSON.parse(readFileSync(`${dir}/${entry.file}`, 'utf8')) as SaveFileV2);
    const reach = await enumerateAll(loaded);
    for (const was of entry.children) {
      const now = await judge(loaded, was.enc, was.move, reach);
      before.push(was); after.push(now);
      if (now.candidates !== was.candidates || now.anyRouterReading !== was.anyRouterReading) {
        const show = (c: CaseChild): string => `${c.candidates}/${c.anyRouterReading ? 'routed' : 'unrouted'}`;
        const word = undrawable(was) && !undrawable(now) ? 'FIXED' : !undrawable(was) && undrawable(now) ? 'WORSE' : 'changed';
        console.log(`${word}  ${entry.file}  ${was.canon}: ${show(was)} -> ${show(now)}`);
      }
    }
  }
  console.log(`${before.length} recorded children re-judged (candidates/any-router-reading):`);
  console.log(`  recorded: ${tally(before)}`);
  console.log(`  now:      ${tally(after)}`);
}

async function main(): Promise<void> {
  const args = process.argv.slice(2);
  if (args[0] === 'check') await check(args[1] ?? 'failureSaves');
  else await generate(args);
}

void main();
