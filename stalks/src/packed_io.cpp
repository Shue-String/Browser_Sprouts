#include "packed_io.hpp"

#include <algorithm>
#include <istream>
#include <ostream>
#include <stdexcept>

namespace stalks {

// --- LEB128 unsigned varints + length-prefixed strings ---

void putVarint(std::ostream& out, std::uint64_t v) {
    do {
        std::uint8_t b = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;
        if (v)
            b |= 0x80;
        out.put(static_cast<char>(b));
    } while (v);
}

void putByte(std::ostream& out, std::uint8_t b) { out.put(static_cast<char>(b)); }

std::uint8_t getByte(std::istream& in) {
    const int c = in.get();
    if (c == std::char_traits<char>::eof())
        throw std::runtime_error("savefile: unexpected end of stream");
    return static_cast<std::uint8_t>(c);
}

std::uint64_t getVarint(std::istream& in) {
    std::uint64_t v = 0;
    int shift = 0;
    for (;;) {
        const std::uint8_t b = getByte(in);
        v |= static_cast<std::uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80))
            return v;
        shift += 7;
        if (shift >= 64)
            throw std::runtime_error("savefile: varint too long");
    }
}

void putEdgeParts(std::ostream& out, std::size_t self, const std::vector<std::size_t>& parts) {
    if (parts.size() == 1) {
        putVarint(out, (self - parts[0]) << 1);
        return;
    }
    putVarint(out, (parts.size() << 1) | 1);
    for (std::size_t part : parts)
        putVarint(out, self - part);
}

std::vector<std::size_t> getEdgeParts(std::istream& in, std::size_t self) {
    auto part = [&](std::uint64_t delta) {
        if (delta == 0 || delta > self)
            throw std::runtime_error("savefile: child index out of range");
        return static_cast<std::size_t>(self - delta);
    };
    std::vector<std::size_t> parts;
    const std::uint64_t desc = getVarint(in);
    if ((desc & 1) == 0) {
        parts.push_back(part(desc >> 1));
    } else {
        const std::uint64_t count = desc >> 1;
        for (std::uint64_t k = 0; k < count; ++k)
            parts.push_back(part(getVarint(in)));
    }
    return parts;
}

// --- 5-bit encoding alphabet ---
//
// A single minimal-node encoding uses only: digits 0-9, the two separators '|' and ',', and the
// membrane letters. That is 12 fixed symbols; the remaining 20 codes cover letters A..T, so a
// component may carry up to 20 distinct membranes (letters come in pairs => ~10 spots) before it
// no longer fits 5 bits. Every char therefore packs into 5 bits and each node's encoding is stored
// as a varint length + ceil(5*len/8) packed bytes. A 21st membrane letter (U+, i.e. a >20-membrane
// component) cannot be represented and the whole save is rejected -- these positions are far beyond
// what is analyzed today and want a different, wider scheme anyway.
namespace {

constexpr char kAlphabet[32] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '|', ',',
                                'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L',
                                'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T'};

// Char -> 5-bit code, or -1 if the char is outside the packable alphabet.
int codeOf(char ch) {
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch == '|')
        return 10;
    if (ch == ',')
        return 11;
    if (ch >= 'A' && ch <= 'T')
        return 12 + (ch - 'A');
    return -1;
}

char charOf(int code) { return kAlphabet[code & 0x1F]; }

// Special-point tokens (ALPHA and future symbols) encode as lowercase 'a'-'j' (see
// tokens.hpp::tokenChar), which the 5-bit alphabet below has no code for. Positions containing
// them are explicitly deferred to a separate save format (not yet designed/implemented) rather
// than being widened into this one -- special points are analysis-input-only and never appear in
// a real n-spot game tree, so nothing needs this today.
bool containsSpecialPoint(const std::string& s) {
    return std::any_of(s.begin(), s.end(), [](char ch) { return ch >= 'a' && ch <= 'j'; });
}

}  // namespace

// varint length, then the chars packed 5 bits each (little-endian bit order), byte-aligned per
// string (<1 byte of padding per node -- negligible vs. the size the packing saves).
void putPackedString(std::ostream& out, const std::string& s) {
    if (containsSpecialPoint(s))
        throw std::runtime_error(
            "savefile: positions containing special-point tokens (alpha, ...) use a deferred "
            "save format that is not yet implemented");
    putVarint(out, s.size());
    std::uint32_t acc = 0;
    int nbits = 0;
    for (char ch : s) {
        const int code = codeOf(ch);
        if (code < 0)
            throw std::runtime_error(
                std::string("savefile: character '") + ch +
                "' is outside the 5-bit alphabet -- this position has more than 20 membranes in "
                "one component and cannot be saved");
        acc |= static_cast<std::uint32_t>(code) << nbits;
        nbits += 5;
        while (nbits >= 8) {
            out.put(static_cast<char>(acc & 0xFF));
            acc >>= 8;
            nbits -= 8;
        }
    }
    if (nbits > 0)
        out.put(static_cast<char>(acc & 0xFF));
}

std::string getPackedString(std::istream& in) {
    const std::uint64_t len = getVarint(in);
    std::string s;
    s.reserve(static_cast<std::size_t>(len));
    std::uint32_t acc = 0;
    int nbits = 0;
    for (std::uint64_t i = 0; i < len; ++i) {
        while (nbits < 5) {
            acc |= static_cast<std::uint32_t>(getByte(in)) << nbits;
            nbits += 8;
        }
        s.push_back(charOf(static_cast<int>(acc & 0x1F)));
        acc >>= 5;
        nbits -= 5;
    }
    return s;
}

}  // namespace stalks
