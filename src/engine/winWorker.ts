/**
 * Web Worker hosting the winnability solver for the computer player (see stalks.ts, winChoose).
 *
 * It runs its own instance of the engine, so a search can block for the whole thinking time in ONE
 * call -- the solver's budgeted rounds only work within a call (each call starts them over), and
 * slicing the search on the main thread to keep the page painting made it many times slower. The
 * solver persists in this worker between requests, so what it learns carries from turn to turn.
 *
 * Requests are handled in order; each gets one reply carrying its id.
 *   {id, kind: 'seed', text}           -> {id, ok: true}                (see winLoadSeed, wasm_api.cpp)
 *   {id, kind: 'choose', encs, ms}     -> {id, ok, state, child, positions, expanded}
 */
import createStalksModule from './stalksWasm.js';

export type WinRequest =
  | { id: number; kind: 'seed'; text: string }
  | { id: number; kind: 'choose'; encs: string[]; ms: number };

export type WinReply =
  | { id: number; ok: true; state?: 'zero' | 'none' | 'pending'; child?: number; positions?: number; expanded?: number }
  | { id: number; ok: false; message: string };

const modPromise = createStalksModule();

self.onmessage = async (ev: MessageEvent<WinRequest>) => {
  const req = ev.data;
  const reply = (r: WinReply): void => { self.postMessage(r); };
  try {
    const mod = await modPromise;
    if (req.kind === 'seed') {
      mod.winLoadSeed(req.text);
      reply({ id: req.id, ok: true });
      return;
    }
    const start = JSON.parse(mod.winChooseStart(req.encs.join('\n'))) as { ok: boolean; message?: string };
    if (!start.ok) { reply({ id: req.id, ok: false, message: start.message ?? 'winChooseStart failed' }); return; }
    const step = JSON.parse(mod.winChooseStep(req.ms)) as
      | { ok: true; state: 'zero' | 'none' | 'pending'; child: number; positions: number; expanded: number }
      | { ok: false; message?: string };
    if (!step.ok) { reply({ id: req.id, ok: false, message: step.message ?? 'winChooseStep failed' }); return; }
    reply({ id: req.id, ok: true, state: step.state, child: step.child, positions: step.positions, expanded: step.expanded });
  } catch (e) {
    reply({ id: req.id, ok: false, message: e instanceof Error ? e.message : String(e) });
  }
};
