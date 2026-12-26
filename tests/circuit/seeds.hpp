// The seeds of the random tests: 1 to n, or others by MEMORIA_TEST_SEEDS="from" or "from times", which runs `times` as many
// from `from` on: MEMORIA_TEST_SEEDS="50000 10" ctest -L circuit.

#pragma once

#include <cstdint>
#include <cstdlib>
#include <ranges>
#include <sstream>

inline auto seeds(uint64_t n)
{
    uint64_t from = 1, times = 1;
    if (const char* s = std::getenv("MEMORIA_TEST_SEEDS")) {
        std::istringstream(s) >> from >> times;
    }
    return std::views::iota(from, from + n * times);
}
