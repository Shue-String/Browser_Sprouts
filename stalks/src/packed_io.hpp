#pragma once
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace stalks {

// The byte-level primitives every Stalks save format is built from (savefile.cpp's .sprout,
// winnability.cpp's win file): LEB128 unsigned varints, single bytes, and position encodings
// packed 5 bits per character. One implementation, so two formats can never pack an encoding
// differently.

void putVarint(std::ostream& out, std::uint64_t v);
void putByte(std::ostream& out, std::uint8_t b);
std::uint8_t getByte(std::istream& in);   // throws on end of stream
std::uint64_t getVarint(std::istream& in);

// A bracketless single-component encoding: varint length, then the chars packed 5 bits each. The
// alphabet is 0-9, '|', ',', A..T (32 symbols). Throws on a character outside it (a 21st membrane
// letter, or a special-point token).
void putPackedString(std::ostream& out, const std::string& s);
std::string getPackedString(std::istream& in);

// One child edge: the stream indices of the minimal nodes the child decomposes into, written as
// back-references from the citing node's own index `self` (every part is earlier in the stream).
// A parity-tagged descriptor keeps the common single-part child to one varint: an even value is
// that part's back-delta shifted left once; an odd value is (partCount << 1 | 1), followed by one
// back-delta varint per part. A sum has >= 2 parts, so the two never collide.
void putEdgeParts(std::ostream& out, std::size_t self, const std::vector<std::size_t>& parts);
// Throws if a back-delta is zero or reaches before the start of the stream.
std::vector<std::size_t> getEdgeParts(std::istream& in, std::size_t self);

}  // namespace stalks
