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

#include "turn_log.hpp"

namespace memoria::actors::turn_log {

using circuit::PackReader;
using circuit::PackWriter;

namespace {

constexpr size_t HEAD = 1 + 6 * sizeof(uint64_t);

void put(PackWriter& w, const std::vector<Step>& steps)
{
    w.number(steps.size());
    for (const Step& s: steps) {
        w.number(s.actor);
        w.number(s.number);
        w.text(s.why);
    }
}

void get(PackReader& r, std::vector<Step>& steps)
{
    for (size_t n = r.count(); n && r.ok; n--) {
        Step& s = steps.emplace_back();
        s.actor = r.number();
        s.number = r.number();
        s.why = r.text();
    }
}

}

void Calls::clear() { w_.out.assign(HEAD, 0); }
size_t Calls::bytes() const noexcept { return w_.out.size() - HEAD; }

void Calls::add(const Call& c)
{
    w_.byte(uint8_t(c.is));
    w_.number(c.actor);
    w_.number(c.number);
    w_.text(c.text);
    w_.text({reinterpret_cast<const char*>(c.bytes.data()), c.bytes.size()});
}

std::span<const uint8_t> Calls::with(const Head& h)
{
    PackWriter head;
    head.byte(VERSION);
    for (const uint64_t v: {uint64_t(h.now), h.turn, h.follow, h.refused_kept, h.shards, h.before}) {
        head.fixed(v);
    }
    std::ranges::copy(head.out, w_.out.begin());
    return w_.out;
}

Expected<Turn> Turn::of(std::span<const uint8_t> bytes)
{
    if (bytes.size() < HEAD) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} bytes are no turn", bytes.size());
    }
    PackReader r(bytes);
    if (const uint8_t version = r.byte(); version != VERSION && version != VERSION_BEFORE) {
        return make_error(ErrorCode::UNSUPPORTED, "a turn was written by a program whose turns are of version {}, and this one has {}: it is to be opened by that one, and closed",
                          version, VERSION);
    }
    Head h;
    h.now = int64_t(r.fixed());
    h.turn = r.fixed();
    h.follow = r.fixed();
    h.refused_kept = r.fixed();
    h.shards = r.fixed();
    h.before = r.fixed();
    Turn t(r);
    t.head = h;
    return t;
}

bool Turn::next(Call& c)
{
    if (!r_.ok || !r_.left()) {
        return false;
    }
    c.is = Is(r_.byte());
    c.actor = r_.number();
    c.number = r_.number();
    c.text = r_.text();
    const std::string_view bytes = r_.text();
    c.bytes = {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()};
    r_.ok = r_.ok && c.is >= Is::OPENED && c.is <= Is::CALLER_GONE;
    return r_.ok;
}

Bytes Outcome::bytes() const
{
    PackWriter w;
    put(w, refused);
    put(w, stopped);
    return std::move(w.out);
}

Expected<Outcome> Outcome::of(std::span<const uint8_t> bytes)
{
    PackReader r(bytes);
    Outcome o;
    get(r, o.refused);
    get(r, o.stopped);
    if (!r.ok || r.left()) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} bytes are not what came of a turn", bytes.size());
    }
    return o;
}

}
