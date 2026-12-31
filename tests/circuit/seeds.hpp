// The seeds of the random tests: 1 to n, or others by MEMORIA_TEST_SEEDS="from" or "from times", which runs `times` as many
// from `from` on: MEMORIA_TEST_SEEDS="50000 10" ctest -L circuit. MEMORIA_TEST_SEED=17 is that one alone.

#pragma once

#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <sstream>
#include <vector>

// `also`: seeds that have found something once.
inline std::vector<uint64_t> seeds(uint64_t n, std::initializer_list<uint64_t> also = {})
{
    if (const char* s = std::getenv("MEMORIA_TEST_SEED")) {
        return {std::strtoull(s, nullptr, 10)};
    }
    uint64_t from = 1, times = 1;
    std::vector<uint64_t> all;
    if (const char* s = std::getenv("MEMORIA_TEST_SEEDS")) {
        std::istringstream(s) >> from >> times;
    }
    else {
        all = also;
    }
    for (uint64_t i = 0; i < n * times; i++) {
        all.push_back(from + i);
    }
    return all;
}
