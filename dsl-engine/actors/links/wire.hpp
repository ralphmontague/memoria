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


// What goes between two servers (docs/shard-copies-design.md, "SC-b in detail"): messages of groups, packed as many as wait, in one field.

#pragma once

#include <memoria/circuit/packed.hpp>
#include <memoria/hrpc/hrpc.hpp>
#include <memoria/replication/log.hpp>

#include <logos/idl/runtime.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace memoria::actors::wire {

using Bytes = std::vector<uint8_t>;
using circuit::PackReader;
using circuit::PackWriter;
using replication::Entries;

inline hrpc::Message message(std::span<const uint8_t> bytes)
{
    auto m = hrpc::Message::empty();
    const auto doc = m.doc();
    // As Wire<std::span<const uint8_t>>::make(), which copies byte by byte.
    logos::writ::AnyVal data;
    data.set_ref(hrpc::detail::writ_must(logos::writ::ArrayU8::create_from(doc.arena(), bytes.data(), bytes.size()), "make a message"));
    m.put(hrpc::Message::DATA, data);
    return m;
}
// As long as the message is there.
inline std::span<const uint8_t> bytes_of(const hrpc::Message& m)
{
    const auto data = m.data();
    return data ? logos::idl::Wire<std::span<const uint8_t>>::read(data->tagged(), data->holder()) : std::span<const uint8_t>();
}

// The first byte of each message of the channel but the hello: it has a batch, or a part of one that is too large for a message of HRPC, or the last part.
// Batches go between the parts.
constexpr uint8_t WHOLE = 0, PART = 1, END = 2;

// Who begins a connection, and to whom.
struct Hello {
    uint64_t version{};
    std::string group;
    uint64_t from{}, to{}, shards{};
    std::string build;
    std::string host;           // where `from` is to be called
    uint64_t port{};

    Bytes bytes() const
    {
        PackWriter w;
        w.number(version);
        w.text(group);
        for (const uint64_t n: {from, to, shards}) w.number(n);
        w.text(build);
        w.text(host);
        w.number(port);
        return std::move(w.out);
    }
    // Of another version only that is known.
    static std::optional<Hello> of(std::span<const uint8_t> bytes, uint64_t mine)
    {
        PackReader r(bytes);
        Hello h;
        h.version = r.number();
        if (r.ok && h.version != mine) return h;
        h.group = r.text();
        h.from = r.number();
        h.to = r.number();
        h.shards = r.number();
        h.build = r.text();
        h.host = r.text();
        h.port = r.number();
        return r.ok && !r.more() ? std::optional(std::move(h)) : std::nullopt;
    }
};

// About what pack() makes of it.
inline size_t size_of(const replication::Message& m)
{
    size_t n = 64 + 20 * m.terms.size() + 64 * m.members.size();
    if (m.data) {
        for (const auto& e: static_cast<const Entries*>(m.data.get())->list) n += e.bytes.size() + 12;
    }
    return n;
}

// Where a message has its kind: it is a note, and its bytes follow.
constexpr uint8_t NOTE = 0xff;
inline void pack_note(PackWriter& w, uint64_t shard, std::span<const uint8_t> note)
{
    w.number(shard);
    w.byte(NOTE);
    w.text({reinterpret_cast<const char*>(note.data()), note.size()});
}

// Without who it is from and to: the connection says that.
inline void pack(PackWriter& w, uint64_t shard, const replication::Message& m)
{
    w.number(shard);
    w.byte(uint8_t(m.kind));
    w.byte(uint8_t(m.yes | m.whole << 1 | bool(m.data) << 2));
    for (const uint64_t n: {m.term, m.index, m.index_term, m.count, m.confirmed, m.last, m.round, m.opening}) w.number(n);
    w.number(m.terms.size());
    for (const auto& t: m.terms) {
        w.number(t.index);
        w.number(t.term);
    }
    w.number(m.members.size());
    for (const auto& at: m.members) {
        w.number(at.index);
        for (const auto* const l: {&at.members.voters, &at.members.learners}) {
            w.number(l->size());
            for (const uint64_t id: *l) w.number(id);
        }
    }
    if (m.data) {
        const auto& all = *static_cast<const Entries*>(m.data.get());
        w.number(all.list.size());
        for (const auto& e: all.list) {
            w.byte(e.kind);
            w.byte(e.flags);
            w.number(e.txn);
            w.text({reinterpret_cast<const char*>(e.bytes.data()), e.bytes.size()});
        }
    }
}

// All that are in a batch, one after another. False: it is damaged, and what was before that was given.
template <typename Fn, typename Tell>
bool unpack(std::span<const uint8_t> batch, Fn&& give, Tell&& tell)
{
    using Kind = replication::Message::Kind;
    PackReader r(batch);
    while (r.more()) {
        replication::Message m;
        const uint64_t shard = r.number();
        const uint8_t kind = r.byte();
        if (kind == NOTE) {
            const std::string_view note = r.text();
            if (!r.ok) return false;
            tell(shard, Bytes(note.begin(), note.end()));
            continue;
        }
        const uint8_t flags = r.byte();
        if (kind > uint8_t(Kind::PIECE_ANSWER) || flags > 7) return false;
        m.kind = Kind(kind);
        m.yes = flags & 1;
        m.whole = flags & 2;
        for (uint64_t* const n: {&m.term, &m.index, &m.index_term, &m.count, &m.confirmed, &m.last, &m.round, &m.opening}) *n = r.number();
        for (size_t n = r.count(); n && r.ok; n--) {
            const uint64_t index = r.number();
            m.terms.push_back({index, r.number()});
        }
        for (size_t n = r.count(); n && r.ok; n--) {
            replication::MembersAt at;
            at.index = r.number();
            for (auto* const l: {&at.members.voters, &at.members.learners}) {
                for (size_t k = r.count(); k && r.ok; k--) l->push_back(r.number());
            }
            m.members.push_back(std::move(at));
        }
        if (flags & 4) {
            auto all = std::make_shared<Entries>();
            std::vector<std::pair<size_t, size_t>> at;
            for (size_t n = r.count(); n && r.ok; n--) {
                Entries::One e;
                e.kind = r.byte();
                e.flags = r.byte();
                e.txn = r.number();
                const std::string_view text = r.text();
                at.emplace_back(all->owned.size(), text.size());
                all->owned.insert(all->owned.end(), text.begin(), text.end());
                all->list.push_back(e);
            }
            for (size_t i = 0; i < at.size(); i++) all->list[i].bytes = std::span(all->owned).subspan(at[i].first, at[i].second);
            // The core counts on it.
            if (m.kind == Kind::ENTRIES && all->list.size() != m.count) return false;
            m.data = std::move(all);
        }
        else if (m.kind == Kind::ENTRIES && m.count) return false;
        if (!r.ok) return false;
        give(shard, std::move(m));
    }
    return r.ok;
}

}
