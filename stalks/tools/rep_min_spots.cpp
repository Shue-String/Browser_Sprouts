// Offline tool: for every collection, the smallest spot count n at which its REP -- treated as if
// it were a registered element -- would be matched in the real game tree (the "repMinSpots" a
// collection entry could carry next to its elements' own "minSpots").
//
// quickCanon can't tell us this: the rep is never registered as an element, and an element with a
// smaller minSpots reduces INTO the rep, so a quick-canon graph shows the rep from the element's n
// on. The EXACT canon masters hold the unreduced game, so a rep occurring there is a genuine
// occurrence. For each n the tool loads <dir>/<n>_spot_master_exact.sprout, runs every stored
// minimal position through collections.cpp's candidateLeftSideKeys (the keys steps 3-5 would look
// up, no reduction applied) and records the first n at which each rep's key (shapedLeftSideKey)
// shows up.
//
// The very same scan is run for every ELEMENT too, as a check on the method: its recomputed
// minSpots must agree with the "minSpots" recorded in collectionElements.json (null = not found by
// the scanned range; recorded values above <maxN> can only be confirmed as "not found by maxN").
//
// Usage: rep_min_spots <savesDir> <maxN> [out.tsv]
//   <savesDir> holds 2_spot_master_exact.sprout .. <maxN>_spot_master_exact.sprout.
// out.tsv defaults to "rep_min_spots.tsv" (one row per collection).
#include "collections.hpp"
#include "encoding.hpp"
#include "json.hpp"
#include "savefile.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using namespace stalks;

namespace {

struct Target {
    std::string collection;
    bool isRep = false;
    std::string enc;
    int recorded = -1;   // elements only: the JSON minSpots, -1 when null
    int found = -1;      // first n at which quickCanon would have matched this key, -1 = not found by maxN
    int foundRaw = -1;   // first n at which it occurs in a stored (unreduced) position as it stands
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: rep_min_spots <savesDir> <maxN> [out.tsv]\n";
        return 1;
    }
    const std::string dir = argv[1];
    const int maxN = std::atoi(argv[2]);
    const std::string outPath = argc >= 4 ? argv[3] : "rep_min_spots.tsv";

    // Every rep and every element, keyed by its shaped left-side key (several targets can share a key).
    std::vector<Target> targets;
    std::vector<std::string> collections;  // JSON order
    std::map<std::string, std::string> repOf;
    const json::Value& doc = collectionElementsJson();
    for (const auto& c : json::asArray(json::member(doc, "collections", "root"), "collections")) {
        const std::string& name = json::asString(json::member(c, "name", "collection"), "name");
        const std::string& rep = json::asString(json::member(c, "rep", name), name + ".rep");
        collections.push_back(name);
        repOf[name] = rep;
        targets.push_back({name, true, rep, -1, -1});
        for (const auto& o : json::asArray(json::member(c, "offsets", name), name + ".offsets"))
            for (const char* section : {"single", "double", "multi", "unhandled"}) {
                const json::Value* sec = o.find(section);
                if (!sec) continue;
                for (const auto& e : json::asArray(json::member(*sec, "elements", name), name + ".elements")) {
                    const json::Value* ms = e.find("minSpots");
                    const int recorded = (ms && ms->kind == json::Value::Kind::Number) ? static_cast<int>(ms->number) : -1;
                    targets.push_back({name, false, json::asString(json::member(e, "encoding", name), name + ".encoding"),
                                       recorded, -1});
                }
            }
    }

    std::unordered_map<std::string, std::vector<std::size_t>> byKey;
    std::size_t unkeyed = 0;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        try {
            byKey[shapedLeftSideKey(targets[i].enc)].push_back(i);
        } catch (const std::exception&) {
            ++unkeyed;  // e.g. a display-only member the finders can't express
        }
    }
    std::cerr << targets.size() << " targets (" << collections.size() << " reps + elements), "
              << byKey.size() << " distinct keys, " << unkeyed << " without a key\n";

    int scanned = 0;
    for (int n = 2; n <= maxN; ++n) {
        const std::string path = dir + "/" + std::to_string(n) + "_spot_master_exact.sprout";
        std::ifstream probe(path, std::ios::binary);
        if (!probe) {
            std::cerr << "no " << path << " -- stopping at n=" << (n - 1) << "\n";
            break;
        }
        const SolvedDB db = loadGraphFromFile(path);
        std::size_t open = 0;
        for (const auto& t : targets)
            if (t.found < 0) ++open;
        std::cerr << n << "-spot exact: " << db.size() << " minimal positions, " << open << " targets still unseen\n";
        for (const auto& entry : db.entries()) {
            const Position p = parsePosition(entry.enc);
            // As stored: the chunk is already there.
            for (const std::string& key : candidateLeftSideKeys(p)) {
                const auto it = byKey.find(key);
                if (it == byKey.end()) continue;
                for (std::size_t i : it->second) {
                    if (targets[i].foundRaw < 0) targets[i].foundRaw = n;
                    if (targets[i].found < 0) targets[i].found = n;
                }
            }
            // Under quickCanon: also every chunk exposed by an earlier swap in the reduction chain,
            // i.e. whenever an element with that left side would actually have fired.
            std::set<std::string> seen;
            setCandidateObserver(&seen);
            quickCanon(p);
            setCandidateObserver(nullptr);
            for (const std::string& key : seen) {
                const auto it = byKey.find(key);
                if (it == byKey.end()) continue;
                for (std::size_t i : it->second)
                    if (targets[i].found < 0) targets[i].found = n;
            }
        }
        scanned = n;
    }

    // Per collection: repMinSpots, the smallest recorded/recomputed element minSpots, and the flag.
    std::ofstream f(outPath, std::ios::binary);
    f << "collection\trep\trepMinSpots\trepFirstSeenRaw\tminElementMinSpots(recorded)\tminElementMinSpots(recomputed)\telements\tflag\n";
    long long elemAgree = 0, elemDisagree = 0, elemBeyond = 0;
    std::vector<std::string> disagreements;
    for (const auto& name : collections) {
        int repFound = -1, repRaw = -1, recMin = 1 << 20, recomputedMin = 1 << 20, nElems = 0;
        for (const auto& t : targets) {
            if (t.collection != name) continue;
            if (t.isRep) { repFound = t.found; repRaw = t.foundRaw; continue; }
            ++nElems;
            if (t.recorded >= 0) recMin = std::min(recMin, t.recorded);
            if (t.found >= 0) recomputedMin = std::min(recomputedMin, t.found);
            if (t.recorded > scanned) ++elemBeyond;
            else if (t.recorded == t.found) ++elemAgree;
            else {
                ++elemDisagree;
                if (disagreements.size() < 25)
                    disagreements.push_back(name + " [" + t.enc + "/ recorded " + std::to_string(t.recorded) +
                                            " recomputed " + std::to_string(t.found));
            }
        }
        const auto show = [](int v) { return v < 0 || v == (1 << 20) ? std::string("null") : std::to_string(v); };
        std::string flag;
        if (recomputedMin != (1 << 20) && (repFound < 0 || recomputedMin < repFound)) flag = "ELEMENT_BEFORE_REP";
        else if (repFound < 0) flag = "REP_NOT_FOUND";
        f << name << '\t' << repOf[name] << '\t' << show(repFound) << '\t' << show(repRaw) << '\t' << show(recMin) << '\t'
          << show(recomputedMin) << '\t' << nElems << '\t' << flag << '\n';
    }
    std::cerr << "scanned n=2.." << scanned << "; element check vs recorded minSpots: " << elemAgree << " agree, "
              << elemDisagree << " disagree, " << elemBeyond << " recorded beyond n=" << scanned << " (unverifiable)\n";
    for (const auto& d : disagreements) std::cerr << "  DISAGREE " << d << "\n";
    std::cerr << "-> " << outPath << "\n";
    return 0;
}
