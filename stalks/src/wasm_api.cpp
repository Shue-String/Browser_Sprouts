// Emscripten/embind entry points for the browser build. Compiled only by build_wasm.bat
// (never by the native CMake target, which does not have <emscripten/bind.h>).
#include "analyze.hpp"
#include "canon.hpp"      // canonicalizeDecompressedTracked
#include "collections.hpp" // quickCanon
#include "encoding.hpp"   // parsePosition, serialize
#include "json_util.hpp"  // jsonStr
#include "moves.hpp"      // enclosureChildTracked / joinChildTracked, Enclosure/Join
#include "tokens.hpp"     // EncodingError
#include "position.hpp"   // Position, CompSrc
#include "winnability.hpp" // WinSolver (the computer player's move choice)

#include <emscripten/bind.h>

#include <cctype>
#include <cstdlib>
#include <chrono>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// analyzeJson never throws (it reports parse/size errors as JSON). canonOnly does throw on a
// malformed encoding; swallow it here so no C++ exception ever crosses into JS.
std::string canonSafe(const std::string& enc) {
    try {
        return stalks::canonOnly(enc);
    } catch (...) {
        return std::string();
    }
}

// As canonSafe, but via canonFullOnly (also compresses DisaPoints) -- see that function's doc
// comment.
std::string canonFullSafe(const std::string& enc) {
    try {
        return stalks::canonFullOnly(enc);
    } catch (...) {
        return std::string();
    }
}

// --- Minimal nested-integer-array JSON reader ----------------------------------------------
//
// The only structured input applyMoveTracked takes is the parent provenance: a 4-level nested
// array of ints, [component][region][boundary][token], parallel to the parent Position's
// components/regions/boundaries/tokens (i.e. std::vector<stalks::CompSrc>). The engine emits JSON
// by hand and has no parser, so this hand-rolled reader (ints, arrays, whitespace only) covers
// exactly what we need without pulling in a JSON dependency.

struct Cur {
    const std::string& s;
    std::size_t i = 0;
};

void skipWs(Cur& c) {
    while (c.i < c.s.size()) {
        const char ch = c.s[c.i];
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')
            ++c.i;
        else
            break;
    }
}

int readInt(Cur& c) {
    skipWs(c);
    const std::size_t start = c.i;
    if (c.i < c.s.size() && (c.s[c.i] == '-' || c.s[c.i] == '+'))
        ++c.i;
    while (c.i < c.s.size() && std::isdigit(static_cast<unsigned char>(c.s[c.i])))
        ++c.i;
    if (c.i == start || (c.i == start + 1 && !std::isdigit(static_cast<unsigned char>(c.s[start]))))
        throw std::runtime_error("provenance JSON: expected integer");
    return std::stoi(c.s.substr(start, c.i - start));
}

// Read a bracketed array whose elements are produced by `elem`. Handles the empty array.
template <class F>
auto readArray(Cur& c, F elem) -> std::vector<decltype(elem(c))> {
    skipWs(c);
    if (c.i >= c.s.size() || c.s[c.i] != '[')
        throw std::runtime_error("provenance JSON: expected '['");
    ++c.i;
    std::vector<decltype(elem(c))> out;
    skipWs(c);
    if (c.i < c.s.size() && c.s[c.i] == ']') {
        ++c.i;
        return out;
    }
    while (true) {
        out.push_back(elem(c));
        skipWs(c);
        if (c.i >= c.s.size())
            throw std::runtime_error("provenance JSON: unterminated array");
        if (c.s[c.i] == ',') {
            ++c.i;
            continue;
        }
        if (c.s[c.i] == ']') {
            ++c.i;
            break;
        }
        throw std::runtime_error("provenance JSON: expected ',' or ']'");
    }
    return out;
}

std::vector<int> readBnd(Cur& c) { return readArray(c, readInt); }              // [k]
std::vector<std::vector<int>> readReg(Cur& c) { return readArray(c, readBnd); } // [b][k]
stalks::CompSrc readComp(Cur& c) { return readArray(c, readReg); }             // [r][b][k]

std::vector<stalks::CompSrc> parsePosSrc(const std::string& json) {
    Cur c{json};
    auto v = readArray(c, readComp); // [i][r][b][k]
    skipWs(c);
    if (c.i != c.s.size())
        throw std::runtime_error("provenance JSON: trailing characters");
    return v;
}

// --- Nested-integer-array JSON writer (mirror of the reader) -------------------------------
void writeInt(std::string& o, int v) { o += std::to_string(v); }

template <class T, class F>
void writeArray(std::string& o, const std::vector<T>& v, F elem) {
    o += '[';
    for (std::size_t k = 0; k < v.size(); ++k) {
        if (k)
            o += ',';
        elem(o, v[k]);
    }
    o += ']';
}

void writeBnd(std::string& o, const std::vector<int>& v) { writeArray(o, v, writeInt); }
void writeReg(std::string& o, const std::vector<std::vector<int>>& v) { writeArray(o, v, writeBnd); }
void writeComp(std::string& o, const stalks::CompSrc& v) { writeArray(o, v, writeReg); }
void writePosSrc(std::string& o, const std::vector<stalks::CompSrc>& v) { writeArray(o, v, writeComp); }

std::string jsonError(const std::string& reason, const std::string& message) {
    std::string o = "{\"ok\":false,\"reason\":\"";
    o += reason;
    o += "\",\"message\":";
    stalks::jsonStr(o, message);
    o += "}";
    return o;
}

// Apply one tracked move to a decompressed parent and return the decompressed-canonical child
// encoding plus provenance, as JSON. `parentEnc` MUST be the decompressed encoding whose token
// walk `psrcJson` is parallel to (no pseudo-points); the frontend maintains that decompressed
// form. `kind` is stalks::MoveKind (0 = Enclosure, 1 = Join). Enclosure reads (region, a=boundary,
// i, j, mask); Join reads (region, a=b1, b=b2, i, j) and ignores mask.
//
// Success shape:  {"ok":true,"enc":"<child>","src":[[[[int...]]]]}
//   `src` is parallel to vector<CompSrc> of the *child*: src[i][r][b][k] is the srcId of the k-th
//   token of boundary b of region r of child component i. Because serialize() emits exactly one
//   character per token (a letter/'9' for a membrane, a digit otherwise) and skips only the
//   ','/'|'/'+' separators, the frontend can zip `src` against `enc` by walking both in the same
//   component/region/boundary/token order. srcId GEN_SRC (-2) marks a generated (new midpoint)
//   token; -1 is untracked; anything else is the caller's parent VertexId.
// Failure shape:  {"ok":false,"reason":"...","message":"..."}.
std::string applyMoveTracked(std::string parentEnc, std::string psrcJson, int kind, int comp,
                             int region, int a, int b, int i, int j, int mask) {
    try {
        const stalks::Position parent = stalks::parsePosition(parentEnc);
        const std::vector<stalks::CompSrc> psrc = parsePosSrc(psrcJson);
        if (comp < 0 || static_cast<std::size_t>(comp) >= parent.components.size())
            return jsonError("bad-move", "component index out of range");
        if (psrc.size() != parent.components.size())
            return jsonError("bad-provenance", "provenance length != component count");

        const stalks::TrackedCanon parentTC{parent, psrc};
        stalks::TrackedCanon tc;
        if (kind == static_cast<int>(stalks::MoveKind::Enclosure)) {
            stalks::Enclosure m;
            m.region = static_cast<std::uint32_t>(region);
            m.boundary = static_cast<std::uint32_t>(a);
            m.i = i;
            m.j = j;
            m.mask = static_cast<std::uint32_t>(mask);
            tc = stalks::enclosureChildTracked(parentTC, static_cast<std::size_t>(comp), m);
        } else if (kind == static_cast<int>(stalks::MoveKind::Join)) {
            stalks::Join m;
            m.region = static_cast<std::uint32_t>(region);
            m.b1 = static_cast<std::uint32_t>(a);
            m.b2 = static_cast<std::uint32_t>(b);
            m.i = i;
            m.j = j;
            tc = stalks::joinChildTracked(parentTC, static_cast<std::size_t>(comp), m);
        } else {
            return jsonError("bad-move", "unsupported move kind (expected 0=Enclosure, 1=Join)");
        }

        std::string out = "{\"ok\":true,\"enc\":\"";
        out += stalks::serialize(tc.pos);
        out += "\",\"src\":";
        writePosSrc(out, tc.src);
        out += "}";
        return out;
    } catch (const std::exception& e) {  // EncodingError included
        return jsonError("engine-error", e.what());
    } catch (...) {
        return jsonError("engine-error", "unknown");
    }
}

// Canonicalize an already-decompressed encoding (no pseudo-points; see encodePositionDecompressed
// in encoding.ts) and return the canonical form together with provenance tracing each canonical
// token back to its position in the INPUT string. Unlike applyMoveTracked, provenance is seeded
// here rather than supplied by the caller: token k of the input (in component/region/boundary/
// walk order, i.e. the same order serialize() emits characters) is seeded with srcId = k. Pure
// canonicalization never generates or consumes tokens, so every output token traces back to
// exactly one input token -- `src` is always the same length as the number of emitted characters,
// with no GEN_SRC/-1 entries.
//
// Success shape: {"ok":true,"enc":"<canonical>","src":[int,...]} where src[m] is the input-token
// index (0-based, in input walk/char order) that the m-th character of `enc` descends from. The
// frontend zips this against its own per-input-char provenance (e.g. EncodingResult.charInfo) to
// get a canonical-string -> live-vertex binding, without the engine ever seeing a live VertexId.
// Failure shape: {"ok":false,"reason":"...","message":"..."}.
std::string canonicalizeTrackedProvenance(std::string enc) {
    try {
        const stalks::Position p = stalks::parsePosition(enc);

        std::vector<stalks::CompSrc> psrc;
        psrc.reserve(p.components.size());
        int seq = 0;
        for (const auto& comp : p.components) {
            stalks::CompSrc src;
            src.resize(comp.regions.size());
            for (std::size_t r = 0; r < comp.regions.size(); ++r) {
                src[r].resize(comp.regions[r].size());
                for (std::size_t b = 0; b < comp.regions[r].size(); ++b) {
                    const auto& bnd = comp.regions[r][b];
                    src[r][b].resize(bnd.size());
                    for (std::size_t k = 0; k < bnd.size(); ++k)
                        src[r][b][k] = seq++;
                }
            }
            psrc.push_back(std::move(src));
        }

        const stalks::TrackedCanon tc =
            stalks::canonicalizeDecompressedTracked(stalks::TrackedCanon{p, psrc});

        std::string out = "{\"ok\":true,\"enc\":\"";
        out += stalks::serialize(tc.pos);
        out += "\",\"src\":[";
        bool first = true;
        for (const auto& src : tc.src) {
            for (const auto& reg : src) {
                for (const auto& bnd : reg) {
                    for (int v : bnd) {
                        if (!first)
                            out += ',';
                        first = false;
                        out += std::to_string(v);
                    }
                }
            }
        }
        out += "]}";
        return out;
    } catch (const std::exception& e) {  // EncodingError included
        return jsonError("engine-error", e.what());
    } catch (...) {
        return jsonError("engine-error", "unknown");
    }
}

// Standalone quick-canon (Collections) lookup for an ARBITRARY encoding -- not just a
// position's own children (which analyze()'s `quickCanon`/`quickChildren` fields already cover).
// Needed so a caller holding some other position's full canon (e.g. one specific play-child
// already picked out of a fully-valued children list) can find which quick-canon equivalence
// class it falls into, to dedupe a list of such children down to one representative per class
// (the Collect pane's T-row declutter). Mirrors
// writeQuickCanon's JSON shape in analyze.cpp: {"enc":..,"offset":..}.
//
// Success shape: {"ok":true,"enc":"<rep>","offset":0|1}. Failure shape (malformed input):
// {"ok":false,"reason":"parse-error","message":"..."}.
std::string quickCanonOf(std::string enc) {
    try {
        const stalks::Position p = stalks::parsePosition(enc);
        const stalks::QuickCanonResult qc = stalks::quickCanon(p);
        std::string out = "{\"ok\":true,\"enc\":";
        stalks::jsonStr(out, stalks::serialize(qc.rep));
        out += ",\"offset\":";
        out += std::to_string(qc.offset);
        out += "}";
        return out;
    } catch (const stalks::EncodingError& e) {
        return jsonError("parse-error", e.what());
    } catch (const std::exception& e) {
        return jsonError("engine-error", e.what());
    } catch (...) {
        return jsonError("engine-error", "unknown");
    }
}

// --- Winnability solver, for the computer player -------------------------------------------
//
// One solver lives across calls, so what it learns about positions (values are intrinsic to a
// position, whatever game it came up in) carries from turn to turn. It is dropped and started over
// once it grows past kWinSolverCap positions + cached raw children, to stay well inside the fixed
// 256 MB heap (build_wasm.bat), and after any engine error.

constexpr std::size_t kWinSolverCap = 150000;

std::unordered_map<std::string, int>& winSeedValues() {
    static std::unordered_map<std::string, int> m;
    return m;
}

std::unique_ptr<stalks::WinSolver>& winSolver() {
    static std::unique_ptr<stalks::WinSolver> s;
    return s;
}

void freshWinSolver() {
    winSolver() = std::make_unique<stalks::WinSolver>(
        [](const std::string& enc, stalks::WinSeedValue& out) {
            const auto& m = winSeedValues();
            const auto it = m.find(enc);
            if (it == m.end())
                return false;
            out.nimber = it->second;
            return true;
        });
}

// Known quick-canon nimbers for the solver to start from: lines of "<encoding> <nimber>" (the
// browser's master_meta_quick seed, keyed by quick-canon representative). Replaces any earlier
// seed and starts a fresh solver. Returns the entry count.
int winLoadSeed(std::string text) {
    auto& m = winSeedValues();
    m.clear();
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t eol = text.find('\n', i);
        if (eol == std::string::npos)
            eol = text.size();
        const std::size_t sp = text.rfind(' ', eol);
        if (sp != std::string::npos && sp > i)
            m[text.substr(i, sp - i)] = std::atoi(text.c_str() + sp + 1);
        i = eol + 1;
    }
    freshWinSolver();
    return static_cast<int>(m.size());
}

// Begin a move choice over the given children ('\n'-separated encodings, any canon form):
// see WinSolver::startChoice. {"ok":true} or {"ok":false,"reason":...,"message":...}.
std::string winChooseStart(std::string childEncs) {
    try {
        auto& s = winSolver();
        if (!s || s->nodes().size() + s->stats().canonMisses > kWinSolverCap)
            freshWinSolver();
        std::vector<stalks::Position> kids;
        std::size_t i = 0;
        while (i <= childEncs.size()) {
            std::size_t eol = childEncs.find('\n', i);
            if (eol == std::string::npos)
                eol = childEncs.size();
            if (eol > i)
                kids.push_back(stalks::parsePosition(childEncs.substr(i, eol - i)));
            i = eol + 1;
        }
        s->startChoice(kids);
        return "{\"ok\":true}";
    } catch (const std::bad_alloc&) {
        winSolver().reset();
        return jsonError("out-of-memory", "winnability solver ran out of memory");
    } catch (const std::exception& e) {
        winSolver().reset();
        return jsonError("engine-error", e.what());
    }
}

// Search the current choice for up to `ms` milliseconds (an expansion under way finishes first).
// {"ok":true,"state":"zero"|"none"|"pending","child":<index, for zero>,"positions":..,
//  "expanded":..} or {"ok":false,...}.
std::string winChooseStep(double ms) {
    try {
        auto& s = winSolver();
        if (!s)
            return jsonError("no-choice", "winChooseStart was not called (or failed)");
        s->setDeadline(stalks::WinSolver::Clock::now() +
                       std::chrono::microseconds(static_cast<long long>(ms * 1000)));
        int zero = -1;
        const stalks::WinSolver::Choice c = s->continueChoice(zero);
        std::string o = "{\"ok\":true,\"state\":\"";
        o += c == stalks::WinSolver::Choice::Zero ? "zero"
             : c == stalks::WinSolver::Choice::NoZero ? "none" : "pending";
        o += "\",\"child\":" + std::to_string(zero);
        o += ",\"positions\":" + std::to_string(s->stats().nodes);
        o += ",\"expanded\":" + std::to_string(s->stats().expanded);
        o += '}';
        return o;
    } catch (const std::bad_alloc&) {
        winSolver().reset();
        return jsonError("out-of-memory", "winnability solver ran out of memory");
    } catch (const std::exception& e) {
        winSolver().reset();
        return jsonError("engine-error", e.what());
    }
}

}  // namespace

EMSCRIPTEN_BINDINGS(stalks_module) {
    emscripten::function("analyze", &stalks::analyzeJson);
    emscripten::function("analyzeIfAuto", &stalks::analyzeIfAutoJson);
    emscripten::function("analyzeFull", &stalks::analyzeFullJson);
    emscripten::function("analyzeNimber", &stalks::analyzeNimberJson);
    emscripten::function("canon", &canonSafe);
    emscripten::function("canonFull", &canonFullSafe);
    emscripten::function("applyMoveTracked", &applyMoveTracked);
    emscripten::function("canonicalizeTrackedProvenance", &canonicalizeTrackedProvenance);
    emscripten::function("quickCanonOf", &quickCanonOf);
    emscripten::function("winLoadSeed", &winLoadSeed);
    emscripten::function("winChooseStart", &winChooseStart);
    emscripten::function("winChooseStep", &winChooseStep);
}
