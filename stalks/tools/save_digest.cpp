// Offline tool: a content digest of .sprout save files, for "did the save change?" checks.
//
// A save's BYTES are not reproducible -- the writer emits each node's edges in GameGraph's edge
// order, which is by node address, so two runs of the same engine give different files. What is
// reproducible is the content: the set of stored nodes, and for each node the multiset of its
// edges (the child's component encodings + the quick-canon offset). This tool hashes exactly that,
// independent of node order and edge order, so equal digests mean equal game graphs.
//
// Usage:
//   save_digest <file.sprout>...              one line per file: name, mode, nodes, edges, digest
//   save_digest --check <golden.txt> <dir>    re-digest every file named in the golden list (as
//                                             written by the mode above, names relative to <dir>)
//                                             and fail (exit 1) on any difference
//   save_digest --dump <out.txt> <file>       one sorted line per node ("enc: child child ..."),
//                                             for diffing two saves whose digests differ
//
// The digest is two independent 64-bit FNV-1a hashes of each node's canonical line, summed over
// the nodes (so node order is irrelevant) and printed as 32 hex digits.

#include "savefile.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace stalks;

namespace {

std::uint64_t fnv1a(const std::string& s, std::uint64_t h) {
    for (unsigned char ch : s) {
        h ^= ch;
        h *= 1099511628211ull;
    }
    return h;
}

struct Digest {
    bool quick = false;
    std::size_t nodes = 0;
    std::size_t edges = 0;
    std::uint64_t a = 0, b = 0;

    std::string hex() const {
        char buf[33];
        std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(a),
                      static_cast<unsigned long long>(b));
        return buf;
    }
    std::string line(const std::string& name) const {
        std::ostringstream o;
        o << name << ' ' << (quick ? "quick" : "exact") << ' ' << nodes << ' ' << edges << ' '
          << hex();
        return o.str();
    }
};

// Scan one save, handing each node's canonical line ("enc: edge edge ...", edges sorted; an edge is
// its component encodings sorted and joined by '+', then "^offset" when the offset is non-zero) to
// `onLine`, and return the digest.
template <typename F>
Digest scan(const std::string& path, F&& onLine) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot open '" + path + "'");
    Digest d;
    std::vector<std::string> encs;  // by stream index, so an edge's parts can be named
    const GameGraph::Mode mode = scanSave(in, [&](std::size_t, const SaveNode& node) {
        std::vector<std::string> edges;
        for (const SaveEdge& e : node.edges) {
            std::vector<std::string> parts;
            for (std::size_t p : e.parts)
                parts.push_back(encs[p]);
            std::sort(parts.begin(), parts.end());
            std::string s;
            for (const std::string& p : parts)
                s += (s.empty() ? "" : "+") + p;
            if (e.offset)
                s += "^" + std::to_string(e.offset);
            edges.push_back(std::move(s));
        }
        std::sort(edges.begin(), edges.end());
        std::string line = node.enc + ":";
        for (const std::string& e : edges)
            line += " " + e;
        d.a += fnv1a(line, 14695981039346656037ull);
        d.b += fnv1a(line, 0x9e3779b97f4a7c15ull);
        ++d.nodes;
        d.edges += node.edges.size();
        onLine(line);
        encs.push_back(node.enc);
    });
    d.quick = (mode == GameGraph::Mode::Quick);
    return d;
}

std::string baseName(const std::string& path) {
    const std::size_t cut = path.find_last_of("/\\");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const std::string first = argc > 1 ? argv[1] : "";
        if (first == "--dump" && argc == 4) {
            std::vector<std::string> lines;
            scan(argv[3], [&](const std::string& l) { lines.push_back(l); });
            std::sort(lines.begin(), lines.end());
            std::ofstream out(argv[2], std::ios::binary);
            for (const std::string& l : lines)
                out << l << '\n';
            return 0;
        }
        if (first == "--check" && argc == 4) {
            std::ifstream golden(argv[2]);
            if (!golden)
                throw std::runtime_error(std::string("cannot open '") + argv[2] + "'");
            int bad = 0, total = 0;
            std::string want;
            while (std::getline(golden, want)) {
                if (!want.empty() && want.back() == '\r')
                    want.pop_back();
                if (want.empty() || want[0] == '#')
                    continue;
                const std::string name = want.substr(0, want.find(' '));
                std::string got;
                try {
                    got = scan(std::string(argv[3]) + "/" + name, [](const std::string&) {}).line(name);
                } catch (const std::exception& e) {
                    got = name + " ERROR " + e.what();
                }
                ++total;
                if (got == want) {
                    std::cout << "ok    " << got << "\n";
                } else {
                    ++bad;
                    std::cout << "DIFF  want " << want << "\n      got  " << got << "\n";
                }
            }
            std::cout << (bad ? "SAVE DIGEST FAIL: " : "save digests ok: ") << (total - bad) << "/"
                      << total << " match\n";
            return bad ? 1 : 0;
        }
        if (argc < 2 || first.rfind("--", 0) == 0) {
            std::cerr << "usage: save_digest <file.sprout>...\n"
                         "       save_digest --check <golden.txt> <dir>\n"
                         "       save_digest --dump <out.txt> <file.sprout>\n";
            return 2;
        }
        for (int i = 1; i < argc; ++i)
            std::cout << scan(argv[i], [](const std::string&) {}).line(baseName(argv[i])) << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "save_digest: " << e.what() << "\n";
        return 1;
    }
}
