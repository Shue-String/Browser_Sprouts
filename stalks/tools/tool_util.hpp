#pragma once
// Small helpers shared by the offline tools.
#include <string>

namespace stalks_tools {

// A CSV field, always quoted (encodings contain commas), embedded quotes doubled.
inline std::string csvQuote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"')
            out += '"';
        out += c;
    }
    out += '"';
    return out;
}

// Append `s` to `out` as one quoted CSV field.
inline void csvField(std::string& out, const std::string& s) { out += csvQuote(s); }

}  // namespace stalks_tools
