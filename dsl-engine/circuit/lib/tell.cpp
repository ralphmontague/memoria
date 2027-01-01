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

#include <memoria/circuit/tell.hpp>

#include <cctype>
#include <vector>

namespace memoria::circuit {

std::string Telling::cells(const Reason& r, size_t from, size_t to) const
{
    std::string s;
    for (size_t i = from; i < to; i++) {
        std::string open = "_";
        for (const auto& [x, y]: r.equal) {
            if (x == i || y == i) open = "_" + std::to_string(x);      // equal ones have one name
        }
        s += (i > from ? ", " : "") + (r.cells[i] ? value(r.relation, i, r.relation ? declared.rels[*r.relation].attrs[i].kind : r.kinds[i], *r.cells[i]) : open);
    }
    return s;
}

std::string Telling::tree(const Explanation& e, size_t depth, size_t to_depth, bool* cut, size_t most) const
{
    std::string out;
    std::vector<std::vector<size_t>> kids(e.nodes.size());
    for (size_t i = 1; i < e.nodes.size(); i++) kids[e.nodes[i].parent].push_back(i);
    std::vector<bool> told(e.nodes.size());
    const auto tell = [&](auto& self, size_t i, size_t depth) -> void {
        // A row met more than once is told in full where the text has it first.
        const char change = e.nodes[i].change;
        if (e.nodes[i].kind == Reason::again) i = e.nodes[i].same;
        const Reason& r = e.nodes[i];
        if (hidden && r.relation && hidden(*r.relation)) return;
        const bool above = told[i] && r.kind == Reason::derived;
        told[i] = true;
        std::string s;
        if (r.relation) s = std::string(ee::sign_text(change)) + name_of(*r.relation) + "(" + cells(r, 0, r.cells.size()) + ")";
        if (!r.what.empty() && !r.kinds.empty() && r.kind != Reason::fails) {
            const size_t group = r.cells.size() - 1 - r.witnesses, by = r.what == "pick";
            s = r.what + " = " + cells(r, group, r.cells.size()) + (group > by ? " for " + cells(r, 0, group - by) : "") + (by ? ", by " + cells(r, group - 1, group) : "");
        }
        const std::string label = r.what.empty() ? "" : "'" + r.what + "', ";       // of a rule for a relation with a key
        switch (r.kind) {
            case Reason::given: s += change == '-' ? "" : "  given"; break;
            case Reason::derived: s += above ? "  as above" : "  by " + label + rule(r.rule) + (r.more ? ", more rows exclude it than these" : ""); break;
            case Reason::again: break;
            case Reason::absent: s = "no " + s; break;
            case Reason::aggregate: s += r.more ? ", of more than these:" : ""; break;
            case Reason::member: s = "of " + (r.cells.empty() ? "a match" : cells(r, 0, r.cells.size())); break;
            case Reason::deeper: s += "  not looked at further"; break;
            case Reason::left: s += "  no rule gives it any more: its recursion has not ended yet, and it may go"; break;
            case Reason::missing: {
                s = "no " + s;
                if (r.what == "no rules") s += "  no rule gives one";
                if (r.what == "unfinished") s += "  its recursion has not ended yet";
                if (e.unfit) s += "  rules with other heads: " + std::to_string(e.unfit);
                if (r.more) s += "  more rules than these";
                break;
            }
            case Reason::nearly: s = "by " + label + rule(r.rule) + (r.more ? "  lacks more than one condition, the first:" : "  lacks one condition:"); break;
            case Reason::holds: break;
            case Reason::lacks: s = "MISSING  " + (r.relation ? s : "that " + s); break;
            case Reason::against: s = "IN THE WAY  " + s + (r.what.empty() ? "" : ", which is " + r.what); break;
            case Reason::fails: {
                const auto at = [&](size_t c) { return cells(r, c, c + 1); };
                s = "FALSE  " + (r.what == "=" && r.cells.size() == 2 ? at(0) + " = " + at(1)
                                 : r.cells.size() == 2 && !std::isalpha(uint8_t(r.what[0])) ? at(0) + " " + r.what + " " + at(1)
                                 : r.what + "(" + cells(r, 0, r.cells.size()) + ")");
                break;
            }
            case Reason::near: s = "there is " + s; break;
            case Reason::candidate: s += "  by " + label + rule(r.rule) + ", does not win:"; break;
            case Reason::rival: s = (r.more ? "IN THE WAY  " : "wins over ") + s + "  by " + rule(r.rule) + ": " + r.what; break;
            case Reason::cut: s = std::string(r.more ? "IN THE WAY  " : "") + "'" + name_of(*r.relation) + "' is not finished"; break;
        }
        out += std::string(2 * depth, ' ') + s + "\n";
        if (above || kids[i].empty()) return;
        if (depth == to_depth || out.size() > most) {
            if (cut) *cut = true;
            return;
        }
        for (const size_t k: kids[i]) self(self, k, depth + 1);
    };
    tell(tell, 0, depth);
    return out;
}

}
