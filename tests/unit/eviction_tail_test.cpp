// SWMREvictionTail (docs/oltp-eviction-queue-design.md): the part of the
// eviction queue in a snapshot's superblock, against a list of groups; its
// room; the damage problem() finds (L5).

#include <memoria/store/swmr/common/eviction_tail.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

constexpr size_t CAPACITY = SWMREvictionTail::CAPACITY;

struct ModelGroup {
    uint64_t sequence, after;
    bool young;
    std::vector<uint64_t> blocks;
    bool operator==(const ModelGroup&) const = default;
};

std::vector<ModelGroup> groups_of(const SWMREvictionTail& tail)
{
    std::vector<ModelGroup> groups;
    tail.for_each([&](const SWMREvictionTail::Group& g) {
        groups.push_back({g.sequence, g.after, g.young, {g.blocks.begin(), g.blocks.end()}});
    });
    return groups;
}

size_t words_of(const std::vector<ModelGroup>& groups)
{
    size_t words = 0;
    for (auto& g: groups) {
        words += g.blocks.size() + (g.young ? 2 : 1);
    }
    return words;
}

// A block at a random position, of level 0 to 8.
uint64_t entry(std::mt19937_64& rng) {
    return (rng() << 24) | (1 << 4) | (rng() % 9);
}

SWMREvictionTail empty_tail()
{
    SWMREvictionTail tail;
    tail.reset();
    return tail;
}

}

TEST_CASE("eviction tail: against a list of groups", "[store][eviction-tail]")
{
    for (uint64_t seed = 1; seed <= 20; seed++)
    {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        SWMREvictionTail tail = empty_tail();
        std::vector<ModelGroup> model;
        size_t full = 0;

        for (uint64_t seq = 2; seq < 3000; seq++)
        {
            ModelGroup old{seq, 0, false, {}};
            // The word after a young marker may look like a marker.
            ModelGroup young{seq, rng() % seq, true, {}};
            for (uint64_t c = rng() % 20; c > 0; c--) old.blocks.push_back(entry(rng));
            for (uint64_t c = rng() % 20; c > 0; c--) young.blocks.push_back(entry(rng));

            const size_t words = SWMREvictionTail::words_for(old.blocks.size(), young.blocks.size());
            const bool fits = words_of(model) + words <= CAPACITY;
            REQUIRE(tail.fits(old.blocks.size(), young.blocks.size()) == fits);
            if (fits) {
                tail.append(seq, old.blocks);
                tail.append_young(seq, young.after, young.blocks);
                if (!old.blocks.empty()) model.push_back(old);
                if (!young.blocks.empty()) model.push_back(young);
            }
            else {
                full++;
                // Any groups go, in any order.
                const uint64_t salt = rng();
                auto gone = [&](uint64_t sequence, bool is_young) { return ((sequence * 31 + is_young) ^ salt) % 3 != 0; };
                tail.remove_if([&](const SWMREvictionTail::Group& g) { return gone(g.sequence, g.young); });
                std::erase_if(model, [&](const ModelGroup& g) { return gone(g.sequence, g.young); });
            }

            REQUIRE(groups_of(tail) == model);
            REQUIRE(tail.words() == words_of(model));
            uint64_t blocks = 0;
            for (auto& g: model) blocks += g.blocks.size();
            REQUIRE(tail.blocks() == blocks);
            REQUIRE(tail.problem(seq).empty());
        }
        CHECK(full > 100);
    }
}

TEST_CASE("eviction tail: no room", "[store][eviction-tail]")
{
    SWMREvictionTail tail = empty_tail();
    std::vector<uint64_t> blocks(CAPACITY, 0x1000010);
    CHECK_FALSE(tail.fits(CAPACITY, 0));
    CHECK_THROWS(tail.append(1, blocks));
    blocks.pop_back();
    CHECK(tail.fits(CAPACITY - 1, 0));
    CHECK_FALSE(tail.fits(0, CAPACITY - 1));
    tail.append(1, blocks);
    CHECK(tail.words() == CAPACITY);
    CHECK_FALSE(tail.fits(1, 0));
    CHECK(tail.fits(0, 0));
    tail.append(2, std::vector<uint64_t>{});    // nothing
    CHECK(groups_of(tail).size() == 1);
}

TEST_CASE("eviction tail: damage (L5)", "[store][eviction-tail]")
{
    SWMREvictionTail tail = empty_tail();
    CHECK(tail.problem(0).empty());
    const std::vector<uint64_t> blocks{0x1000010, 0x2000010};
    tail.append(5, blocks);
    tail.append_young(7, 6, blocks);
    // Two old batches of 60 and 40 blocks, one young of 5.
    auto& old = tail.section(false);
    old.add_batch(3, 0, 60);
    old.add_batch(4, 0, 40);
    old.l0 += 110;
    auto& young = tail.section(true);
    young.add_batch(6, 2, 5);
    young.l0 += 5;
    CHECK(tail.stored() == 105);
    CHECK(tail.stored_l0() == 115);
    CHECK(tail.section_start(true) == 0);
    CHECK(tail.section_start(false) == 8);
    CHECK(tail.stored_words() == 8 + 63 + 43);
    CHECK(old.front_sequence == 3);
    REQUIRE(tail.problem(7).empty());

    // The fields in their order: the words, the entries, the young section
    // (words, entries, l0, its first batch: sequence, after, entries), the
    // old one, the tail's words.
    auto damaged = [&](size_t word, uint64_t value) {
        SWMREvictionTail copy = tail;
        std::memcpy(reinterpret_cast<uint8_t*>(&copy) + word * 8, &value, sizeof(value));
        return copy.problem(7);
    };
    constexpr size_t YOUNG = 2, OLD = 8, WORDS = 14;

    CHECK(damaged(0, CAPACITY + 1).find("words of") != std::string::npos);
    CHECK(damaged(0, ~uint64_t{0}).find("words of") != std::string::npos);
    CHECK_FALSE(damaged(0, 6).empty());                 // cut in the young group
    CHECK_FALSE(damaged(0, 4).empty());                 // after its marker
    CHECK(damaged(1, 5).find("its count is 5") != std::string::npos);

    for (size_t s: {YOUNG, OLD}) {
        CHECK_FALSE(damaged(s, 0).empty());
        CHECK_FALSE(damaged(s, ~uint64_t{0}).empty());
        CHECK_FALSE(damaged(s + 1, 0).empty());
        CHECK_FALSE(damaged(s + 1, 4).empty());         // fewer than its first batch has
        CHECK_FALSE(damaged(s + 2, 4).empty());
        CHECK_FALSE(damaged(s + 3, 8).empty());         // of a later commit
        CHECK_FALSE(damaged(s + 4, 6).empty());         // after the young's commit; an old one has none
        CHECK_FALSE(damaged(s + 5, 0).empty());
        CHECK_FALSE(damaged(s + 5, SWMREvictionTail::BATCH + 1).empty());
    }

    CHECK(damaged(WORDS, 0x1000010).find("not a marker") != std::string::npos);
    CHECK(damaged(WORDS, SWMREvictionTail::marker(8, SWMREvictionTail::OLD)).find("in snapshot 7") != std::string::npos);
    CHECK(damaged(WORDS + 1, SWMREvictionTail::marker(5, SWMREvictionTail::OLD)).find("no entries") != std::string::npos);
    CHECK(damaged(WORDS + 4, 7).find("no consistency point before it") != std::string::npos);

    // The first batch goes, then the last.
    old.remove_front(65);
    old.set_front(4, 0, 40);
    CHECK(tail.problem(7).empty());
    old.remove_front(45);
    CHECK(tail.problem(7).empty());
    CHECK(tail.stored_words() == 8);
}
