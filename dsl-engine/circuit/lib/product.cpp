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

#include "product.hpp"

#include <format>
#include <functional>
#include <numeric>
#include <set>
#include <vector>

namespace memoria::circuit {

namespace {

using ee::Expr;
using ee::ExprOp;
using ee::LitKind;
using ee::Literal;

void variables(const std::vector<Literal>& body, std::set<int>& out);

void variables(const Expr& e, std::set<int>& out)
{
    if (e.op == ExprOp::var) {
        out.insert(e.var);
    }
    for (const auto& a: e.args) {
        variables(*a, out);
    }
    variables(e.body, out);
}

void variables(const std::vector<Literal>& body, std::set<int>& out)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            variables(*l.cond, out);
        }
        else {
            for (const auto& a: l.atom.args) {
                variables(*a, out);
            }
        }
    }
}

}

std::string text_of(const ee::Atom& a)
{
    std::string s = a.rel + "(";
    for (size_t i = 0; i < a.args.size(); i++) {
        const Expr& e = *a.args[i];
        s += i ? ", " : "";
        s += e.op == ExprOp::var        ? e.name
             : e.op == ExprOp::unnamed  ? "_"
             : e.op == ExprOp::constant ? (e.kind == ee::Kind::symbol ? "\"" + e.text + "\"" : e.text)
                                        : "..";
    }
    return s + ")";
}

std::string product(const ee::Program& program, const ee::Rule& rule)
{
    std::vector<int> group(size_t(rule.vars));
    std::iota(group.begin(), group.end(), 0);
    const std::function<int(int)> find = [&](int v) { return group[size_t(v)] == v ? v : group[size_t(v)] = find(group[size_t(v)]); };
    for (const auto& l: rule.body) {
        std::set<int> vars;
        variables(std::vector<Literal>{l}, vars);
        for (const int v: vars) {
            group[size_t(find(v))] = find(*vars.begin());
        }
    }
    const ee::Atom* first = nullptr;
    int of_first = 0;
    for (const auto& l: rule.body) {
        std::set<int> vars;
        if (l.kind == LitKind::atom && !program.rels[size_t(l.atom.rel_id)].single) {
            variables(std::vector<Literal>{l}, vars);
        }
        if (vars.empty()) {
            continue;
        }
        const int g = find(*vars.begin());
        if (!first) {
            first = &l.atom;
            of_first = g;
        }
        else if (g != of_first) {
            return std::format("nothing joins {} with {}: each match of the one meets each of the other", text_of(*first), text_of(l.atom));
        }
    }
    return {};
}

}
