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


// A watched run written down (trace.hpp): what the machine calls when somebody looks.

#include "vm_impl.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::reeve {

std::string name_of(const Program& p, const Code& c) { return p.module->name.empty() ? c.name : p.module->name + "." + c.name; }

namespace {

const Var* var_of(const Code& c, const Ins& i)
{
    if (i.op == Op::store_cell) return c.fn && size_t(i.a) < c.fn->outer.size() ? c.fn->outer[size_t(i.a)] : nullptr;
    for (const auto& s: c.seen) if (s.var->slot == i.a) return s.var;
    return nullptr;
}

}

void Run::step(const Frame& f, Pos at, const char* kind, std::string name, std::string value, int64_t rows, int64_t us)
{
    if (!trace_->writes_steps) return;
    if (trace_->made >= Trace::MostSteps) {
        trace_->made++;
        return;
    }
    trace_->step({depth_ + int(&f - frames_.data()), f.program->line(at), kind, name_of(*f.program, *f.code), std::move(name), std::move(value), rows, us});
}

// The last frame was entered: its arguments.
void Run::called()
{
    Frame& f = frames_.back();
    f.began = microseconds();
    if (!trace_->writes_steps || !f.code->fn) return;
    if (trace_->made >= Trace::MostSteps) {
        trace_->made++;
        return;
    }
    std::string args = "{";
    for (const auto& v: f.code->fn->vars) {
        if (f.code->fn->kind == FnKind::constant || size_t(v->slot) >= stack_.size() - f.base) break;
        const Val& x = stack_[f.base + size_t(v->slot)];
        args += (args.size() > 1 ? ", " : "") + json_text(v->name) + ": " + brief(v->boxed && x.is(VT::bound) ? x.as<Cell>().v : x, 200);
    }
    step(f, f.code->fn->pos, "call", name_of(*f.program, *f.code), args + "}");
}

// An instruction that gives a variable the value on the stack's top is about to run.
void Run::set(const Frame& f, const Ins& i)
{
    if (!trace_->writes_steps) return;
    if (trace_->made >= Trace::MostSteps) {
        trace_->made++;
        return;
    }
    if (const Var* v = var_of(*f.code, i); v && !v->name.empty()) step(f, i.pos, "set", v->name, brief(stack_.back()));
}

void Run::failed(const Error& e, bool taken)
{
    if (frames_.empty()) return;
    const Frame& f = frames_.back();
    step(f, f.pc ? f.code->code[f.pc - 1].pos : 0, "error", taken ? "caught" : "", json_text(sql_message(e)));
}

void Run::place(const Frame& f)
{
    if (trace_->frames.size() >= Trace::MostFrames) {
        trace_->more_frames++;
        return;
    }
    const int pc = int(f.pc);
    const Pos at = pc ? f.code->code[size_t(pc - 1)].pos : 0;
    Trace::At a;
    a.function = name_of(*f.program, *f.code);
    a.line = f.program->line(at);
    const std::string_view text = f.program->text;
    size_t b = at ? text.rfind('\n', at - 1) : std::string_view::npos;
    b = b == std::string_view::npos ? 0 : b + 1;
    std::string_view line = text.substr(b, std::min(text.find('\n', b), text.size()) - b);
    while (!line.empty() && std::isspace(uint8_t(line[0]))) line.remove_prefix(1);
    a.text = line;
    a.vars = "{";
    auto put = [&](const Var& v, const Val& x) {
        a.vars += (a.vars.size() > 1 ? ", " : "") + json_text(v.name) + ": " + brief(x.is(VT::bound) ? x.as<Cell>().v : x, 1000);
    };
    std::vector<const Var*> shown;
    // Of two of one name the inner one, made later.
    for (size_t i = f.code->seen.size(); i-- > 0;) {
        const auto& s = f.code->seen[i];
        if (s.var->name.empty() || pc - 1 < s.from || pc - 1 >= s.to || f.base + size_t(s.var->slot) >= stack_.size()) continue;
        if (std::ranges::none_of(shown, [&](const Var* o) { return o->name == s.var->name; })) shown.push_back(s.var);
    }
    for (size_t i = shown.size(); i-- > 0;) put(*shown[i], stack_[f.base + size_t(shown[i]->slot)]);
    if (f.code->fn) {
        for (size_t i = 0; i < f.code->fn->outer.size() && i < f.cells.size(); i++) put(*f.code->fn->outer[i], f.cells[i]);
    }
    a.vars += "}";
    trace_->frames.push_back(std::move(a));
}

}
