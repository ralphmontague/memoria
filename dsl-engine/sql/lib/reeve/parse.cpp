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

// Reeve's parser (docs/reeve-design.md, 3, 4): recursive descent over the module's text, a
// token looked ahead. An error makes every token the end until the statement it is in is
// left; the parser then goes on after its `;` or `}`, so that a definition tells several
// errors at once.

#include "ast.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>

namespace memoria::sql::reeve {

namespace {

bool ident_start(char c) noexcept { return std::isalpha(uint8_t(c)) || c == '_' || (uint8_t(c) & 0x80); }
bool ident_char(char c) noexcept { return ident_start(c) || std::isdigit(uint8_t(c)); }

std::string lower(std::string_view s)
{
    std::string r(s);
    for (char& c: r) c = char(std::tolower(uint8_t(c)));
    return r;
}

enum class T : uint8_t { end, ident, integer, number, quote, punct, bad };
struct Token {
    T k{T::end};
    Pos at{}, end{};
    std::string_view text;
};

// The words that are no names.
constexpr std::string_view Reserved[] = {"let", "fn", "if", "else", "while", "for", "in", "match", "return", "break", "continue", "try", "catch",
                                         "sql", "SQL", "true", "false", "null", "and", "or", "not", "as", "pub"};
bool reserved(std::string_view s) { return std::ranges::find(Reserved, s) != std::end(Reserved); }

// The words that begin a statement of SQL (a forgotten `sql`, 4.4).
constexpr std::string_view SqlWords[] = {"select", "insert", "update", "delete", "create", "drop", "alter", "merge", "truncate", "with", "values"};

constexpr size_t MaxErrors = 20;
constexpr int MaxDepth = 200;

class Parser {
public:
    Parser(std::string_view text, std::vector<Diag>& errors): s_(text), errors_(errors) {}

    std::shared_ptr<Module> module()
    {
        auto m = std::make_shared<Module>();
        m_ = m.get();
        if (!word("module")) {
            error(peek().at, "a module begins with its name", "write `module name;` first");
        }
        else {
            next();
            m->name_pos = peek().at;
            m->name = dotted("the module's name");
            expect(";");
        }
        if (failed_) recover_top();
        while (!at_end()) {
            item();
            if (failed_) recover_top();
        }
        return m;
    }

    // The items' places, by their words; a module's from after its name.
    struct Place {
        std::string kind, name;
        Pos begin{}, end{};
    };
    std::vector<Place> items(bool named)
    {
        Module m;
        m_ = &m;
        std::vector<Place> r;
        if (named) {
            next();
            dotted("the module's name");
            expect(";");
        }
        while (!at_end() && !failed_) {
            Place i;
            i.begin = peek().at;
            const bool pub = word("pub");
            const Token k = pub ? peek2() : peek();
            i.kind = k.text;
            // The name: after the kind.
            const Pos back = i.begin;
            if (pub) next();
            next();
            if (word("service") && i.kind == "use" && peek2().k == T::ident && peek2().text != "as") next();
            i.name = peek().k == T::quote ? std::string(s_.substr(la_.at, over(la_.at) - la_.at)) : std::string(peek().text);
            seek(back);
            item();
            i.end = at_;
            r.push_back(std::move(i));
        }
        return r;
    }

    std::shared_ptr<Module> piece(FnKind kind)
    {
        auto m = std::make_shared<Module>();
        m_ = m.get();
        piece_ = true;
        auto f = std::make_unique<Fn>();
        f->kind = kind;
        f->name = PieceName;
        for (;;) {
            if (failed_) recover();
            if (is("}")) {
                error(la_.at, "a `}` has nothing to close");
                failed_ = false;
                next();
                continue;
            }
            if (at_end()) break;
            if (item_follows()) {
                item();
                continue;
            }
            auto s = statement();
            if (s && !failed_) f->body.push_back(std::move(s));
        }
        if (!f->body.empty()) {
            Stmt& last = *f->body.back();
            if (last.k == SK_::expr && last.e && last.e->k != EK::sql_block) last.k = SK_::return_;
        }
        m->piece = int(m->fns.size());
        m->fns.push_back(std::move(f));
        return m;
    }

private:
    bool piece_{};
    std::string_view s_;
    std::vector<Diag>& errors_;
    Module* m_{};
    Pos at_{};            // the end of the last token taken
    Token la_;
    bool have_{};
    bool failed_{};
    Pos failed_at_{};
    int depth_{};
    bool literal_{};      // inside a Writ literal: `$name`

    // ---- Tokens

    Pos skip_space(Pos i)
    {
        for (;;) {
            while (i < s_.size() && std::isspace(uint8_t(s_[i]))) i++;
            if (s_.substr(i).starts_with("//")) {
                while (i < s_.size() && s_[i] != '\n') i++;
            }
            else if (s_.substr(i).starts_with("/*")) {
                const size_t e = s_.find("*/", i + 2);
                if (e == std::string_view::npos) {
                    error(i, "a comment is not closed");
                    return Pos(s_.size());
                }
                i = Pos(e + 2);
            }
            else return i;
        }
    }

    Token lex(Pos from)
    {
        const Pos i = skip_space(from);
        Token t{T::end, i, i, {}};
        if (i >= s_.size() || failed_) return t;
        const char c = s_[i];
        Pos e = i + 1;
        if (ident_start(c)) {
            t.k = T::ident;
            while (e < s_.size() && ident_char(s_[e])) e++;
        }
        else if (std::isdigit(uint8_t(c))) {
            t.k = T::integer;
            auto digits = [&] { while (e < s_.size() && (std::isdigit(uint8_t(s_[e])) || (s_[e] == '_' && e + 1 < s_.size() && std::isdigit(uint8_t(s_[e + 1]))))) e++; };
            digits();
            // `0..n` is a range.
            if (e + 1 < s_.size() && s_[e] == '.' && std::isdigit(uint8_t(s_[e + 1]))) {
                t.k = T::number;
                e++;
                digits();
            }
            if (e < s_.size() && (s_[e] == 'e' || s_[e] == 'E')) {
                Pos x = e + 1;
                if (x < s_.size() && (s_[x] == '+' || s_[x] == '-')) x++;
                if (x < s_.size() && std::isdigit(uint8_t(s_[x]))) {
                    t.k = T::number;
                    e = x;
                    digits();
                }
            }
        }
        else if (c == '"') {
            t.k = T::quote;
        }
        else {
            static constexpr std::string_view puncts[] = {"...", "..", "=>", "->", "==", "!=", "<=", ">=", "<>", "||", "&&", "+=", "-=", "++", "@{", "@[", "${", "::"};
            t.k = T::punct;
            bool two = false;
            for (auto p: puncts) {
                if (s_.substr(i).starts_with(p)) {
                    e = Pos(i + p.size());
                    two = true;
                    break;
                }
            }
            if (!two && !std::string_view("(){}[],;:.+-*/%<>=!?$@&|'`#").contains(c)) t.k = T::bad;
        }
        t.end = e;
        t.text = s_.substr(i, e - i);
        return t;
    }

    const Token& peek()
    {
        if (!have_) {
            la_ = lex(at_);
            have_ = true;
        }
        if (failed_) la_ = Token{T::end, la_.at, la_.at, {}};
        return la_;
    }
    Token peek2() { return peek().k == T::end ? la_ : lex(la_.end); }
    Token next()
    {
        Token t = peek();
        at_ = t.end;
        have_ = false;
        return t;
    }
    void seek(Pos p) { at_ = p; have_ = false; }
    bool at_end() { return peek().k == T::end; }
    bool is(std::string_view p) { return peek().k == T::punct && la_.text == p; }
    bool word(std::string_view w) { return peek().k == T::ident && la_.text == w; }
    bool take(std::string_view p)
    {
        if (!is(p)) return false;
        next();
        return true;
    }
    bool take_word(std::string_view w)
    {
        if (!word(w)) return false;
        next();
        return true;
    }

    void error(Pos at, std::string what, std::string hint = {})
    {
        if (failed_) return;
        failed_ = true;
        failed_at_ = at;
        have_ = false;
        if (errors_.size() < MaxErrors) errors_.push_back({at, std::move(what), std::move(hint)});
    }
    std::string shown(const Token& t)
    {
        if (t.k == T::end) return "the end of the text";
        if (t.k == T::quote) return "a text";
        return std::format("`{}`", t.text);
    }
    void unexpected(std::string_view wanted)
    {
        const Token t = peek();
        if (failed_) return;
        std::string hint;
        if (t.text == "'") hint = "a text is written \"..\"; '..' is SQL's";
        else if (t.text == "=" ) hint = "`==` compares, `=` changes a variable";
        else if (t.text == "&&") hint = "write `and`";
        else if (t.text == "&" || t.text == "|") hint = "the words are `and` and `or`; `||` joins texts";
        else if (t.text == "!") hint = "write `not`";
        else if (t.text == "<>") hint = "write `!=`";
        else if (t.text == "+=" || t.text == "-=" || t.text == "++") hint = "write `x = x + 1;`";
        else if (t.text == "#") hint = "a comment begins with `//`";
        else if (t.text == "{") hint = "a document is written `@{..}`";
        else if (t.text == "[") hint = "an array is written `@[..]`";
        else if (t.text == "$" || t.text == "${") hint = "`$` is for SQL, rules and literals; here a variable is its name alone";
        else if (t.k == T::ident && reserved(t.text)) hint = std::format("`{}` is a word of the language", t.text);
        error(t.at, std::format("{} expected, not {}", wanted, shown(t)), std::move(hint));
    }
    bool expect(std::string_view p)
    {
        if (take(p)) return true;
        unexpected(std::format("`{}`", p));
        return false;
    }
    std::string ident(std::string_view what)
    {
        if (peek().k == T::ident && !reserved(la_.text)) return std::string(next().text);
        unexpected(what);
        return {};
    }
    // A field's name: any word.
    std::string field_name()
    {
        if (peek().k == T::ident) return std::string(next().text);
        if (peek().k == T::quote) return plain_text();
        unexpected("a field's name");
        return {};
    }
    std::string dotted(std::string_view what)
    {
        std::string r = ident(what);
        while (take(".")) r += "." + ident("a name");
        return r;
    }

    // ---- After an error

    // From `i` over one lexical thing (a comment, a string, a character).
    Pos over(Pos i)
    {
        const auto rest = s_.substr(i);
        if (rest.starts_with("//")) {
            const size_t e = s_.find('\n', i);
            return e == std::string_view::npos ? Pos(s_.size()) : Pos(e);
        }
        if (rest.starts_with("/*")) {
            const size_t e = s_.find("*/", i + 2);
            return e == std::string_view::npos ? Pos(s_.size()) : Pos(e + 2);
        }
        if (rest[0] == '"' || rest[0] == '\'') {
            for (Pos j = i + 1; j < s_.size(); j++) {
                if (s_[j] == '\\') j++;
                else if (s_[j] == rest[0]) return j + 1;
                else if (s_[j] == '\n') return j;   // not closed: only its line
            }
            return Pos(s_.size());
        }
        return i + 1;
    }
    // To the end of the statement the error is in: after a `;`, or at the `}` that closes the
    // block that is around it (or after one that the statement opened).
    void recover()
    {
        failed_ = false;
        int open = 0;
        Pos i = std::max(failed_at_, at_);
        while (i < s_.size()) {
            const char c = s_[i];
            if (c == '{') open++;
            if (c == '}') {
                if (open == 0) break;
                if (--open == 0) {
                    seek(i + 1);
                    if (!word("else") && !word("catch")) return;
                }
            }
            if (c == ';' && open == 0) {
                i++;
                break;
            }
            i = over(i);
        }
        seek(i);
    }
    // To the next thing of a module: a line that begins with one of its words.
    void recover_top()
    {
        failed_ = false;
        static constexpr std::string_view words[] = {"use", "const", "schema", "fn", "task", "rules", "actor", "test", "pub"};
        Pos i = std::max(failed_at_, at_);
        for (;;) {
            const size_t nl = s_.find('\n', i);
            if (nl == std::string_view::npos) break;
            i = Pos(nl + 1);
            if (i < s_.size() && ident_start(s_[i])) {
                Pos e = i;
                while (e < s_.size() && ident_char(s_[e])) e++;
                if (std::ranges::find(words, s_.substr(i, e - i)) != std::end(words)) {
                    seek(i);
                    return;
                }
            }
        }
        seek(Pos(s_.size()));
    }

    // ---- Texts

    // A text without `${..}`, as a name or a title.
    std::string plain_text()
    {
        const Pos at = peek().at;
        std::vector<std::string> parts;
        std::vector<ExprP> args;
        text(parts, args);
        if (!args.empty()) error(at, "this text may not have `${..}` in it");
        return parts.empty() ? std::string() : parts[0];
    }
    void text(std::vector<std::string>& parts, std::vector<ExprP>& args)
    {
        const Token q = next();
        Pos i = q.end;
        std::string part;
        for (;;) {
            if (i >= s_.size()) {
                error(q.at, "a text is not closed");
                return;
            }
            const char c = s_[i];
            if (c == '"') break;
            if (c == '\\') {
                const char n = i + 1 < s_.size() ? s_[i + 1] : 0;
                i += 2;
                switch (n) {
                    case 'n': part += '\n'; break;
                    case 't': part += '\t'; break;
                    case 'r': part += '\r'; break;
                    case '0': part += '\0'; break;
                    case '\\': case '"': case '$': case '\'': case '/': part += n; break;
                    case 'u': {
                        uint32_t cp = 0;
                        const auto r = std::from_chars(s_.data() + i, s_.data() + std::min(s_.size(), size_t(i) + 4), cp, 16);
                        if (r.ptr != s_.data() + i + 4 || (cp >= 0xD800 && cp < 0xE000) || cp == 0) {
                            error(i - 2, "`\\u` takes four digits of a character's number", "write the character itself");
                            return;
                        }
                        i += 4;
                        if (cp < 0x80) part += char(cp);
                        else if (cp < 0x800) { part += char(0xC0 | (cp >> 6)); part += char(0x80 | (cp & 63)); }
                        else { part += char(0xE0 | (cp >> 12)); part += char(0x80 | ((cp >> 6) & 63)); part += char(0x80 | (cp & 63)); }
                        break;
                    }
                    default:
                        error(i - 2, "an unknown escape in a text", "known are \\n \\t \\r \\\\ \\\" \\$ \\uXXXX");
                        return;
                }
                continue;
            }
            if (c == '$' && i + 1 < s_.size() && s_[i + 1] == '{') {
                parts.push_back(std::move(part));
                part.clear();
                args.push_back(braced(i + 2));
                if (failed_) return;
                i = at_;
                continue;
            }
            part += c;
            i++;
        }
        parts.push_back(std::move(part));
        seek(i + 1);
    }

    // `expr }` from a place on, in the language's own rules; at_ is after the brace.
    ExprP braced(Pos from)
    {
        seek(from);
        const bool lit = std::exchange(literal_, false);
        ExprP e = expr();
        literal_ = lit;
        expect("}");
        return e;
    }

    // `$name`, `$name.field.field`: at `$`.
    ExprP dollar_name(Pos at)
    {
        Pos i = at + 1;
        auto name = [&] {
            const Pos b = i;
            while (i < s_.size() && ident_char(s_[i])) i++;
            return std::string(s_.substr(b, i - b));
        };
        auto e = make(EK::name, at);
        e->text = name();
        while (i + 1 < s_.size() && s_[i] == '.' && ident_start(s_[i + 1])) {
            i++;
            auto f = make(EK::field, at);
            f->text = name();
            f->a = std::move(e);
            e = std::move(f);
        }
        seek(i);
        return e;
    }

    // ---- SQL (4.4, 4.5)

    // A piece from `i` to the `;` or the bracket that is not its own. Its comments are blanked.
    SqlPiece sql_piece(Pos i)
    {
        SqlPiece p;
        while (i < s_.size() && std::isspace(uint8_t(s_[i]))) i++;
        p.begin = i;
        std::string part;
        Pos start = i;
        int depth = 0, atomic = 0;
        std::string last;   // the word before, in lower case
        int words = 0;
        auto capture = [&](Pos at, ExprP e) {
            p.parts.push_back(std::move(part));
            p.starts.push_back(start);
            part.clear();
            p.captures.push_back({std::move(e), at, uint32_t(p.parts.size() - 1), false});
            start = i = at_;
        };
        while (i < s_.size() && !failed_) {
            const char c = s_[i];
            const char d = i + 1 < s_.size() ? s_[i + 1] : 0;
            if ((c == '/' && d == '/') || (c == '-' && d == '-')) {
                while (i < s_.size() && s_[i] != '\n') part += ' ', i++;
                continue;
            }
            if (c == '/' && d == '*') {
                int open = 0;
                const Pos from = i;
                do {
                    if (i >= s_.size()) {
                        error(from, "a comment is not closed");
                        return p;
                    }
                    const auto two = s_.substr(i, 2);
                    const int step = two == "/*" ? 1 : two == "*/" ? -1 : 0;
                    open += step;
                    for (int k = 0; k < (step ? 2 : 1); k++, i++) part += s_[i] == '\n' ? '\n' : ' ';
                } while (open);
                continue;
            }
            if (c == '\'' || c == '"') {
                const bool esc = c == '\'' && !part.empty() && (part.back() == 'e' || part.back() == 'E') && (part.size() < 2 || !ident_char(part[part.size() - 2]));
                const Pos from = i;
                part += s_[i++];
                for (;; i++) {
                    if (i >= s_.size()) {
                        error(from, c == '"' ? "a quoted name of SQL is not closed" : "a text of SQL is not closed");
                        return p;
                    }
                    part += s_[i];
                    if (esc && s_[i] == '\\' && i + 1 < s_.size()) { part += s_[++i]; continue; }
                    if (s_[i] == c) {
                        i++;
                        break;   // a doubled quote begins the next one
                    }
                }
                last.clear();
                continue;
            }
            if (c == '$') {
                if (d == '{') {
                    const Pos at = i;
                    capture(at, braced(i + 2));
                    last.clear();
                    continue;
                }
                if (d == '$') {
                    const size_t e = s_.find("$$", i + 2);
                    if (e == std::string_view::npos) {
                        error(i, "a text of SQL is not closed");
                        return p;
                    }
                    part += s_.substr(i, e + 2 - i);
                    i = Pos(e + 2);
                    last.clear();
                    continue;
                }
                if (std::isdigit(uint8_t(d))) {
                    error(i, "SQL's numbered parameters are not known in a module", "write $name of a variable");
                    return p;
                }
                if (ident_start(d)) {
                    Pos e = i + 1;
                    while (e < s_.size() && ident_char(s_[e])) e++;
                    if (e < s_.size() && s_[e] == '$') {
                        error(i, "a text of SQL with a tag is not known in a module", "write $$ .. $$");
                        // Its end is known, so what follows is read as it was meant.
                        const auto tag = s_.substr(i, e + 1 - i);
                        const size_t x = s_.find(tag, e + 1);
                        if (x == std::string_view::npos) return p;
                        failed_ = false;
                        part += s_.substr(i, x + tag.size() - i);
                        i = Pos(x + tag.size());
                        last.clear();
                        continue;
                    }
                    const Pos at = i;
                    capture(at, dollar_name(at));
                    last.clear();
                    continue;
                }
            }
            if (c == '@' && (d == '{' || d == '[')) {
                const Pos at = i;
                seek(i);
                capture(at, primary());
                last.clear();
                continue;
            }
            if (ident_start(c)) {
                const Pos b = i;
                while (i < s_.size() && (ident_char(s_[i]) || s_[i] == '$')) i++;
                part += s_.substr(b, i - b);
                std::string w = lower(s_.substr(b, i - b));
                if (words++ < 1) p.word = w;
                // A body `BEGIN ATOMIC .. END` has semicolons of its own.
                if (w == "atomic" && last == "begin") atomic++;
                else if (atomic && w == "case") atomic++;
                else if (atomic && w == "end") atomic--;
                last = std::move(w);
                continue;
            }
            if (c == '(' || c == '[') depth++;
            if (c == ')' || c == ']') {
                if (depth == 0) break;
                depth--;
            }
            if (c == '{' || c == '}') break;
            if (c == ';' && !atomic && depth == 0) break;
            if (!std::isspace(uint8_t(c))) last.clear();
            part += c;
            i++;
        }
        p.parts.push_back(std::move(part));
        p.starts.push_back(start);
        p.end = i;
        return p;
    }
    static bool blank(const SqlPiece& p)
    {
        return p.captures.empty() && std::ranges::all_of(p.parts[0], [](char c) { return std::isspace(uint8_t(c)); });
    }
    ExprP sql(Pos at)
    {
        next();
        if (is("{")) {
            const Pos open = la_.at;
            Pos i = next().end;
            auto e = make(EK::sql_block, at);
            for (;;) {
                SqlPiece p = sql_piece(i);
                if (failed_) return e;
                i = p.end;
                if (!blank(p)) e->sql.push_back(std::move(p));
                if (i >= s_.size()) {
                    error(open, "`sql {` is not closed");
                    return e;
                }
                if (s_[i] == ';') {
                    i++;
                    continue;
                }
                if (s_[i] == '}') break;
                error(i, std::format("`{}` in SQL has nothing to close or to open", s_[i]));
                return e;
            }
            seek(i + 1);
            if (e->sql.empty()) error(open, "`sql { }` has no statement in it");
            if (e->sql.size() == 1) e->k = EK::sql;
            e->b = true;   // in braces
            return e;
        }
        auto e = make(EK::sql, at);
        SqlPiece p = sql_piece(at_);
        if (failed_) return e;
        if (blank(p)) {
            error(p.begin, "a statement of SQL expected after `sql`");
            return e;
        }
        seek(p.end);
        e->sql.push_back(std::move(p));
        return e;
    }

    // ---- Datalog (4.6): from after `{` to its `}`.
    RulesPiece rules_piece(Pos open)
    {
        RulesPiece p;
        Pos i = open + 1;
        p.begin = i;
        std::string part;
        Pos start = i;
        int depth = 0;
        while (!failed_) {
            if (i >= s_.size()) {
                error(open, "the rules' `{` is not closed");
                return p;
            }
            const char c = s_[i];
            const char d = i + 1 < s_.size() ? s_[i + 1] : 0;
            if (c == '"' || (c == '/' && (d == '/' || d == '*'))) {
                const Pos e = over(i);
                if (c == '"') part += s_.substr(i, e - i);
                else for (; i < e; i++) part += s_[i] == '\n' ? '\n' : ' ';
                i = e;
                continue;
            }
            if (c == '$' && (d == '{' || ident_start(d))) {
                Pos e = i + 1;
                while (e < s_.size() && ident_char(s_[e])) e++;
                Pos x = e;
                while (x < s_.size() && std::isspace(uint8_t(s_[x]))) x++;
                if (d == '{' || x >= s_.size() || s_[x] != '(') {   // `$Cons(` is a constructor
                    const Pos at = i;
                    ExprP v = d == '{' ? braced(i + 2) : dollar_name(i);
                    p.parts.push_back(std::move(part));
                    p.starts.push_back(start);
                    part.clear();
                    p.captures.push_back({std::move(v), at, uint32_t(p.parts.size() - 1), false});
                    start = i = at_;
                    continue;
                }
            }
            if (c == '{') depth++;
            if (c == '}' && depth-- == 0) break;
            part += c;
            i++;
        }
        p.parts.push_back(std::move(part));
        p.starts.push_back(start);
        p.end = i;
        if (!failed_) seek(i + 1);
        return p;
    }

    // ---- Types

    Type type()
    {
        Type t;
        t.pos = peek().at;
        if (take("[")) {
            t.elem = std::make_unique<Type>(type());
            expect("]");
        }
        else {
            t.name = dotted("a type");
        }
        if (take("?")) t.opt = true;
        return t;
    }

    // ---- Expressions

    static ExprP make(EK k, Pos at)
    {
        auto e = std::make_unique<Expr>();
        e->k = k;
        e->pos = at;
        return e;
    }
    struct Deeper {
        Parser& p;
        explicit Deeper(Parser& x): p(x)
        {
            if (++p.depth_ > MaxDepth) p.error(p.peek().at, "the program is nested too deeply here");
        }
        ~Deeper() { p.depth_--; }
    };

    ExprP expr()
    {
        Deeper d(*this);
        ExprP a = and_expr();
        while (word("or")) {
            auto e = make(EK::or_, next().at);
            e->a = std::move(a);
            e->c = and_expr();
            a = std::move(e);
        }
        return a;
    }
    ExprP and_expr()
    {
        ExprP a = not_expr();
        while (word("and")) {
            auto e = make(EK::and_, next().at);
            e->a = std::move(a);
            e->c = not_expr();
            a = std::move(e);
        }
        return a;
    }
    ExprP not_expr()
    {
        if (word("not")) {
            Deeper d(*this);
            auto e = make(EK::not_, next().at);
            e->a = not_expr();
            return e;
        }
        return comparison();
    }
    ExprP comparison()
    {
        ExprP a = joined();
        static constexpr std::pair<std::string_view, BinOp> ops[] = {{"==", BinOp::eq}, {"!=", BinOp::ne}, {"<", BinOp::lt}, {"<=", BinOp::le}, {">", BinOp::gt}, {">=", BinOp::ge}};
        for (const auto& [t, op]: ops) {
            if (!is(t)) continue;
            auto e = make(EK::bin, next().at);
            e->op = op;
            e->a = std::move(a);
            e->c = joined();
            for (const auto& [t2, op2]: ops) {
                if (is(t2)) error(la_.at, "a comparison of a comparison", "write `a < b and b < c`");
            }
            return e;
        }
        return a;
    }
    ExprP binary(ExprP (Parser::*sub)(), std::initializer_list<std::pair<std::string_view, BinOp>> ops)
    {
        ExprP a = (this->*sub)();
        for (;;) {
            const std::pair<std::string_view, BinOp>* hit = nullptr;
            for (const auto& o: ops) {
                if (is(o.first)) hit = &o;
            }
            if (!hit) return a;
            auto e = make(EK::bin, next().at);
            e->op = hit->second;
            e->a = std::move(a);
            e->c = (this->*sub)();
            a = std::move(e);
        }
    }
    ExprP joined() { return binary(&Parser::sum, {{"||", BinOp::cat}}); }
    ExprP sum() { return binary(&Parser::product, {{"+", BinOp::add}, {"-", BinOp::sub}}); }
    ExprP product() { return binary(&Parser::unary, {{"*", BinOp::mul}, {"/", BinOp::div}, {"%", BinOp::mod}}); }
    ExprP unary()
    {
        if (is("-")) {
            Deeper d(*this);
            const Pos at = next().at;
            ExprP a = unary();
            if (a->k == EK::int_ && !a->b) {   // -1 is a number
                a->i = -a->i;
                a->b = true;
                a->pos = at;
                return a;
            }
            auto e = make(EK::neg, at);
            e->a = std::move(a);
            return e;
        }
        return postfix(primary());
    }
    std::vector<ExprP> call_args()
    {
        std::vector<ExprP> r;
        expect("(");
        const bool lit = std::exchange(literal_, false);
        while (!at_end() && !is(")")) {
            ExprP a = expr();
            if (word("for")) a = comprehension(std::move(a), a->pos);
            r.push_back(std::move(a));
            if (!take(",")) break;
        }
        literal_ = lit;
        expect(")");
        return r;
    }
    ExprP postfix(ExprP e)
    {
        for (;;) {
            if (failed_) return e;
            const Token t = peek();
            if (t.k == T::punct && t.text == ".") {
                next();
                const Pos at = peek().at;
                std::string f = field_name();
                if (is("(")) {
                    auto x = make(EK::method, at);
                    x->text = std::move(f);
                    x->a = std::move(e);
                    x->args = call_args();
                    e = std::move(x);
                    continue;
                }
                auto x = make(EK::field, at);
                x->text = std::move(f);
                x->a = std::move(e);
                x->b = take("?");
                e = std::move(x);
            }
            else if (t.k == T::punct && t.text == "(") {
                auto x = make(EK::call, e->pos);
                x->a = std::move(e);
                x->args = call_args();
                e = std::move(x);
            }
            else if (t.k == T::punct && t.text == "[") {
                const bool lit = std::exchange(literal_, false);
                next();
                auto x = make(EK::index, t.at);
                x->a = std::move(e);
                if (is("..")) x->c = nullptr;
                else x->c = expr();
                if (take("..")) {
                    x->k = EK::slice;
                    if (!is("]")) x->d = expr();
                }
                literal_ = lit;
                expect("]");
                e = std::move(x);
            }
            else if (t.k == T::ident && t.text == "as") {
                next();
                auto x = make(EK::as_, t.at);
                x->a = std::move(e);
                x->type = type();
                e = std::move(x);
            }
            else return e;
        }
    }
    // `e for x in seq if cond`: at `for`.
    ExprP comprehension(ExprP e, Pos at)
    {
        next();
        auto x = make(EK::comp, at);
        x->a = std::move(e);
        do {
            auto v = std::make_unique<Var>();
            v->pos = peek().at;
            v->name = ident("a variable");
            x->vars.push_back(std::move(v));
        } while (take(",") && x->vars.size() < 2);
        if (!take_word("in")) unexpected("`in`");
        x->c = expr();
        if (take("..")) {   // for i in 0..n
            x->b = true;
            x->args.push_back(expr());
        }
        if (take_word("if")) x->d = expr();
        return x;
    }
    // A value in a Writ literal: a literal, `$name`, `${expr}`, `$name.field`.
    ExprP literal_value(bool element = false)
    {
        const Token t = peek();
        const bool lit = std::exchange(literal_, true);
        ExprP v = expr();
        literal_ = lit;
        if (failed_ || (element && word("for"))) return v;
        const bool ok = [&] {
            switch (v->k) {
                case EK::null_: case EK::bool_: case EK::int_: case EK::num: case EK::str: case EK::doc: case EK::array: case EK::comp: case EK::sql: case EK::fn: return true;
                case EK::name: case EK::field: return s_[t.at] == '$';
                case EK::neg: return v->a->k == EK::num;
                default: return s_[t.at] == '$' && s_[t.at + 1] == '{' && at_ > 0 && s_[at_ - 1] == '}' && braced_ == t.at;
            }
        }();
        if (!ok) {
            const std::string was(s_.substr(t.at, at_ - t.at));
            const bool simple = v->k == EK::name || v->k == EK::field;
            error(t.at, "in a literal a variable is written $name and an expression ${..}",
                  was.size() > 60 || was.contains('$') ? std::string() : std::format("write {}", simple ? "$" + was : "${" + was + "}"));
        }
        return v;
    }
    Pos braced_{};   // where the last `${` of a literal stood

    ExprP doc(Pos at)
    {
        auto e = make(EK::doc, at);
        while (!at_end() && !is("}")) {
            DocItem it;
            it.pos = peek().at;
            if (take("..")) {
                it.value = literal_value();
            }
            else {
                if (is("$") && peek2().k == T::ident) {
                    const std::string n(peek2().text);
                    error(it.pos, std::format("a field's name expected, not `${}`", n), std::format("write {}: ${}", n, n));
                    failed_ = false;   // read as it was meant
                    next();
                    it.key = n;
                    it.value = make(EK::name, next().at);
                    it.value->text = n;
                    e->items.push_back(std::move(it));
                    if (!take(",")) break;
                    continue;
                }
                it.key = field_name();
                if (!is(":") && !failed_) {
                    unexpected(std::format("`:` after the field's name `{}`", it.key));
                    break;
                }
                take(":");
                it.value = literal_value();
                for (const auto& o: e->items) {
                    if (!it.key.empty() && o.key == it.key) error(it.pos, std::format("the field `{}` is given twice", it.key));
                }
            }
            e->items.push_back(std::move(it));
            if (!take(",")) break;
        }
        expect("}");
        return e;
    }
    ExprP array(Pos at)
    {
        auto e = make(EK::array, at);
        while (!at_end() && !is("]")) {
            DocItem it;
            it.pos = peek().at;
            if (take("..")) {
                it.key = "..";
                it.value = literal_value();
            }
            else {
                // A comprehension's element is an expression of the language: known by the `for` after it.
                if (e->items.empty()) {
                    it.value = literal_value(true);
                    if (!failed_ && word("for")) {
                        ExprP x = comprehension(std::move(it.value), at);
                        expect("]");
                        return x;
                    }
                }
                else it.value = literal_value();
            }
            e->items.push_back(std::move(it));
            if (!take(",")) break;
        }
        expect("]");
        return e;
    }

    ExprP primary()
    {
        const Token t = peek();
        switch (t.k) {
            case T::integer: {
                next();
                std::string digits;
                for (char c: t.text) if (c != '_') digits += c;
                auto e = make(EK::int_, t.at);
                if (std::from_chars(digits.data(), digits.data() + digits.size(), e->i).ec != std::errc{}) {
                    e->k = EK::num;
                    e->text = digits;
                }
                return e;
            }
            case T::number: {
                next();
                auto e = make(EK::num, t.at);
                for (char c: t.text) if (c != '_') e->text += c;
                return e;
            }
            case T::quote: {
                auto e = make(EK::str, t.at);
                text(e->parts, e->args);
                return e;
            }
            case T::ident: return word_expr(t);
            case T::punct:
                if (t.text == "(") {
                    next();
                    const bool lit = std::exchange(literal_, false);
                    ExprP e = expr();
                    literal_ = lit;
                    expect(")");
                    return e;
                }
                if (t.text == "@{" || t.text == "@[") {
                    next();
                    const bool lit = std::exchange(literal_, false);
                    ExprP e = t.text == "@{" ? doc(t.at) : array(t.at);
                    literal_ = lit;
                    return e;
                }
                if (literal_ && t.text == "$" && t.end < s_.size() && ident_start(s_[t.end])) return dollar_name(t.at);
                if (literal_ && t.text == "${") {
                    ExprP e = braced(t.end);
                    braced_ = t.at;
                    return e;
                }
                break;
            default: break;
        }
        unexpected("an expression");
        return make(EK::null_, t.at);
    }

    ExprP word_expr(const Token& t)
    {
        const std::string_view w = t.text;
        if (w == "true" || w == "false") {
            next();
            auto e = make(EK::bool_, t.at);
            e->b = w == "true";
            return e;
        }
        if (w == "null") {
            next();
            return make(EK::null_, t.at);
        }
        if (w == "sql" || w == "SQL") return sql(t.at);
        if (w == "fn") {
            next();
            auto e = make(EK::fn, t.at);
            e->fn = std::make_unique<Fn>();
            e->fn->kind = FnKind::lambda;
            e->fn->pos = t.at;
            function_rest(*e->fn);
            return e;
        }
        const Token n = peek2();
        if ((w == "ask" || w == "call") && n.k == T::ident && !reserved(n.text)) {
            next();
            auto e = make(w == "ask" ? EK::ask : EK::call_actor, t.at);
            e->a = postfix(primary());
            if (e->a && e->a->k == EK::as_) {   // ask c.f() as int: the cast is of the answer
                auto cast = std::move(e->a);
                e->a = std::move(cast->a);
                cast->a = std::move(e);
                e = std::move(cast);
            }
            return e;
        }
        if (sql_forgotten(t, n)) return make(EK::null_, t.at);
        auto e = make(EK::name, t.at);
        e->text = ident("an expression");
        return e;
    }
    bool sql_forgotten(const Token& t, const Token& n)
    {
        if (std::ranges::find(SqlWords, lower(t.text)) == std::end(SqlWords)) return false;
        const bool runs_on = n.k == T::ident ? !reserved(n.text) || n.text == "not" : n.k == T::integer || n.k == T::quote || n.text == "*" || n.text == "'";
        if (!runs_on) return false;
        error(t.at, "SQL begins with the word `sql`", std::format("write `sql {} {} ..`", t.text, n.text));
        return true;
    }

    // ---- Statements

    Stmts block()
    {
        Stmts r;
        if (!expect("{")) return r;
        const Pos open = at_ - 1;
        Deeper d(*this);
        for (;;) {
            if (failed_) recover();
            if (is("}") || at_end()) break;
            auto s = statement();
            if (s && !failed_) r.push_back(std::move(s));
        }
        if (!failed_ && at_end()) error(open, "a `{` is not closed");
        else expect("}");
        return r;
    }
    static std::unique_ptr<Stmt> stmt(SK_ k, Pos at)
    {
        auto s = std::make_unique<Stmt>();
        s->k = k;
        s->pos = at;
        return s;
    }
    std::unique_ptr<Var> var(std::string_view what = "a variable's name")
    {
        auto v = std::make_unique<Var>();
        v->pos = peek().at;
        v->name = ident(what);
        return v;
    }
    std::unique_ptr<Stmt> if_rest(Pos at)
    {
        auto s = stmt(SK_::if_, at);
        s->e = expr();
        s->body = block();
        if (!failed_ && word("else")) {
            next();
            const Token t = peek();
            if (take_word("if")) s->else_.push_back(if_rest(t.at));
            else s->else_ = block();
        }
        return s;
    }

    std::unique_ptr<Stmt> statement()
    {
        const Token t = peek();
        const Token n = peek2();
        const std::string_view w = t.k == T::ident ? t.text : std::string_view();
        if (t.k == T::punct && t.text == "-" && n.text == "-") {
            error(t.at, "a statement expected, not `--`", "a comment begins with `//`");
            return nullptr;
        }
        if (w == "let") {
            next();
            auto s = stmt(SK_::let, t.at);
            s->vars.push_back(var());
            if (is(":")) {
                error(la_.at, "a variable has no type", "check the value: `let x = e as int;`");
                return s;
            }
            if (!is("=")) unexpected("`=`: a variable has a value from the start");
            take("=");
            s->e = expr();
            expect_end();
            return s;
        }
        if (w == "if") {
            next();
            return if_rest(t.at);
        }
        if (w == "while") {
            next();
            auto s = stmt(SK_::while_, t.at);
            s->e = expr();
            s->body = block();
            return s;
        }
        if (w == "for") {
            next();
            auto s = stmt(SK_::for_, t.at);
            s->vars.push_back(var());
            if (take(",")) s->vars.push_back(var());
            if (!take_word("in")) unexpected("`in`");
            s->e = expr();
            if (take("..")) {
                s->range = true;
                s->to = expr();
            }
            s->body = block();
            return s;
        }
        if (w == "match") {
            next();
            return match(t.at);
        }
        if (w == "return") {
            next();
            auto s = stmt(SK_::return_, t.at);
            if (!is(";")) s->e = expr();
            expect_end();
            return s;
        }
        if (w == "break" || w == "continue") {
            next();
            auto s = stmt(w == "break" ? SK_::break_ : SK_::continue_, t.at);
            expect_end();
            return s;
        }
        if (w == "try") {
            next();
            auto s = stmt(SK_::try_, t.at);
            s->body = block();
            if (failed_) return s;
            if (!take_word("catch")) {
                unexpected("`catch` after `try { .. }`");
                return s;
            }
            s->has_catch = true;
            if (!is("{")) s->vars.push_back(var("the error's name"));
            s->else_ = block();
            return s;
        }
        if (w == "transaction" && n.text == "{") {
            next();
            auto s = stmt(SK_::transaction, t.at);
            s->body = block();
            return s;
        }
        if (n.k == T::ident && (w == "send" || w == "do" || w == "cancel" || w == "stub")) {
            next();
            if (w == "stub") return stub(t.at);
            auto s = stmt(w == "send" ? SK_::send : w == "do" ? SK_::do_ : SK_::cancel, t.at);
            if (w == "send") {
                s->e = postfix(primary());
                if (!failed_ && s->e->k != EK::method) error(s->e->pos, "`send` takes a message", "write `send actor.event(..);`");
            }
            else {
                s->name = ident("an action's name");
                expect("(");
                while (!at_end() && !is(")")) {
                    if (w == "cancel" && word("_")) {
                        next();
                        s->args.push_back(nullptr);
                    }
                    else s->args.push_back(expr());
                    if (!take(",")) break;
                }
                expect(")");
            }
            expect_end();
            return s;
        }
        if (t.k == T::punct && t.text == "{") {
            auto s = stmt(SK_::block, t.at);
            s->body = block();
            return s;
        }
        if (t.k == T::punct && t.text == ";") {
            next();
            return nullptr;
        }
        static constexpr std::pair<std::string_view, std::string_view> foreign[] = {
            {"var", "a variable is made by `let`"}, {"const", "a constant stands in the module; here write `let`"}, {"function", "a function is `fn`"},
            {"def", "a function is `fn`"}, {"elif", "write `else if`"}, {"elsif", "write `else if`"}, {"throw", "write `fail(\"kind\", \"message\");`"},
            {"raise", "write `fail(\"kind\", \"message\");`"}, {"loop", "write `while true { .. }`"}, {"perform", "write `sql ..` or a call"}};
        for (const auto& [f, hint]: foreign) {
            if (w == f && n.k == T::ident) {
                error(t.at, std::format("`{}` begins no statement", w), std::string(hint));
                return nullptr;
            }
        }
        auto s = stmt(SK_::expr, t.at);
        s->e = expr();
        if (failed_) return s;
        if (is("=")) {
            next();
            s->k = SK_::assign;
            s->target = std::move(s->e);
            if (s->target->k == EK::index) {
                error(s->target->pos, "an array does not change in place", "make a new one: `list.push(x);`, `@[..$list, $x]`, `@[f(x) for x in list]`");
                return s;
            }
            if (s->target->k != EK::name && !(s->target->k == EK::field && s->target->a->k == EK::name)) {
                error(s->target->pos, "nothing can be assigned here", "a variable, `x = 1;`, or a field of a draft, `d.a = 1;`");
                return s;
            }
            s->e = expr();
        }
        else if ((s->e->k == EK::sql || s->e->k == EK::sql_block) && s->e->b && !is(";")) return s;   // `sql { .. }` ends as a block does
        expect_end();
        return s;
    }
    void expect_end()
    {
        if (take(";") || failed_) return;
        const Token t = peek();
        if (piece_ && t.k == T::end) return;
        if (t.k == T::ident || t.k == T::quote || t.k == T::integer || t.text == "}") {
            // A `;` forgotten: told where the statement ends.
            error(at_, std::format("`;` expected before {}", shown(t)));
            failed_ = false;   // go on: nothing was lost
            return;
        }
        unexpected("`;`");
    }

    std::unique_ptr<Stmt> stub(Pos at)
    {
        auto s = stmt(SK_::stub, at);
        s->name = ident("the service's name");
        expect("{");
        while (!at_end() && !is("}")) {
            if (!word("fn")) {
                unexpected("`fn`: a stub has the service's functions");
                break;
            }
            const Pos p = next().at;
            auto f = std::make_unique<Fn>();
            f->kind = FnKind::lambda;
            f->pos = p;
            f->name = ident("the function's name");
            function_rest(*f);
            s->fns.push_back(std::move(f));
        }
        expect("}");
        return s;
    }

    std::unique_ptr<Stmt> match(Pos at)
    {
        auto s = stmt(SK_::match, at);
        s->e = expr();
        expect("{");
        while (!failed_ && !at_end() && !is("}")) {
            Arm a;
            a.pat = pattern();
            if (take_word("if")) a.guard = expr();
            expect("=>");
            if (!failed_ && !is("{")) {
                unexpected("a block `{ .. }` after `=>`");
                break;
            }
            a.body = block();
            take(",");
            s->arms.push_back(std::move(a));
        }
        expect("}");
        return s;
    }
    std::unique_ptr<Pattern> pattern()
    {
        Deeper d(*this);
        auto p = std::make_unique<Pattern>();
        const Token t = peek();
        p->pos = t.at;
        auto rest = [&] {   // after `..`
            p->rest = true;
            if (peek().k == T::ident && !reserved(la_.text)) p->var = var();
        };
        if (take("@{")) {
            p->k = PK::doc;
            while (!at_end() && !is("}")) {
                if (take("..")) {
                    rest();
                    break;
                }
                const Pos at = peek().at;
                const bool is_name = la_.k == T::ident && !reserved(la_.text);
                std::string key = field_name();
                std::unique_ptr<Pattern> v;
                if (take(":")) v = pattern();
                else if (!is_name && !failed_) error(at, std::format("the field `{}` needs a pattern here", key), std::format("write `{}: name`", key));
                else {
                    v = std::make_unique<Pattern>();
                    v->k = PK::bind;
                    v->pos = at;
                    v->var = std::make_unique<Var>();
                    v->var->name = key;
                    v->var->pos = at;
                }
                p->fields.emplace_back(std::move(key), std::move(v));
                if (!take(",")) break;
            }
            expect("}");
        }
        else if (take("@[")) {
            p->k = PK::array;
            while (!at_end() && !is("]")) {
                if (take("..")) {
                    rest();
                    break;
                }
                p->fields.emplace_back(std::string(), pattern());
                if (!take(",")) break;
            }
            expect("]");
        }
        else if (t.k == T::ident && t.text == "_") {
            next();
            p->k = PK::any;
        }
        else if (t.k == T::ident && !reserved(t.text)) {
            p->k = PK::bind;
            p->var = var();
        }
        else {
            p->k = PK::literal;
            p->literal = unary();
            if (!failed_) {
                const EK k = p->literal->k;
                const bool ok = k == EK::null_ || k == EK::bool_ || k == EK::int_ || k == EK::num || (k == EK::str && p->literal->args.empty())
                    || (k == EK::neg && p->literal->a->k == EK::num);
                if (!ok) error(t.at, "a pattern is a name, a literal, @{..} or @[..]", "a condition stands after `if`: `x if x > 3 => { .. }`");
            }
        }
        return p;
    }

    // ---- A module's items

    bool item_follows()
    {
        const Token t = peek(), n = peek2();
        if (t.k != T::ident || n.k != T::ident) return false;
        static constexpr std::string_view words[] = {"use", "const", "schema", "fn", "task", "rules", "pub"};
        return std::ranges::find(words, t.text) != std::end(words);
    }
    std::vector<Param> params(bool typed, std::string_view what)
    {
        std::vector<Param> r;
        expect("(");
        while (!at_end() && !is(")")) {
            Param p;
            p.pos = peek().at;
            p.name = ident("a parameter's name");
            if (take(":")) p.type = type();
            else if (typed && !failed_) error(p.pos, std::format("a column of {} needs a type", what), std::format("write `{}: text`", p.name));
            if (is("=")) error(la_.at, "a parameter has no default value", "take a document, or a second function");
            for (const auto& o: r) {
                if (o.name == p.name && !failed_) error(p.pos, std::format("two parameters `{}`", p.name));
            }
            r.push_back(std::move(p));
            if (!take(",")) break;
        }
        expect(")");
        return r;
    }
    static void param_vars(Fn& f)
    {
        for (const auto& p: f.params) {
            auto v = std::make_unique<Var>();
            v->name = p.name;
            v->pos = p.pos;
            f.vars.push_back(std::move(v));
        }
    }
    void function_rest(Fn& f)
    {
        f.params = params(false, "");
        param_vars(f);
        if (take("->")) f.ret = type();
        else if (is(":")) error(la_.at, "a result's type stands after `->`", "write `fn f(a: int) -> int { .. }`");
        f.body = block();
    }

    // An item for who asks about the program: from `begin` to the last token taken.
    void noted(std::string kind, std::string name, bool pub, Pos begin, const std::vector<Param>* params = nullptr, const Type* result = nullptr)
    {
        if (failed_ || name.empty()) return;
        Item i{std::move(kind), std::move(name), pub, begin, at_, params ? int(params->size()) : -1, {}, {}};
        if (params) {
            for (const auto& p: *params) i.arguments += (i.arguments.empty() ? "" : ", ") + p.name + (p.type.given() ? ": " + type_text(p.type) : "");
        }
        if (result && result->given()) i.result = type_text(*result);
        m_->items.push_back(std::move(i));
    }

    void item()
    {
        const Pos begin = peek().at;
        const bool pub = take_word("pub");
        const Token t = peek();
        const std::string_view w = t.k == T::ident ? t.text : std::string_view();
        if (w == "use") {
            if (pub) error(t.at, "`use` has no `pub`");
            next();
            Use u;
            if (word("service") && peek2().k == T::ident && peek2().text != "as") {
                next();
                u.service = true;
            }
            u.pos = peek().at;
            u.name = dotted(u.service ? "the service's name" : "the module's name");
            u.as = take_word("as") ? ident("a name") : u.name.substr(u.name.rfind('.') + 1);
            expect(";");
            if (!failed_) m_->uses.push_back(std::move(u));
        }
        else if (w == "const") {
            next();
            auto f = std::make_unique<Fn>();
            f->kind = FnKind::constant;
            f->pub = pub;
            f->pos = peek().at;
            f->name = ident("the constant's name");
            expect("=");
            f->value = expr();
            expect(";");
            noted("const", f->name, pub, begin);
            if (!failed_) m_->consts.push_back(std::move(f));
        }
        else if (w == "schema") {
            next();
            Schema s;
            s.pub = pub;
            s.pos = peek().at;
            s.name = ident("the schema's name");
            expect("{");
            while (!at_end() && !is("}")) {
                if (take("..")) {
                    s.open = true;
                    break;
                }
                SchemaField f;
                f.pos = peek().at;
                f.name = field_name();
                expect(":");
                f.type = type();
                for (const auto& o: s.fields) {
                    if (!failed_ && o.name == f.name) error(f.pos, std::format("the field `{}` is there twice", f.name));
                }
                s.fields.push_back(std::move(f));
                if (!take(",")) break;
            }
            expect("}");
            take(";");
            noted("schema", s.name, pub, begin);
            if (!failed_) m_->schemas.push_back(std::move(s));
        }
        else if (w == "fn" || w == "task") {
            next();
            auto f = std::make_unique<Fn>();
            f->kind = w == "fn" ? FnKind::fn : FnKind::task;
            f->pub = pub;
            f->pos = peek().at;
            f->name = ident(w == "fn" ? "the function's name" : "the task's name");
            function_rest(*f);
            noted(f->kind == FnKind::fn ? "fn" : "task", f->name, pub, begin, &f->params, &f->ret);
            if (!f->name.empty()) m_->fns.push_back(std::move(f));
        }
        else if (w == "rules") {
            next();
            Rules r;
            r.pub = pub;
            r.pos = peek().at;
            r.name = ident("the rules' name");
            rules_rest(r);
            noted("rules", r.name, pub, begin, &r.params);
            if (!failed_) m_->rules.push_back(std::move(r));
        }
        else if (w == "actor") {
            next();
            actor(pub, begin);
        }
        else if (w == "test") {
            if (pub) error(t.at, "a test has no `pub`");
            next();
            auto f = std::make_unique<Fn>();
            f->kind = FnKind::test;
            f->pos = t.at;
            if (peek().k != T::quote) unexpected("the test's name in quotes");
            else f->name = plain_text();
            f->body = block();
            noted("test", f->name, false, begin);
            m_->tests.push_back(std::move(f));
        }
        else if (w == "module") {
            error(t.at, "a text has one module");
        }
        else {
            unexpected("`use`, `const`, `schema`, `fn`, `task`, `rules`, `actor` or `test`");
        }
    }
    void rules_rest(Rules& r)
    {
        if (is("(")) r.params = params(false, "");
        if (!is("{")) {
            unexpected("`{`");
            return;
        }
        r.text = rules_piece(la_.at);
    }

    static Type copy(const Type& t)
    {
        Type r;
        r.name = t.name;
        r.opt = t.opt;
        r.pos = t.pos;
        if (t.elem) r.elem = std::make_unique<Type>(copy(*t.elem));
        return r;
    }
    // What the rules are to know of it, after its columns.
    void relation_words(Rel& r)
    {
        struct Word {
            std::string_view is;
            Rel::Kind of;
            bool Rel::* to;
        };
        static constexpr Word words[] = {{"open", Rel::state, &Rel::open}, {"dated", Rel::state, &Rel::dated}, {"said", Rel::event, &Rel::said}};
        static constexpr std::string_view derived[] = {"key", "circular", "least", "greatest", "demand"};
        while (!failed_ && peek().k == T::ident) {
            const Token t = peek();
            const auto w = std::ranges::find(words, t.text, &Word::is);
            const char* const what = r.kind == Rel::event ? "an event" : r.kind == Rel::state ? "a state" : "a timer";
            if (w == std::end(words)) {
                if (std::ranges::contains(derived, t.text)) error(t.at, std::format("`{}` is for a relation that rules derive, and `{}` is {}", t.text, r.name, what), std::format("in the rules: `.decl name(..) {} ..`", t.text));
                return;                   // a `;` is missing
            }
            next();
            if (w->of != r.kind) error(t.at, std::format("`{}` is {}, and `{}` is for {}", r.name, what, w->is, w->of == Rel::event ? "an event" : "a state"));
            else if (std::exchange(r.*(w->to), true)) error(t.at, std::format("`{}` is there already", w->is));
        }
    }

    void actor(bool pub, Pos begin)
    {
        Actor a;
        a.pub = pub;
        a.pos = peek().at;
        a.name = ident("the actor's name");
        const int no = int(m_->actors.size());
        const Pos open = peek().at;
        if (!expect("{")) return;
        for (;;) {
            if (failed_) recover();
            if (is("}") || at_end()) break;
            const Pos from = peek().at;
            const bool p = take_word("pub");
            const Token t = peek();
            const std::string_view w = t.k == T::ident ? t.text : std::string_view();
            if (w == "event" || w == "state" || w == "timer") {
                next();
                Rel r;
                r.kind = w == "event" ? Rel::event : w == "state" ? Rel::state : Rel::timer;
                r.pub = p;
                r.pos = peek().at;
                r.name = ident("a name");
                r.cols = params(true, w == "event" ? "an event" : w == "state" ? "a state" : "a timer");
                relation_words(r);
                expect(";");
                if (p && w == "timer" && !failed_) error(t.at, "a timer has no `pub`: nobody outside sets it");
                if (failed_) continue;
                std::optional<Rel> denied;
                if (r.open) {
                    denied.emplace();
                    denied->kind = Rel::state;
                    denied->name = "not_" + r.name;
                    denied->pub = r.pub;
                    denied->pos = r.pos;
                    for (const auto& c: r.cols) denied->cols.push_back({c.name, copy(c.type), c.pos});
                    denied->denies = true;
                }
                a.rels.push_back(std::move(r));
                if (denied) a.rels.push_back(std::move(*denied));
            }
            else if (w == "rules") {
                next();
                Rules r;
                r.pos = t.at;
                rules_rest(r);
                if (p && !failed_) error(t.at, "an actor's rules have no `pub`");
                noted("rules", a.name + ".rules", false, from);
                if (!failed_) a.rules.push_back(std::move(r));
            }
            else if (w == "on" || w == "do" || w == "fn") {
                next();
                auto f = std::make_unique<Fn>();
                f->actor = no;
                f->pos = peek().at;
                f->pub = p;
                if (p && w != "fn") {
                    error(t.at, w == "do" ? "an action has no `pub`: only the actor orders it" : "a handler has no `pub`; the event may have one");
                    continue;
                }
                f->name = ident(w == "fn" ? "the function's name" : w == "do" ? "the action's name" : "the event's name");
                if (w == "on") {
                    f->kind = FnKind::on;
                    f->event = f->name;
                    if (take(".")) f->outcome = ident("`failed` or `unknown`");
                    f->params = params(false, "");
                    param_vars(*f);
                    f->body = block();
                    noted("on", a.name + ".on " + f->event + (f->outcome.empty() ? "" : "." + f->outcome), false, from, &f->params);
                    a.handlers.push_back(std::move(f));
                }
                else if (w == "do") {
                    f->kind = FnKind::action;
                    f->params = params(true, "an action");
                    param_vars(*f);
                    if (take_word("once")) f->once = true;
                    else if (take_word("retry")) {
                        if (peek().k != T::integer) unexpected("how many times, a number,");
                        else {
                            const Token c = next();
                            std::from_chars(c.text.data(), c.text.data() + c.text.size(), f->retry);
                        }
                    }
                    else if (!failed_) {
                        error(peek().at, "an action says whether it may run again", "write `retry 3`, or `once` if a second run would do harm");
                    }
                    if (take_word("within")) {
                        if (peek().k != T::quote) unexpected("a time as \"5 minutes\"");
                        else f->within = plain_text();
                    }
                    f->body = block();
                    noted("action", a.name + "." + f->name, false, from, &f->params);
                    a.fns.push_back(int(m_->fns.size()));
                    m_->fns.push_back(std::move(f));
                }
                else {
                    f->kind = FnKind::fn;
                    function_rest(*f);
                    noted("fn", a.name + "." + f->name, p, from, &f->params, &f->ret);
                    a.fns.push_back(int(m_->fns.size()));
                    m_->fns.push_back(std::move(f));
                }
            }
            else unexpected("`event`, `state`, `timer`, `rules`, `on`, `do` or `fn`");
        }
        if (!failed_ && at_end()) error(open, "the actor's `{` is not closed");
        else expect("}");
        noted("actor", a.name, pub, begin);
        m_->actors.push_back(std::move(a));
    }
};

}

const char* op_text(BinOp op) noexcept
{
    static constexpr const char* t[] = {"+", "-", "*", "/", "%", "||", "==", "!=", "<", "<=", ">", ">="};
    return t[size_t(op)];
}

std::string type_text(const Type& t)
{
    return (t.elem ? "[" + type_text(*t.elem) + "]" : t.name.empty() ? std::string("any") : t.name) + (t.opt ? "?" : "");
}

std::pair<uint32_t, uint32_t> line_column(std::string_view text, Pos at) noexcept
{
    uint32_t line = 1, col = 1;
    for (size_t i = 0; i < at && i < text.size(); i++) {
        if (text[i] == '\n') line++, col = 1;
        else if ((uint8_t(text[i]) & 0xC0) != 0x80) col++;
    }
    return {line, col};
}

std::string nearest(std::string_view name, const std::vector<std::string>& all)
{
    std::string best;
    size_t least = name.size() <= 3 ? 1 : name.size() / 3 + 1;
    const std::string n = lower(name);
    for (const auto& a: all) {
        const std::string b = lower(a);
        std::vector<size_t> row(b.size() + 1);
        for (size_t j = 0; j <= b.size(); j++) row[j] = j;
        for (size_t i = 1; i <= n.size(); i++) {
            size_t diag = row[0];
            row[0] = i;
            for (size_t j = 1; j <= b.size(); j++) {
                const size_t up = row[j];
                row[j] = std::min({up + 1, row[j - 1] + 1, diag + (n[i - 1] != b[j - 1])});
                diag = up;
            }
        }
        if (row[b.size()] <= least && row[b.size()] < std::max(n.size(), b.size()) && (best.empty() || row[b.size()] < least)) {
            least = row[b.size()];
            best = a;
        }
    }
    return best;
}

Parsed parse_module(std::string_view text, const DatalogLibrary* library)
{
    Parsed r;
    auto m = Parser(text, r.errors).module();
    check_module(*m, text, r.errors, library);
    std::ranges::stable_sort(r.errors, {}, &Diag::pos);
    if (r.errors.empty()) r.module = std::move(m);
    return r;
}

std::string with_items(std::string_view text, std::string_view piece, std::vector<Diag>& errors)
{
    std::vector<Diag> old_errors;
    const auto old = Parser(text, old_errors).items(true);
    const auto items = Parser(piece, errors).items(false);
    if (errors.empty() && items.empty()) errors.push_back({0, "nothing to put into the module", "a piece is `fn`, `task`, `rules`, `schema`, `const`, `test`, `use` or `actor`, whole"});
    if (!errors.empty()) return {};
    // Where the comment right before a place begins: lines of it without an empty one between.
    auto comment = [&](Pos at) {
        Pos from = at;
        for (Pos b = at; b > 0;) {
            const size_t nl = b >= 2 ? text.rfind('\n', b - 2) : std::string_view::npos;
            const Pos line = nl == std::string_view::npos ? 0 : Pos(nl + 1);
            std::string_view l = text.substr(line, b - line);
            while (!l.empty() && std::isspace(uint8_t(l[0]))) l.remove_prefix(1);
            if (!l.starts_with("//")) break;
            from = b = line;
        }
        return from;
    };
    auto of = [](const std::string& kind) { return kind == "test" ? 1 : kind == "use" ? 2 : 0; };
    struct Change {
        Pos from, to;
        std::string text;
    };
    std::vector<Change> changes;
    std::string end;
    Pos last = 0;
    for (const auto& i: items) {
        std::string_view with = piece.substr(last, i.end - last);
        while (!with.empty() && std::isspace(uint8_t(with[0]))) with.remove_prefix(1);
        last = i.end;
        const bool said = with.size() > i.end - i.begin;
        const auto it = std::ranges::find_if(old, [&](const auto& o) { return o.name == i.name && of(o.kind) == of(i.kind); });
        if (it == old.end()) end += "\n" + std::string(with) + "\n";
        else changes.push_back({said ? comment(it->begin) : it->begin, it->end, std::string(with)});
    }
    std::ranges::sort(changes, {}, &Change::from);
    std::string r;
    Pos at = 0;
    for (const auto& c: changes) {
        r += text.substr(at, c.from - at);
        r += c.text;
        at = c.to;
    }
    r += text.substr(at);
    if (!end.empty() && !r.ends_with('\n')) r += '\n';
    return r + end;
}

Parsed parse_piece(std::string_view text, const std::vector<std::string>& modules, FnKind kind)
{
    Parsed r;
    auto m = Parser(text, r.errors).piece(kind);
    // The database's modules, where the piece has no such name of its own.
    for (const auto& name: modules) {
        const std::string as = name.substr(name.rfind('.') + 1);
        const auto named = [&](const auto& of) { return std::ranges::any_of(of, [&](const auto& x) { return x.name == as; }); };
        const auto held = [&](const auto& of) { return std::ranges::any_of(of, [&](const auto& x) { return x->name == as; }); };
        if (named(m->schemas) || named(m->rules) || held(m->fns) || held(m->consts)) continue;
        if (std::ranges::any_of(m->uses, [&](const Use& u) { return u.as == as; })) continue;
        m->uses.push_back({name, as, false, 0});
    }
    check_module(*m, text, r.errors);
    std::ranges::stable_sort(r.errors, {}, &Diag::pos);
    if (r.errors.empty()) r.module = std::move(m);
    return r;
}

}
