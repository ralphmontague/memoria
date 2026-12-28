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

#include <memoria/actors/machine_body.hpp>

#include <memoria/circuit/packed.hpp>
#include <memoria/flow/batch.hpp>

#include <algorithm>
#include <bit>

namespace memoria::actors {

using circuit::Machine;
using circuit::MachineState;
using circuit::PackReader;
using circuit::PackWriter;
using ee::Kind;
using flow::Word;

namespace {

constexpr const char* KINDS[] = {"number", "unsigned", "float", "symbol"};

void put_value(PackWriter& w, const Value& v)
{
    w.byte(uint8_t(v.index()));
    switch (v.index()) {
        case 0: w.fixed(uint64_t(std::get<0>(v))); break;
        case 1: w.fixed(std::get<1>(v)); break;
        case 2: w.fixed(std::bit_cast<uint64_t>(std::get<2>(v))); break;
        default: w.text(std::get<3>(v));
    }
}
Value value_of(PackReader& r)
{
    switch (r.byte()) {
        case 0: return int64_t(r.fixed());
        case 1: return r.fixed();
        case 2: return std::bit_cast<double>(r.fixed());
        case 3: return std::string(r.text());
        default: r.ok = false; return int64_t(0);
    }
}

// Kinds as a Value has them; none: a record's, or a kind that is no column's.
std::optional<size_t> kind_of(const ee::Attr& a)
{
    if (!a.record.empty()) {
        return std::nullopt;
    }
    switch (a.kind) {
        case Kind::number: return 0;
        case Kind::unsigned_: return 1;
        case Kind::float_: return 2;
        case Kind::symbol: return 3;
        default: return std::nullopt;
    }
}
Word word_of(const Value& v, flow::Symbols& symbols)
{
    switch (v.index()) {
        case 0: return flow::word_of_int(std::get<0>(v));
        case 1: return std::get<1>(v);
        case 2: return flow::word_of_real(std::get<2>(v));
        default: return symbols.intern(std::get<3>(v));
    }
}
Value value_of(Word w, size_t kind, const flow::Symbols& symbols)
{
    switch (kind) {
        case 0: return flow::int_of_word(w);
        case 1: return uint64_t(w);
        case 2: return flow::real_of_word(w);
        default: return std::string(symbols.text(w));
    }
}

}

Bytes message(std::string_view event, std::span<const ValueRow> rows)
{
    PackWriter w;
    w.text(event);
    w.number(rows.size());
    for (const ValueRow& row: rows) {
        w.number(row.size());
        for (const Value& v: row) {
            put_value(w, v);
        }
    }
    return std::move(w.out);
}

Expected<Rows> read_message(std::span<const uint8_t> bytes)
{
    PackReader r(bytes);
    Rows m;
    m.event = r.text();
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        auto& row = m.rows.emplace_back();
        for (size_t c = r.count(); c > 0 && r.ok; c--) {
            row.push_back(value_of(r));
        }
    }
    if (!r.ok || r.more()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the message is not one of an event with rows");
    }
    return m;
}

Expected<std::shared_ptr<const MachineKind>> MachineKind::make(std::shared_ptr<const circuit::MachineType> type, Settings settings)
{
    const ee::Program& p = type->machine().declared();
    for (const auto& [action, event]: settings.sends) {
        const int i = p.find_rel(action);
        if (i < 0 || p.rels[size_t(i)].is != ee::RelKind::action) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` is to send `{}`, and the program has no action of this name", action, event);
        }
        const auto& attrs = p.rels[size_t(i)].attrs;
        if (attrs.empty() || kind_of(attrs[0]) != 0) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` is to send `{}`, and its first attribute is not a number, that of an actor", action, event);
        }
    }
    std::shared_ptr<MachineKind> k(new MachineKind());
    k->type_ = std::move(type);
    k->settings_ = std::move(settings);
    return k;
}

namespace {

class MachineBody final: public Body {
public:
    MachineBody(std::shared_ptr<const MachineKind> kind, uint64_t self):
        kind_(std::move(kind)), self_(self), machine_(kind_->type()), state_(kind_->settings().state) {}

    Machine& machine() noexcept { return machine_; }

    Expected<bool> open(circuit::Shelf& shelf) override
    {
        LOGOS_TRY(const bool there, state_.open(shelf, machine_));
        if (kind_->settings().limits) {
            machine_.set_limits(kind_->settings().limits);
        }
        const auto& p = machine_.declared();
        if (const int i = p.find_rel("self"); !there && i >= 0) {
            const ee::RelDecl& d = p.rels[size_t(i)];
            if (d.is != ee::RelKind::plain || d.attrs.size() != 1 || kind_of(d.attrs[0]) != 0) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "`self` is the actor's own number, a relation with one attribute, a number");
            }
            const Word row[] = {flow::word_of_int(int64_t(self_))};
            LOGOS_TRY_VOID(machine_.change(size_t(i), row, 1));
        }
        return there;
    }

    Expected<void> take(const Entry& entry, std::vector<Message>& out) override
    {
        if (!entry.tick) {
            LOGOS_TRY(const Rows m, read_message(entry.bytes));
            LOGOS_TRY_VOID(give(m));
        }
        const size_t most = kind_->settings().steps;
        for (size_t n = 0;; n++) {
            if (n == most) {
                return make_error(ErrorCode::REFUSED, "after {} steps the actor has not come to rest", most);
            }
            LOGOS_TRY_VOID(machine_.step(entry.time));
            LOGOS_TRY_VOID(sent(out));
            if (!machine_.waiting()) {
                return {};
            }
        }
    }

    std::optional<int64_t> wake() const override { return machine_.wake(); }
    Expected<void> write(circuit::Shelf& shelf) override { return state_.write(shelf, machine_); }
    void done(bool committed) noexcept override { state_.done(machine_, committed); }

private:
    Expected<void> give(const Rows& m)
    {
        const auto& p = machine_.declared();
        const int i = p.find_rel(m.event);
        if (i < 0 || p.rels[size_t(i)].is != ee::RelKind::event) {
            return make_error(ErrorCode::NOT_FOUND, "the actor has no event `{}`", m.event);
        }
        const auto& attrs = p.rels[size_t(i)].attrs;
        std::vector<Word> row;
        for (const ValueRow& values: m.rows) {
            if (values.size() != attrs.size()) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` has {} attributes, and the message {}", m.event, attrs.size(), values.size());
            }
            row.clear();
            for (size_t c = 0; c < attrs.size(); c++) {
                if (kind_of(attrs[c]) != values[c].index()) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` of `{}` is a {}, and the message has a {}", attrs[c].name, m.event, attrs[c].type_name,
                                      KINDS[values[c].index()]);
                }
                row.push_back(word_of(values[c], machine_.symbols()));
            }
            LOGOS_TRY_VOID(machine_.change(size_t(i), row, 1));
        }
        return {};
    }

    // What the last step hands out: a message for each action, and of one that sends for each receiver, its rows in an order that the
    // machine's memory has no part in.
    Expected<void> sent(std::vector<Message>& out)
    {
        const auto& p = machine_.declared();
        std::map<std::pair<size_t, uint64_t>, std::vector<ValueRow>> all;
        Expected<void> st{};
        machine_.actions([&](size_t relation, std::span<const Word> row) {
            const ee::RelDecl& d = p.rels[relation];
            const bool sends = kind_->settings().sends.contains(d.name);
            ValueRow values;
            for (size_t c = sends; c < row.size(); c++) {
                const auto kind = kind_of(d.attrs[c]);
                if (!kind) {
                    st = make_error(ErrorCode::UNSUPPORTED, "`{}` of the action `{}` is a record, and messages have none yet", d.attrs[c].name, d.name);
                    return;
                }
                values.push_back(value_of(row[c], *kind, machine_.symbols()));
            }
            all[{relation, sends ? uint64_t(flow::int_of_word(row[0])) : OUTSIDE}].push_back(std::move(values));
        });
        LOGOS_TRY_VOID(std::move(st));
        for (auto& [of, rows]: all) {
            std::ranges::sort(rows);
            const auto& name = p.rels[of.first].name;
            const auto event = kind_->settings().sends.find(name);
            const bool sends = event != kind_->settings().sends.end();
            if (sends && of.second == OUTSIDE) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` sends to the actor 0, which is none", name);
            }
            out.push_back({of.second, message(sends ? event->second : name, rows)});
        }
        return {};
    }

    std::shared_ptr<const MachineKind> kind_;
    uint64_t self_;
    Machine machine_;
    MachineState state_;
};

}

Expected<std::unique_ptr<Body>> MachineKind::body(std::shared_ptr<const MachineKind> of, uint64_t actor)
{
    return std::unique_ptr<Body>(std::make_unique<MachineBody>(std::move(of), actor));
}

Machine* machine_of(Body& body) noexcept
{
    auto* const m = dynamic_cast<MachineBody*>(&body);
    return m ? &m->machine() : nullptr;
}

}
