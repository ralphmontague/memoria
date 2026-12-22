// PostgreSQL's regular expressions, ported (docs/sql-regex-design.md): a
// pattern compiled and cached, a match with the statement's interrupt polled,
// and pg_hba.conf's /regex tokens. regexp.c's SQL functions are
// lib/exec/pg_regex.cpp's.

#include "pg_regex_core.hpp"

#include <memoria/sql/regex.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/array.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

namespace memoria::sql {

Expected<void> (*poll_statement_interrupt)(Ctx* ctx) = nullptr;

}

namespace memoria::sql::pgre_raw {

namespace {
// The running regex operation's statement and its interrupt, once seen.
thread_local Ctx* tl_ctx = nullptr;
thread_local std::optional<Error> tl_interrupt;
thread_local uint32_t tl_ticks = 0;
}

void check_interrupts() noexcept
{
    if (!tl_ctx || !poll_statement_interrupt || tl_interrupt || (++tl_ticks & 255) != 0) return;
    if (auto r = poll_statement_interrupt(tl_ctx); !r) tl_interrupt = std::move(r.error());
}

bool interrupted() noexcept { return tl_interrupt.has_value(); }

// A statement suspended (StackSuspend, P6's yields): the regex operation's
// statement and interrupt are its own, kept aside while another statement of
// the thread runs (P-R1: the other's match overwrote them; the first polled
// the other's statement, and one's end left a dangling statement behind).
RegexThreadState suspend_regex_state() noexcept
{
    RegexThreadState s{tl_ctx, std::move(tl_interrupt), tl_ticks};
    tl_ctx = nullptr;
    tl_interrupt.reset();
    tl_ticks = 0;
    return s;
}

void resume_regex_state(RegexThreadState&& s) noexcept
{
    tl_ctx = s.ctx;
    tl_interrupt = std::move(s.interrupt);
    tl_ticks = s.ticks;
}

bool stack_too_deep() noexcept { return memoria::sql::stack_too_deep(); }

}

namespace memoria::sql::pgre {

thread_local uint16_t tl_collation = 0;

struct Compiled {
    pgre_raw::Regex* re{};
    std::string pattern;
    int cflags{};
    int ctype{};   // pgre_raw::Ctype
    ~Compiled() { pgre_raw::release(re); }
};

namespace {

// regexp.c's MAX_CACHED_RES, most recently used first.
constexpr size_t MaxCached = 32;
thread_local std::vector<std::shared_ptr<Compiled>> tl_cache;

// The statement for the operation's interrupt; its error, if one came.
class Watch {
public:
    explicit Watch(Ctx* ctx) noexcept: saved_(pgre_raw::tl_ctx) { pgre_raw::tl_ctx = ctx; }
    ~Watch() { pgre_raw::tl_ctx = saved_; pgre_raw::tl_interrupt.reset(); }
    std::optional<Error> take() { return std::exchange(pgre_raw::tl_interrupt, std::nullopt); }

private:
    Ctx* saved_;
};

}

void decode(std::string_view s, std::u32string& out)
{
    out.reserve(out.size() + s.size());
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        char32_t cp;
        size_t n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else { cp = c & 0x07; n = 4; }
        if (i + n > s.size()) n = s.size() - i;
        for (size_t k = 1; k < n; k++) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += n;
    }
}

Expected<std::shared_ptr<const Compiled>> compile(std::string_view pattern, int cflags, Ctx* ctx)
{
    // regc_pg_locale.c's pg_set_regex_collation: the collation's kind of classes.
    const uint16_t coll = tl_collation;
    if (coll == CollIndeterminate) [[unlikely]] {
        return sql_error_detail_hint("42P22", "could not determine which collation to use for regular expression", "",
                                     "Use the COLLATE clause to set the collation explicitly.");
    }
    const auto& cd = collation_desc(ctype_collation(coll));   // L1: the default's in the database's ctype
    if (!cd.deterministic) [[unlikely]] {
        return sql_error("0A000", "nondeterministic collations are not supported for regular expressions");
    }
    const int ctype = cd.provider == 'i' ? pgre_raw::CtypeIcu
                    : cd.casing == 's' ? pgre_raw::CtypePosix
                    : cd.casing == 'f' ? pgre_raw::CtypeUnicode
                    : pgre_raw::CtypeC;
    auto& cache = tl_cache;
    for (size_t i = 0; i < cache.size(); i++) {
        if (cache[i]->cflags == cflags && cache[i]->ctype == ctype && cache[i]->pattern == pattern) {
            if (i > 0) std::rotate(cache.begin(), cache.begin() + ptrdiff_t(i), cache.begin() + ptrdiff_t(i) + 1);
            return std::shared_ptr<const Compiled>(cache.front());
        }
    }
    std::u32string wide;
    decode(pattern, wide);
    Watch watch(ctx);
    pgre_raw::Regex* re = nullptr;
    const int rc = pgre_raw::compile(wide.data(), wide.size(), cflags, ctype, re);
    if (auto e = watch.take()) {
        pgre_raw::release(re);
        return Unexpected(std::move(*e));
    }
    if (rc != pgre_raw::OKAY) {
        return sql_error("2201B", std::format("invalid regular expression: {}", pgre_raw::error_text(rc, nullptr)));
    }
    auto c = std::make_shared<Compiled>();
    c->re = re;
    c->pattern = std::string(pattern);
    c->cflags = cflags;
    c->ctype = ctype;
    if (cache.size() >= MaxCached) cache.pop_back();
    cache.insert(cache.begin(), std::move(c));
    return std::shared_ptr<const Compiled>(cache.front());
}

Expected<bool> execute(const Compiled& re, std::u32string_view text, size_t start, std::span<Span> spans, Ctx* ctx)
{
    Watch watch(ctx);
    const int rc = pgre_raw::exec(*re.re, text.data(), text.size(), start, spans.size(), spans.data());
    if (auto e = watch.take()) return Unexpected(std::move(*e));
    if (rc != pgre_raw::OKAY && rc != pgre_raw::NOMATCH) {
        return sql_error("2201B", std::format("regular expression failed: {}", pgre_raw::error_text(rc, re.re)));
    }
    return rc == pgre_raw::OKAY;
}

size_t groups(const Compiled& re) noexcept { return pgre_raw::groups(*re.re); }

Expected<bool> matches(std::string_view text, std::string_view pattern, int cflags, Ctx* ctx)
{
    LOGOS_TRY(auto re, compile(pattern, cflags | flag::NOSUB, ctx));
    // The thread's buffer, unless a match of another statement of the thread
    // is using it (suspended in its yield, P6; P-R1: it was overwritten).
    thread_local std::u32string wide;
    thread_local bool wide_in_use = false;
    std::u32string own;
    std::u32string& buffer = wide_in_use ? own : wide;
    const bool took = !wide_in_use;
    buffer.clear();
    decode(text, buffer);
    wide_in_use = true;
    auto r = execute(*re, buffer, 0, {}, ctx);
    if (took) wide_in_use = false;
    return r;
}

}

// ---- pg_hba.conf's /regex tokens (H-R14)

namespace memoria::sql {

namespace {

struct RawRegex {
    pgre_raw::Regex* re{};
    int rc{};
    explicit RawRegex(std::string_view pattern)
    {
        std::u32string wide;
        pgre::decode(pattern, wide);
        rc = pgre_raw::compile(wide.data(), wide.size(), pgre_raw::ADVANCED, pgre_raw::CtypeC, re);
    }
    ~RawRegex() { pgre_raw::release(re); }
    RawRegex(const RawRegex&) = delete;
    RawRegex& operator=(const RawRegex&) = delete;
};

}  // namespace

std::optional<std::string> auth_regex_error(std::string_view pattern)
{
    RawRegex r(pattern);
    if (r.rc == pgre_raw::OKAY) return std::nullopt;
    return pgre_raw::error_text(r.rc, nullptr);
}

bool auth_regex_search(std::string_view pattern, std::string_view text)
{
    RawRegex r(pattern);
    if (r.rc != pgre_raw::OKAY) return false;
    std::u32string wide;
    pgre::decode(text, wide);
    return pgre_raw::exec(*r.re, wide.data(), wide.size(), 0, 0, nullptr) == pgre_raw::OKAY;
}

Expected<void> check_regex(std::string_view pattern, int cflags)
{
    LOGOS_TRY_VOID(pgre::compile(pattern, cflags));
    return {};
}

}  // namespace memoria::sql
