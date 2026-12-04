#include "boundary.hpp"

#include <algorithm>

namespace stalks {

std::vector<std::pair<int, int>> jointPairs(const Bnd& b) {
    std::vector<std::pair<int, int>> pairs;
    std::vector<int> stack;
    for (int i = 0; i < static_cast<int>(b.size()); ++i) {
        if (b[i] == JOINTSTART) {
            stack.push_back(static_cast<int>(pairs.size()));
            pairs.push_back({i, -1});
        } else if (b[i] == JOINTEND) {
            if (stack.empty())
                throw EncodingError("unmatched joint-end (8) in boundary");
            pairs[stack.back()].second = i;
            stack.pop_back();
        }
    }
    if (!stack.empty())
        throw EncodingError("unmatched joint-start (7) in boundary");
    return pairs;
}

void validateJoints(const Bnd& b) {
    const auto pairs = jointPairs(b);
    const int n = static_cast<int>(b.size());
    for (const auto& [open, close] : pairs) {
        const bool adjacentForward = (close == open + 1);
        const bool adjacentWrapped = (open == 0 && close == n - 1);
        if (adjacentForward || adjacentWrapped)
            throw EncodingError(
                "joint with nothing between its two visits; encode it as a scab (2)");
    }
}

namespace {

// Joint pair id per position (-1 for non-joint tokens), plus the pair count.
struct JointIds {
    std::vector<int> at;
    std::size_t pairs = 0;
};

JointIds jointIds(const Bnd& b) {
    JointIds ids;
    ids.at.assign(b.size(), -1);
    const auto pairs = jointPairs(b);
    ids.pairs = pairs.size();
    for (int k = 0; k < static_cast<int>(pairs.size()); ++k) {
        ids.at[static_cast<std::size_t>(pairs[static_cast<std::size_t>(k)].first)] = k;
        ids.at[static_cast<std::size_t>(pairs[static_cast<std::size_t>(k)].second)] = k;
    }
    return ids;
}

// The closed walk read from `start` in direction `step` (+1 forward, -1 reversed), joints
// re-emitted in first-seen Dyck form. `seen` is scratch space sized to the pair count.
Bnd emitFrom(const Bnd& b, const JointIds& ids, std::vector<char>& seen, int start, int step) {
    const int n = static_cast<int>(b.size());
    Bnd out;
    out.reserve(b.size());
    std::fill(seen.begin(), seen.end(), char(0));
    int at = start;
    for (int i = 0; i < n; ++i) {
        const int id = ids.at[static_cast<std::size_t>(at)];
        if (id < 0) {
            out.push_back(b[static_cast<std::size_t>(at)]);
        } else if (!seen[static_cast<std::size_t>(id)]) {
            seen[static_cast<std::size_t>(id)] = 1;
            out.push_back(JOINTSTART);
        } else {
            out.push_back(JOINTEND);
        }
        at += step;
        if (at == n)
            at = 0;
        else if (at < 0)
            at = n - 1;
    }
    return out;
}

} // namespace

Bnd rotated(const Bnd& b, int shift) {
    if (b.size() < 2)
        return b;
    const int n = static_cast<int>(b.size());
    shift = ((shift % n) + n) % n;
    const JointIds ids = jointIds(b);
    std::vector<char> seen(ids.pairs);
    return emitFrom(b, ids, seen, shift, +1);
}

Bnd mirrored(const Bnd& b) {
    if (b.empty())
        return b;
    const JointIds ids = jointIds(b);
    std::vector<char> seen(ids.pairs);
    return emitFrom(b, ids, seen, static_cast<int>(b.size()) - 1, -1);
}

CanonRotation canonicalRotationShifts(const Bnd& b) {
    CanonRotation out;
    if (b.size() < 2) {
        out.canon = b;
        out.shifts = {0};
        return out;
    }
    const JointIds ids = jointIds(b);
    std::vector<char> seen(ids.pairs);
    for (int s = 0; s < static_cast<int>(b.size()); ++s) {
        Bnd r = emitFrom(b, ids, seen, s, +1);
        if (s == 0 || r < out.canon) {
            out.canon = std::move(r);
            out.shifts.assign(1, s);
        } else if (r == out.canon) {
            out.shifts.push_back(s);
        }
    }
    return out;
}

Bnd canonicalRotation(const Bnd& b, int* outShift) {
    CanonRotation cr = canonicalRotationShifts(b);
    if (outShift)
        *outShift = cr.shifts.front();
    return std::move(cr.canon);
}

std::vector<int> canonicalShifts(const Bnd& b) { return canonicalRotationShifts(b).shifts; }

std::vector<int> bodyParts(const Bnd& b) {
    std::vector<int> ids(b.size());
    std::vector<int> stack{0};
    int next = 1;
    for (size_t i = 0; i < b.size(); ++i) {
        if (b[i] == JOINTSTART) {
            stack.push_back(next++);
            ids[i] = stack.back();
        } else if (b[i] == JOINTEND) {
            if (stack.size() <= 1)
                throw EncodingError("unbalanced joints in bodyParts");
            ids[i] = stack.back();
            stack.pop_back();
        } else {
            ids[i] = stack.back();
        }
    }
    if (stack.size() != 1)
        throw EncodingError("unbalanced joints in bodyParts");
    return ids;
}

int lives2(const Bnd& b) {
    int total = 0;
    for (Token t : b)
        total += lives2(t);
    return total;
}

int leftSideLives2(const Bnd& b) {
    int total = 0;
    for (Token t : b)
        total += leftSideLives2(t);
    return total;
}

} // namespace stalks
