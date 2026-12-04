#pragma once
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace stalks {

// Repair a preferred order into a dependency order. `sorted` is a permutation of 0..n-1 (the order
// the caller would like); `deps(item)` lists the items that must come before `item`. The result
// puts every item after all of its dependencies and otherwise follows `sorted` -- an order that
// is already valid comes back unchanged. Used by the save-file writers, where every stored edge
// must be a back-reference to an already-written node. Throws on a dependency cycle.
template <class Deps>
std::vector<std::size_t> dependencyOrder(const std::vector<std::size_t>& sorted, Deps&& deps) {
    enum : char { Unvisited, Open, Done };
    std::vector<char> state(sorted.size(), Unvisited);
    std::vector<std::size_t> order;
    order.reserve(sorted.size());
    struct Frame {
        std::size_t item;
        std::vector<std::size_t> deps;
        std::size_t next = 0;
    };
    std::vector<Frame> stack;  // explicit, so a long dependency chain cannot overflow the call stack
    for (std::size_t start : sorted) {
        if (state[start] != Unvisited)
            continue;
        state[start] = Open;
        stack.push_back({start, deps(start)});
        while (!stack.empty()) {
            Frame& top = stack.back();
            if (top.next == top.deps.size()) {
                state[top.item] = Done;
                order.push_back(top.item);
                stack.pop_back();
                continue;
            }
            const std::size_t dep = top.deps[top.next++];
            if (state[dep] == Done)
                continue;
            if (state[dep] == Open)
                throw std::runtime_error("save: dependency cycle among nodes");
            state[dep] = Open;
            stack.push_back({dep, deps(dep)});
        }
    }
    return order;
}

}  // namespace stalks
