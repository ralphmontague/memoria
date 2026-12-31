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

// A machine by a text that may use Deem's library, for the tests of components.

#pragma once

#include "seeds.hpp"
#include "stories.hpp"

#include <memoria/deem/library.hpp>

namespace {

// A machine by a text that may use the library.
struct Kept {
    std::unique_ptr<Machine> own = std::make_unique<Machine>();
    Machine& m = *own;
    size_t refused{};
    std::string last;
    sql::DatalogLibrary library = deem::library();

    explicit Kept(const std::string& text) { give(text); }
    Kept(sql::DatalogLibrary of, const std::string& text): library(std::move(of)) { give(text); }
    void give(const std::string& text, int weight = 1)
    {
        const auto p = sql::parse_datalog(text, "t.dl", &m.declared(), &library);
        if (!p) FAIL(text << "\n" << p.error().message());
        if (weight > 0) {
            if (auto d = m.declare(*p); !d) FAIL(d.error().message());
        }
        for (const auto& r: p->rules) {
            if (weight < 0) {
                if (auto gone = m.remove(r, p->file_of(r.loc)); !gone) FAIL(gone.error().message());
            }
            else if (auto a = m.add(r, p->file_of(r.loc)); !a) {
                refused++;
                last = a.error().message();
            }
        }
    }
    void step(int64_t time, const std::string& facts = "", const std::string& gone = "")
    {
        if (!gone.empty()) give(gone, -1);
        if (!facts.empty()) give(facts);
        if (auto r = m.step(time); !r) FAIL(r.error().message());
    }
    // `gap`: those that may be so.
    std::set<std::string> rows(const std::string& rel, bool gap = false)
    {
        const int r = m.declared().find_rel(rel);
        REQUIRE(r >= 0);
        std::set<std::string> out;
        const auto put = [&](auto row) {
            std::string s;
            for (size_t i = 0; i < row.size(); i++) {
                const auto k = m.declared().rels[size_t(r)].attrs[i].kind;
                s += (i ? " " : "") + (k == ee::Kind::symbol ? std::string(m.symbols().text(row[i])) : std::to_string(flow::int_of_word(row[i])));
            }
            out.insert(std::move(s));
        };
        if (gap) m.gap(size_t(r), put);
        else m.rows(size_t(r), put);
        return out;
    }
};

}
