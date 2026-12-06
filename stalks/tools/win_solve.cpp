// Offline tool: decide whether the n-spot start (or any position) is a win for the player to
// move, without valuing the whole game tree -- see src/winnability.hpp for the algorithm.
//
// Usage: win_solve <spots | encoding> [options]
//   --seed <file>     known values to start from; repeatable. Either a quick-canon .sprout master
//                     (every stored nimber) or an earlier win file (nimbers + winnable bits).
//   --out <file>      write the win file (the certificate under the start position)
//   --seed-leaves     in --out, leave seeded positions as leaves instead of re-deriving their
//                     evidence (smaller and faster, but the file then leans on the seed)
//   --verify          check every value this run established against an exact GameGraph built
//                     in-process (slow beyond 5-6 spots; a testing aid)
//   --children        list the position's distinct children instead of solving: one line each,
//                     the raw child encoding, a tab, then its quick-canon form (offset as *k);
//                     deduped by quick-canon form, ready to pass back to win_solve one by one
//
// A seed's values are true whatever registry it was built under; a stale seed just hits less.

#include "collections.hpp"
#include "encoding.hpp"
#include "graph.hpp"
#include "moves.hpp"
#include "savefile.hpp"
#include "winnability.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace stalks;

namespace {

bool isWinFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    char magic[4] = {};
    if (!in.read(magic, 4))
        throw std::runtime_error("cannot read '" + path + "'");
    return std::string(magic, 4) == "SPRW";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::string target, outPath;
        std::vector<std::string> seedPaths;
        bool seedLeaves = false, verify = false, listChildren = false;
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--seed" && i + 1 < argc)
                seedPaths.push_back(argv[++i]);
            else if (a == "--out" && i + 1 < argc)
                outPath = argv[++i];
            else if (a == "--seed-leaves")
                seedLeaves = true;
            else if (a == "--verify")
                verify = true;
            else if (a == "--children")
                listChildren = true;
            else if (target.empty() && a.rfind("--", 0) != 0)
                target = a;
            else
                target.clear(), i = argc;
        }
        if (target.empty()) {
            std::cerr << "usage: win_solve <spots | encoding> [--seed <file>]... [--out <file>]"
                         " [--seed-leaves] [--verify] [--children]\n";
            return 2;
        }
        const bool isSpots = target.find_first_not_of("0123456789") == std::string::npos &&
                             std::atoi(target.c_str()) >= 1 && target.size() <= 2;
        const std::string startEnc = isSpots ? startEncoding(std::atoi(target.c_str())) : target;

        if (listChildren) {
            std::set<std::string> seen;
            forEachMove(parsePosition(startEnc).decompressed(), [&](Position&& raw, const MoveTag&) {
                const QuickCanonResult q = quickCanon(raw);
                const std::string quick =
                    serialize(q.rep) + (q.offset ? "*" + std::to_string(q.offset) : "");
                if (seen.insert(quick).second)
                    std::cout << serialize(raw) << "\t" << quick << "\n";
            });
            return 0;
        }

        std::vector<std::shared_ptr<SolvedDB>> nimberSeeds;
        std::vector<std::shared_ptr<WinDB>> winSeeds;
        for (const std::string& path : seedPaths) {
            if (isWinFile(path)) {
                winSeeds.push_back(std::make_shared<WinDB>(loadWinFromFile(path)));
                std::cerr << "seed " << path << ": win file, " << winSeeds.back()->entries().size()
                          << " positions"
                          << (winSeeds.back()->registryFingerprint() == registryFingerprint()
                                  ? ""
                                  : " (built under a different registry)")
                          << "\n";
            } else {
                nimberSeeds.push_back(std::make_shared<SolvedDB>(loadGraphFromFile(path)));
                if (nimberSeeds.back()->mode() != GameGraph::Mode::Quick)
                    std::cerr << "note: " << path << " is an EXACT save; its encodings rarely "
                                 "match quick-canon forms\n";
                std::cerr << "seed " << path << ": " << nimberSeeds.back()->size() << " positions\n";
            }
        }
        WinSeed seed = [&](const std::string& enc, WinSeedValue& out) {
            for (const auto& db : nimberSeeds)
                if (const SolvedDB::Value* v = db->findMinimal(enc)) {
                    out.nimber = v->nimber;
                    return true;
                }
            bool found = false;
            for (const auto& db : winSeeds)
                if (const WinDB::Entry* e = db->find(enc)) {
                    if (e->nimber >= 0) {
                        out.nimber = e->nimber;
                        return true;
                    }
                    out.notNimber |= e->notNimber;
                    found = true;
                }
            return found;
        };

        const auto t0 = std::chrono::steady_clock::now();
        auto secs = [&] {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        };
        WinSolver solver(seed);
        double lastReport = 0;
        solver.onProgress = [&](const WinSolver::Stats& s) {
            if (secs() - lastReport < 30)
                return;
            lastReport = secs();
            std::cerr << "  [" << static_cast<long long>(lastReport) << "s] positions " << s.nodes
                      << ", expanded " << s.expanded << ", searches " << s.searches << " ("
                      << s.nimberSearches << " for a nimber > 0)\n";
        };

        std::cout.setf(std::ios::unitbuf);  // results appear as they happen, even when redirected
        const WinSolver::Verdict v = solver.solve(parsePosition(startEnc));
        const double solveSecs = secs();
        const WinSolver::Stats atVerdict = solver.stats();
        std::cout << startEnc << ": " << (v.winnable ? "WINNABLE" : "NOT winnable")
                  << (v.nimber >= 0 ? " (nimber " + std::to_string(v.nimber) + ")"
                                    : " (nimber unknown)")
                  << "\n";
        auto report = [&](const char* label, const WinSolver::Stats& s, double t) {
            std::cout << label << ": " << s.nodes << " positions seen (" << s.seedHits
                      << " from seed), " << s.expanded << " expanded (" << s.rawMoves
                      << " moves applied), " << s.suspensions << " suspensions, " << s.searches
                      << " searches (" << s.nimberSearches << " for a nimber > 0, "
                      << s.exactValues << " exact values forced), " << s.canonMisses
                      << " quick-canons, " << t
                      << "s\n";
        };
        report("verdict", atVerdict, solveSecs);

        if (!outPath.empty()) {
            solver.closeCertificate(!seedLeaves);
            const std::size_t written = solver.saveToFile(outPath);
            report("with certificate", solver.stats(), secs());
            const WinDB back = loadWinFromFile(outPath);  // re-checks every node's evidence
            const auto bytes = std::ifstream(outPath, std::ios::binary | std::ios::ate).tellg();
            const bool same = back.rootWinnable() == v.winnable && back.entries().size() == written;
            std::cout << outPath << ": " << written << " nodes, " << bytes << " bytes, reload "
                      << (same ? "verified" : "MISMATCH") << "\n";
            if (!same)
                return 1;
        }

        if (verify) {
            GameGraph exact(GameGraph::Mode::Exact);
            long long checked = 0, nimbers = 0, bad = 0;
            for (const WinNode& n : solver.nodes()) {
                if (!n.expanded)
                    continue;  // nothing established here beyond what the seed said
                const int truth = exact.ensure(parsePosition(n.enc))->nimber;
                ++checked;
                bool ok;
                if (n.nimber >= 0) {
                    ++nimbers;
                    ok = n.nimber == truth;
                } else {
                    ok = truth > 31 || !((n.notNimber >> truth) & 1u);  // truth not ruled out
                }
                if (!ok && ++bad <= 10)
                    std::cout << "  WRONG " << n.enc << ": solver "
                              << (n.nimber >= 0 ? "G" + std::to_string(n.nimber)
                                                : "not-mask " + std::to_string(n.notNimber))
                              << ", exact G" << truth << "\n";
            }
            const int rootTruth = exact.ensure(parsePosition(startEnc))->nimber;
            if ((rootTruth != 0) != v.winnable || (v.nimber >= 0 && v.nimber != rootTruth))
                ++bad, std::cout << "  WRONG start: exact G" << rootTruth << "\n";
            std::cout << "verify: " << checked << " established values checked against the exact "
                      << "graph (" << nimbers << " nimbers, " << (checked - nimbers)
                      << " exclusion sets), start exact G" << rootTruth << ": "
                      << (bad ? std::to_string(bad) + " WRONG" : "all correct") << "\n";
            if (bad)
                return 1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "win_solve: " << e.what() << "\n";
        return 1;
    }
}
