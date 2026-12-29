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


#include "trace.hpp"

#include "program.hpp"

#include <memoria/sql/json.hpp>

#include <format>

namespace memoria::sql::reeve {

namespace {

struct Brief {
    std::string out;
    size_t most, longest;             // of all, of a text in it

    bool full() const { return out.size() >= most; }
    void text(std::string_view s)
    {
        if (s.size() <= longest) return json_escape(out, s);
        size_t n = longest;
        while (n && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
        json_escape(out, std::format("{}.. ({} bytes)", s.substr(0, n), s.size()));
    }
    void put(const Val& v, int depth)
    {
        switch (v.type()) {
            case VT::array: {
                const auto& a = v.as<ArrayO>().v;
                if (depth > 20) return text("..");
                out += '[';
                for (size_t i = 0; i < a.size(); i++) {
                    if (i) out += ", ";
                    if (full()) {
                        text(std::format(".. {} more", a.size() - i));
                        break;
                    }
                    put(a[i], depth + 1);
                }
                out += ']';
                return;
            }
            case VT::doc: case VT::draft: {
                const auto& d = v.as<DocO>();
                if (depth > 20) return text("..");
                out += '{';
                for (size_t i = 0; i < d.v.size(); i++) {
                    if (i) out += ", ";
                    if (full()) {
                        out += "\"..\": ";
                        text(std::format("{} more", d.v.size() - i));
                        break;
                    }
                    json_escape(out, d.shape->names[i]);
                    out += ": ";
                    put(d.v[i], depth + 1);
                }
                out += '}';
                return;
            }
            case VT::text: return text(v.text());
            case VT::relation: {
                const auto& r = v.as<RelationO>();
                return text("<" + (r.piece ? "sql " + sql_text_of(*r.piece).text : !r.table.empty() ? "table " + r.table : !r.raw.empty() ? "sql " + r.raw : std::string("a relation of rules")) + ">");
            }
            case VT::bound: return text("<a value>");
            case VT::fn: case VT::ruleset: case VT::stream: case VT::object: return text("<" + kind_of(v) + ">");
            default: {
                std::string s;
                if (to_json(v, s)) out += s;
                else text("<" + kind_of(v) + ">");
            }
        }
    }
};

}

std::string brief(const Val& v, size_t most)
{
    Brief b{{}, most, std::max<size_t>(most / 2, 40)};
    b.put(v, 0);
    return std::move(b.out);
}

std::string json_text(std::string_view s)
{
    std::string r;
    json_escape(r, s);
    return r;
}

}
