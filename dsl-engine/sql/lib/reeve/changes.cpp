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


#include "changes.hpp"

#include "trace.hpp"

#include <algorithm>
#include <unordered_map>

namespace memoria::sql::reeve {

namespace {

std::string row_json(const Table& t, const Row& row)
{
    auto shape = std::make_shared<Shape>();
    auto* d = new DocO;
    const Val doc = Val::of(VT::doc, d);
    for (size_t i = 0; i < t.cols.size() && i < row.size(); i++) {
        shape->names.push_back(t.cols[i].name);
        auto v = from_sql(row[i], t.cols[i].type);
        d->v.push_back(v ? std::move(*v) : Val::of_text("<" + type_name(t.cols[i].type) + ">"));
    }
    d->shape = std::move(shape);
    return brief(doc, 2000);
}

}

void Changes::changed(const Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now)
{
    const char kind = !old ? 'i' : !row ? 'd' : 'u';
    if (events_.size() >= MostRead) {
        if (!shut_ && events_.back().many && events_.back().table == t.oid && events_.back().kind == kind) {
            events_.back().many++;
            return;
        }
        events_.push_back({t.oid, kind, 1, 0, 0, {}, {}});
    }
    else events_.push_back({t.oid, kind, 0, rid, now, old ? row_json(t, *old) : std::string(), row ? row_json(t, *row) : std::string()});
    shut_ = false;
    if (!names_.contains(t.oid)) names_.emplace(t.oid, st.catalog().schema_name(t.schema) + "." + t.name);
}

size_t Changes::mark() const noexcept
{
    shut_ = true;
    return events_.size();
}
void Changes::back(size_t mark) noexcept
{
    if (mark < events_.size()) events_.resize(mark);
    shut_ = true;
}
void Changes::finish(bool committed) noexcept
{
    if (committed) settled_ = events_.size();
    else events_.resize(settled_);
    shut_ = true;
}

std::string Changes::json() const
{
    // A row by its table and its RID now, from what it was at first to what it is in the end.
    struct Net {
        std::string was, now;
        bool gone{};                  // it came and went
    };
    struct Of {
        std::vector<Net> rows;
        std::unordered_multimap<int64_t, size_t> at;
        size_t inserted{}, updated{}, deleted{};
        bool more{};
    };
    std::map<uint64_t, Of> tables;
    for (const auto& e: events_) {
        auto& t = tables[e.table];
        if (e.many) {
            (e.kind == 'i' ? t.inserted : e.kind == 'u' ? t.updated : t.deleted) += e.many;
            t.more = true;
            continue;
        }
        size_t n = t.rows.size();
        if (e.kind != 'i') {
            const auto [b, z] = t.at.equal_range(e.from);
            // Keys that move over one another: the row is the one that was so.
            const auto it = std::find_if(b, z, [&](const auto& x) { return t.rows[x.second].now == e.was; });
            if (it != z) {
                n = it->second;
                t.at.erase(it);
            }
        }
        if (n == t.rows.size()) t.rows.push_back({e.was, {}, false});
        auto& r = t.rows[n];
        r.now = e.now;
        if (e.kind == 'd') r.gone = r.was.empty();
        else t.at.emplace(e.to, n);
    }
    std::string out = "[";
    for (auto& [oid, t]: tables) {
        std::string rows;
        size_t shown = 0;
        for (const auto& r: t.rows) {
            if (r.gone) continue;
            (r.was.empty() ? t.inserted : r.now.empty() ? t.deleted : t.updated)++;
            if (++shown > MostShown) {
                t.more = true;
                continue;
            }
            rows += (rows.empty() ? "{" : ", {") + (r.was.empty() ? std::string() : "\"was\": " + r.was) + (r.was.empty() || r.now.empty() ? "" : ", ")
                + (r.now.empty() ? std::string() : "\"now\": " + r.now) + "}";
        }
        if (!t.inserted && !t.updated && !t.deleted) continue;
        out += (out.size() > 1 ? ", " : "") + ("{\"table\": " + json_text(names_.at(oid))) + ", \"inserted\": " + std::to_string(t.inserted) + ", \"updated\": " + std::to_string(t.updated)
            + ", \"deleted\": " + std::to_string(t.deleted) + ", \"rows\": [" + rows + "]" + (t.more ? ", \"more\": true" : "") + "}";
    }
    return out + "]";
}

}
