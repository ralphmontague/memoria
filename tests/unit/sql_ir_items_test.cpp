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

// The sql-ir items of the SQL parse (lib/ir/sql.logos, docs/sql-ir-design.md, R4) against
// the trees the parser builds: every node of every statement of the PostgreSQL regression
// inputs (tests/pgdiff/inputs) is of an item's code, holds its required fields, holds no
// key the item lacks, and each value is of its field's type (a WRef<S> a node of S's code,
// a WSeq an array of the element's type, &str a string). sql.ir.grammars checks the items
// against the grammar statically (peg_gen_cpp --check-schema); this law checks the types
// and the Options on what the parser builds.

#include "../../dsl-engine/sql/lib/ir/tom_read.hpp"
#include "sql_parser.hpp"

#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace lw = logos::writ;
using lw::AnyVal;

// ---- the items, read from their source

struct Type {
    enum Kind { any, str, i64, ref, seq, opt } kind{any};
    std::string schema;            // ref
    std::shared_ptr<Type> inner;   // seq, opt
};

struct Item {
    std::string name;
    uint32_t code{};
    std::map<uint8_t, std::pair<std::string, Type>> fields;   // key: name, type
};

Type parse_type(std::string_view t)
{
    auto inner = [&](std::string_view head) { return t.substr(head.size(), t.size() - head.size() - 1); };
    Type r;
    if (t.starts_with("Option<")) {
        r.kind = Type::opt;
        r.inner = std::make_shared<Type>(parse_type(inner("Option<")));
    }
    else if (t.starts_with("WSeq<")) {
        r.kind = Type::seq;
        r.inner = std::make_shared<Type>(parse_type(inner("WSeq<")));
    }
    else if (t.starts_with("WRef<")) {
        r.kind = Type::ref;
        r.schema = std::string(inner("WRef<"));
    }
    else if (t == "&str") r.kind = Type::str;
    else if (t == "i64") r.kind = Type::i64;
    else if (t == "WAny") r.kind = Type::any;
    else FAIL("an item's type the law does not know: " << t);
    return r;
}

std::map<uint32_t, Item> read_items(const std::filesystem::path& p)
{
    std::ifstream in(p);
    REQUIRE(in);
    static const std::regex schema_re(R"(^pub schema (\w+) : code\(0x([0-9A-Fa-f]+)\) \{ (.*) \}\s*$)");
    static const std::regex field_re(R"((\w+): ([^=]+?) = (\d+))");
    std::map<uint32_t, Item> r;
    std::string line;
    while (std::getline(in, line)) {
        std::smatch m;
        if (!std::regex_match(line, m, schema_re)) continue;
        Item it;
        it.name = m[1];
        it.code = uint32_t(std::stoull(m[2], nullptr, 16));   // the low word: CAT_AST's node code
        const std::string body = m[3];
        for (auto f = std::sregex_iterator(body.begin(), body.end(), field_re); f != std::sregex_iterator(); ++f) {
            it.fields[uint8_t(std::stoi((*f)[3]))] = {(*f)[1], parse_type((*f)[2].str())};
        }
        r[it.code] = std::move(it);
    }
    return r;
}

// ---- the trees checked

struct Law {
    const std::map<uint32_t, Item>& items;
    std::map<std::string, uint32_t> code_of;
    std::set<uint32_t> seen;
    std::set<std::pair<uint32_t, uint8_t>> seen_fields;
    std::vector<std::string> broken;   // the first few
    size_t errors{};
    std::string_view stmt;

    explicit Law(const std::map<uint32_t, Item>& i): items(i)
    {
        for (const auto& [c, it]: items) code_of[it.name] = c;
    }

    void fail(std::string what)
    {
        if (++errors <= 20) broken.push_back(std::format("{}\n    in: {}", what, stmt.substr(0, 200)));
    }

    // v is of type t (in node `at`'s field `field`).
    void value(AnyVal v, const Type& t, std::string_view at, std::string_view field)
    {
        switch (t.kind) {
        case Type::opt:
            if (!v.is_null()) value(v, *t.inner, at, field);
            return;
        case Type::any:
            if (v.is_null()) fail(std::format("{}.{}: null in a field not Option", at, field));
            else walk(v);
            return;
        case Type::str:
            if (!lw::is_ref_of(v, lw::tc::STRING)) fail(std::format("{}.{}: not a string", at, field));
            return;
        case Type::i64:
            if (!v.is_value()) fail(std::format("{}.{}: not an integer", at, field));
            return;
        case Type::ref: {
            const int32_t c = memoria::sql::tom::code(v);
            auto it = code_of.find(t.schema);
            if (c < 0 || it == code_of.end() || uint32_t(c) != it->second) {
                const auto got = items.find(uint32_t(c));
                fail(std::format("{}.{}: a {} where the item says {}", at, field,
                                 c < 0 ? std::string(v.is_null() ? "null" : "value not a node")
                                       : got != items.end() ? got->second.name : std::format("node of code {}", c),
                                 t.schema));
            }
            walk(v);
            return;
        }
        case Type::seq:
            if (!lw::is_ref_of(v, lw::tc::ARRAY)) {
                fail(std::format("{}.{}: not an array", at, field));
                return;
            }
            for (AnyVal x: memoria::sql::tom::elements(v)) value(x, *t.inner, at, std::format("{}[]", field));
            return;
        }
    }

    // Any value: a node checked against its item, an array's elements walked.
    void walk(AnyVal v)
    {
        if (lw::is_ref_of(v, lw::tc::ARRAY)) {
            for (AnyVal x: memoria::sql::tom::elements(v)) walk(x);
            return;
        }
        const auto* m = memoria::sql::tom::map_of(v);
        if (!m) return;
        node(v, *m);
    }

    void node(AnyVal v, const lw::TinyObjectMap& m)
    {
        const uint32_t c = uint32_t(m.schema_type_code());
        auto it = items.find(c);
        if (it == items.end()) {
            fail(std::format("a node of code {} has no item", c));
            return;
        }
        const Item& item = it->second;
        seen.insert(c);
        for (unsigned k = 1; k < 64; k++) {
            AnyVal x = memoria::sql::tom::get(v, uint8_t(k));
            auto f = item.fields.find(uint8_t(k));
            if (f == item.fields.end()) {
                if (!x.is_null() && k != 50 && k != 51) fail(std::format("{}: key {} is no field of its item", item.name, k));
                continue;
            }
            if (!x.is_null()) seen_fields.insert({c, uint8_t(k)});
            value(x, f->second.second, item.name, f->second.first);
        }
    }
};

// ---- the corpus: a psql script's statements, roughly (what does not parse is skipped)

std::vector<std::string> statements(std::string_view s)
{
    std::vector<std::string> r;
    std::string cur;
    size_t i = 0;
    auto flush = [&](bool keep) {
        if (keep && cur.find_first_not_of(" \t\r\n") != std::string::npos) r.push_back(cur);
        cur.clear();
    };
    while (i < s.size()) {
        const char c = s[i];
        if (s.substr(i, 2) == "--") {
            while (i < s.size() && s[i] != '\n') i++;
            cur += ' ';
        }
        else if (s.substr(i, 2) == "/*") {
            int depth = 0;
            do {
                if (s.substr(i, 2) == "/*") depth++, i += 2;
                else if (s.substr(i, 2) == "*/") depth--, i += 2;
                else i++;
            } while (i < s.size() && depth > 0);
            cur += ' ';
        }
        else if (c == '\'' || c == '"') {
            const bool esc = c == '\'' && i > 0 && (s[i - 1] == 'E' || s[i - 1] == 'e');
            size_t j = i + 1;
            while (j < s.size()) {
                if (esc && s[j] == '\\') j += 2;
                else if (s[j] == c && j + 1 < s.size() && s[j + 1] == c) j += 2;
                else if (s[j] == c) break;
                else j++;
            }
            cur.append(s.substr(i, j + 1 - i));
            i = j + 1;
        }
        else if (c == '$' && (i == 0 || !(std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '_'))) {
            size_t j = i + 1;
            while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) j++;
            if (j < s.size() && s[j] == '$' && !(j > i + 1 && std::isdigit(static_cast<unsigned char>(s[i + 1])))) {
                const std::string_view tag = s.substr(i, j + 1 - i);
                const size_t end = s.find(tag, j + 1);
                const size_t stop = end == std::string_view::npos ? s.size() : end + tag.size();
                cur.append(s.substr(i, stop - i));
                i = stop;
            }
            else {
                cur += c;
                i++;
            }
        }
        else if (c == ';') {
            flush(true);
            i++;
        }
        else if (c == '\\') {   // a psql meta-command: the statement before it is psql's
            while (i < s.size() && s[i] != '\n') i++;
            flush(false);
        }
        else {
            cur += c;
            i++;
        }
    }
    flush(true);
    return r;
}

}   // namespace

TEST_CASE("sql ir: the parse's items describe every tree of the regression inputs", "[ir]")
{
    const auto items = read_items(std::filesystem::path(MEMORIA_SQL_IR_DIR) / "sql.logos");
    REQUIRE(items.size() > 200);
    Law law(items);
    size_t files = 0, parsed = 0, skipped = 0;
    for (const auto& e: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (e.path().extension() != ".sql") continue;
        files++;
        std::ifstream in(e.path());
        std::stringstream ss;
        ss << in.rdbuf();
        const std::string text = ss.str();
        for (const auto& st: statements(text)) {
            // What the engine's parse refuses (psql's variables, errors on purpose, too deep) is
            // not the law's: only a statement parse_sql takes is read raw.
            if (!memoria::sql::parse_sql(st)) {
                skipped++;
                continue;
            }
            memoria::sql::sql_grammar::SqlParser p(st);
            auto doc = p.parse_script();
            if (doc.root().is_null() || !p.at_eof()) {
                skipped++;
                continue;
            }
            parsed++;
            law.stmt = st;
            law.walk(doc.root());
        }
    }
    size_t fields = 0;
    for (const auto& [c, it]: items) fields += it.fields.size();
    INFO(std::format("{} files, {} statements read, {} skipped; {} of {} items and {} of {} fields seen", files, parsed,
                     skipped, law.seen.size(), items.size(), law.seen_fields.size(), fields));
    for (const auto& b: law.broken) UNSCOPED_INFO(b);
    CHECK(law.errors == 0);
    CHECK(files > 100);
    CHECK(parsed > 5000);
    WARN(std::format("sql ir: {} statements; {} of {} items and {} of {} fields seen", parsed, law.seen.size(), items.size(),
                     law.seen_fields.size(), fields));
}
