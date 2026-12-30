// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.


#pragma once

// What shards on different servers say to each other (docs/shard-copies-design.md, "SC-c in detail"). A note is one or more of these, one after another.

#include <memoria/actors/shards.hpp>
#include <memoria/circuit/packed.hpp>

#include <utility>

namespace memoria::actors::notes {

using circuit::PackReader;
using circuit::PackWriter;

enum class Say: uint8_t {
    NUMBER = 1,         // id: a number is wanted, for a caller
    NUMBERED,           // id, caller
    CALL,               // caller, number, has, body
    QUESTION,           // caller, the last call before it or 0, id, body
    ANSWER,             // caller, number, answer
    ANSWERED,           // id, answer
    FORGOTTEN,          // caller
    LINK,               // from, number, actor, before, type, bytes
    TAKEN,              // by, numbers
    SERVERS,            // id, servers: these are to have the shard
    SERVERS_ARE         // id, whether that is over, answer; not over: what it waits for
};

// What a call's or a question's body begins with.
enum class What: uint8_t {
    NOTHING = 1,        // a call that nobody waits for any more
    MAKE, MAKE_AS, RESERVE, SEND, GIVE, FOLLOW, LOSE,
    ASK, TYPES, ROOM, TOOK
};

inline void put(PackWriter& w, std::span<const uint8_t> bytes) { w.text({reinterpret_cast<const char*>(bytes.data()), bytes.size()}); }
inline Bytes bytes(PackReader& r)
{
    const std::string_view b = r.text();
    return {b.begin(), b.end()};
}
inline Bytes number(uint64_t n)
{
    PackWriter w;
    w.number(n);
    return std::move(w.out);
}

// Nothing for "done", so that the shard has nothing to keep.
inline Bytes answer_of(const Expected<Bytes>& a)
{
    if (a && a->empty()) {
        return {};
    }
    PackWriter w;
    w.byte(!a);
    if (a) {
        w.out.insert(w.out.end(), a->begin(), a->end());
    }
    else {
        w.fixed(uint64_t(error_code(a.error())));
        w.text(a.error().message());
    }
    return std::move(w.out);
}
inline Expected<Bytes> read_answer(std::span<const uint8_t> bytes)
{
    if (bytes.empty()) {
        return Bytes();
    }
    PackReader r(bytes);
    if (!r.byte()) {
        return Bytes(bytes.begin() + 1, bytes.end());
    }
    const auto code = ErrorCode(r.fixed());
    const std::string_view text = r.text();
    return r.ok ? make_error(code, "{}", text) : make_error(ErrorCode::CORRUPT_DATA, "an answer that cannot be read");
}

inline Bytes types(const Shards::Types& t)
{
    PackWriter w;
    w.number(t.actors.size());
    for (const auto& [type, n]: t.actors) {
        w.text(type);
        w.number(n);
    }
    w.number(t.told.size());
    for (const auto& [kind, type]: t.told) {
        w.text(kind);
        w.text(type);
    }
    return std::move(w.out);
}
inline Expected<Shards::Types> read_types(std::span<const uint8_t> bytes)
{
    PackReader r(bytes);
    Shards::Types t;
    for (size_t n = r.count(); n && r.ok; n--) {
        const std::string type(r.text());
        t.actors[type] = r.number();
    }
    for (size_t n = r.count(); n && r.ok; n--) {
        const std::string kind(r.text());
        t.told[kind] = r.text();
    }
    return r.ok ? Expected<Shards::Types>(std::move(t)) : make_error(ErrorCode::CORRUPT_DATA, "the types of a shard's actors cannot be read");
}

}
