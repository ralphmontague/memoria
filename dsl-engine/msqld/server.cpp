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

#include "server.hpp"

#include "places.hpp"
#include "served.hpp"

#include <memoria/core/tools/uuid.hpp>
#include <memoria/deem/library.hpp>

#include <charconv>
#include <filesystem>
#include <memoria/sql/binary_codec.hpp>

#include <memoria/actors/shards.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/pgwire/messages.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/regex.hpp>
#include <memoria/sql/types.hpp>
#include <memoria/store/device/block_device.hpp>

#include <openssl/rand.h>

#include <charconv>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <format>

namespace memoria::msqld {

using sql::SK;

namespace {

// docs/oltp-single-flush-design.md, 4: an open that left the last commit of a store. The open can't tell which of the two it was.
void tell_dropped_point(const std::string& whose, const std::string& why)
{
    if (why.empty()) return;
    std::fprintf(stderr, "msqld: %s: the last commit was left when the store was opened: %s. If the server stopped while it wrote that commit, nobody was "
                         "told that it had ended. Else the commit is lost, and the disk is to be checked\n", whose.c_str(), why.c_str());
}

Unexpected sql_failure(std::string_view state, std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
}

// The SQLSTATE of a statement that a file has failed.
const char* file_state(const Error& e) noexcept { return error_code(e) == ErrorCode::OUT_OF_SPACE ? "53100" : "58030"; }

// Text from a client in the server's encoding, UTF8, with no NUL: else
// PostgreSQL's 22021 (Q-R9: NULs in a value cut an error's fields, and
// invalid bytes reached the catalog).
Expected<void> check_text(std::string_view s)
{
    const auto bad = [&](size_t i, size_t len) -> Expected<void> {
        std::string hex;
        for (size_t k = i; k < std::min(s.size(), i + std::max<size_t>(len, 1)); k++) {
            hex += std::format("{}0x{:02x}", hex.empty() ? "" : " ", uint8_t(s[k]));
        }
        return sql_failure("22021", std::format("invalid byte sequence for encoding \"UTF8\": {}", hex));
    };
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        if (c == 0) return bad(i, 1);
        if (c < 0x80) { i++; continue; }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return bad(i, 1);
        if (i + len > s.size()) return bad(i, s.size() - i);
        for (size_t k = 1; k < len; k++) {
            const uint8_t d = uint8_t(s[i + k]);
            if ((d & 0xC0) != 0x80) return bad(i, k + 1);
            cp = (cp << 6) | (d & 0x3F);
        }
        const bool overlong = (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000);
        if (overlong || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return bad(i, len);
        i += len;
    }
    return {};
}

// A startup's name as PostgreSQL keeps it (NAMEDATALEN - 1 bytes, at a
// character's start: pg_mbcliplen).
std::string clip_name(std::string s)
{
    if (s.size() <= 63) return s;
    size_t n = 63;
    while (n > 0 && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
    s.resize(n);
    return s;
}

// A statement that changes nothing a checkpoint writes.
bool reads_only(SK k)
{
    return k == SK::select || k == SK::show || k == SK::wait_for || k == SK::explain || k == SK::set || k == SK::begin || k == SK::rollback ||
           k == SK::checkpoint || k == SK::deallocate || k == SK::declare_cursor || k == SK::fetch || k == SK::close_cursor ||
           k == SK::prepare || k == SK::maintenance || k == SK::set_transaction;
}

// A text that names nextval or setval (any case): a statement that may write.
bool calls_sequence_write(std::string_view text)
{
    auto has = [&](std::string_view w) {
        for (size_t i = 0; i + w.size() <= text.size(); i++) {
            size_t j = 0;
            // ASCII letters case-blind ('_' | 0x20 is not '_').
            while (j < w.size() && (w[j] >= 'a' && w[j] <= 'z' ? (text[i + j] | 0x20) == w[j] : text[i + j] == w[j])) j++;
            if (j == w.size()) return true;
        }
        return false;
    };
    // A store of branches' functions and views (docs/sql-branches-design.md):
    // the store's, its thread's.
    return has("nextval") || has("setval") || has("memoria_") || has("reeve_")   // Reeve's runs are undone writes
        || has("changes_of");           // it takes the writer for a moment, and hears of commits where they are made
}

bool ends_transaction(SK k) { return k == SK::commit || k == SK::rollback; }

// The session's settings only: run without the transaction lock, as
// PostgreSQL's SET and SHOW wait for no one's.
// LISTEN, UNLISTEN, NOTIFY write nothing to the store: outside a transaction
// block they run beside another session's transaction (docs/sql-notify-design.md).
bool lock_free(SK k)
{
    return k == SK::set || k == SK::show || k == SK::wait_for || k == SK::deallocate || k == SK::listen || k == SK::unlisten || k == SK::notify;
}

// lock_timeout's text: a number with an optional unit (ms by default), as
// PostgreSQL's (us, ms, s, min, h, d; a fraction rounded up to a
// millisecond; Q-R16: '0.3s' was the default, 'us' milliseconds).
std::chrono::milliseconds parse_ms(std::string_view t, std::chrono::milliseconds dflt)
{
    double n = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), n);
    if (ec != std::errc{} || !(n > 0)) return dflt;
    std::string_view unit(p, size_t(t.data() + t.size() - p));
    while (!unit.empty() && unit[0] == ' ') unit.remove_prefix(1);
    double ms = n;
    if (unit == "us") ms = n / 1000;
    else if (unit == "ms" || unit.empty()) ms = n;
    else if (unit == "s") ms = n * 1000;
    else if (unit == "min") ms = n * 60000;
    else if (unit == "h") ms = n * 3600000;
    else if (unit == "d") ms = n * 86400000;
    else return dflt;
    return std::chrono::milliseconds(int64_t(std::min(std::ceil(ms), 2147483647.0)));
}

int32_t random_key()
{
    int32_t k = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char*>(&k), sizeof k) != 1) k = int32_t(std::chrono::steady_clock::now().time_since_epoch().count());
    return k;
}

// The startup's `options`: "-c name=value" and "--name=value", space-separated
// (a backslash escapes the next character).
std::vector<std::pair<std::string, std::string>> parse_options(std::string_view text)
{
    std::vector<std::string> words;
    std::string cur;
    bool any = false;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            cur += text[++i];
            any = true;
        }
        else if (c == ' ' || c == '\t') {
            if (any) words.push_back(std::exchange(cur, {}));
            any = false;
        }
        else {
            cur += c;
            any = true;
        }
    }
    if (any) words.push_back(cur);
    std::vector<std::pair<std::string, std::string>> r;
    auto add = [&](std::string_view kv) {
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos) return;
        std::string k(kv.substr(0, eq));
        for (auto& ch: k) ch = ch == '-' ? '_' : ch;
        r.emplace_back(std::move(k), std::string(kv.substr(eq + 1)));
    };
    for (size_t i = 0; i < words.size(); i++) {
        const auto& w = words[i];
        if (w == "-c" && i + 1 < words.size()) add(words[++i]);
        else if (w.starts_with("-c")) add(std::string_view(w).substr(2));
        else if (w.starts_with("--")) add(std::string_view(w).substr(2));
    }
    return r;
}

}

// ---- a connection

// P5c: a place among the statements a thread runs at once, taken in arrival
// order, held for the statement's run.
class Admission {
public:
    // A cancel or the server's stop ends the wait (P-R1: it waited for the
    // place): the statement starts beyond the cap and fails at once with its
    // interrupt (57014) or the stop (57P01), its ticket handed on.
    Admission(Server& srv, int cpu, const sql::Interrupt& interrupt): srv_(srv), w_(srv.workers_[size_t(cpu)]), cap_(srv.options_.max_active)
    {
        std::unique_lock lk(w_.mutex);
        const uint64_t ticket = w_.next_ticket++;
        auto ended = [&] { return interrupt.requested() || srv.stopping_.load(); };
        const auto room = [&] { return w_.serving == ticket && w_.returning == 0 && w_.running.load(std::memory_order_relaxed) < cap_; };
        if (!room()) {
            w_.queued.fetch_add(1, std::memory_order_relaxed);
            w_.cv.wait(lk, [&] {
                return ended() || room();
            });
            w_.queued.fetch_sub(1, std::memory_order_relaxed);
        }
        if (w_.serving == ticket) {
            w_.serving++;
        }
        else {
            // Left the queue before its turn: its ticket is skipped when reached.
            w_.skipped.insert(ticket);
        }
        while (w_.skipped.erase(w_.serving)) w_.serving++;
        w_.running.fetch_add(1, std::memory_order_relaxed);
        w_.cv.notify_all();   // the next ticket may start too
    }
    ~Admission() { leave(); }
    // While its statement waits for something outside (docs/reeve-services-design.md,
    // "Places for actions"), and when that is there: before those who have not begun.
    void leave()
    {
        std::unique_lock lk(w_.mutex);
        w_.running.fetch_sub(1, std::memory_order_relaxed);
        w_.cv.notify_all();
    }
    void come_back(const sql::Interrupt& interrupt)
    {
        std::unique_lock lk(w_.mutex);
        w_.returning++;
        w_.cv.wait(lk, [&] { return interrupt.requested() || srv_.stopping_.load() || w_.running.load(std::memory_order_relaxed) < cap_; });
        w_.returning--;
        w_.running.fetch_add(1, std::memory_order_relaxed);
        w_.cv.notify_all();
    }
    Admission(const Admission&) = delete;
    Admission& operator=(const Admission&) = delete;

private:
    Server& srv_;
    Server::Worker& w_;
    int cap_;
};

class Session {
public:
    // Its database is chosen at the startup (docs/msqld-databases-design.md,
    // D4), its own session of it made then (P1 step 3,
    // docs/msqld-parallelism-design.md): its settings, prepared statements,
    // cursors and temporary schema are its database's, never swapped.
    Session(Server& srv, std::unique_ptr<http::TcpStream> tcp):
        srv_(srv), io_(std::move(tcp)), cpu_(reactor::engine().cpu()),
        fibers_(size_t(reactor::engine().cpu_num())), exec_cpu_(cpu_) {}
    // Its database (none before the startup chose it).
    const std::shared_ptr<Hosted>& host() const noexcept { return host_; }
    void run();
    void abort() noexcept
    {
        if (io_) io_->abort();
    }
    bool closing() const noexcept { return closing_; }

    // The server stopping: PostgreSQL's FATAL to a session idle. One waiting
    // or running is cancelled by the caller after this; its statement's error
    // becomes the FATAL (error(): stopping_ or terminating_), written by its
    // own fiber (X-R3: written here, on the session's thread, while its
    // statement ran on another, two threads wrote its output).
    void goodbye()
    {
        if (idle) fatal("57P01", ends_why());
    }
    std::string ends_why_;      // of terminate(); empty: PostgreSQL's words
    std::string_view ends_why() const noexcept
    {
        return ends_why_.empty() ? std::string_view("terminating connection due to administrator command") : ends_why_;
    }
    // pg_terminate_backend (P-R10): the stop's goodbye to this session alone,
    // on its thread. Idle: the FATAL now; running or waiting: its statement
    // cancelled, the FATAL in its place.
    void terminate(const std::string& why)
    {
        if (!terminating_) ends_why_ = why;
        terminating_ = true;
        goodbye();
        cancel_running();
        // Blocked writing to a client that does not read (a streamed result,
        // docs/sql-streaming-results.md): its cancel is seen at the next row,
        // which never comes; the connection closed, the write fails and the
        // session ends (X-R2; PostgreSQL's ProcessClientWriteInterrupt).
        if (closing_ || writing_) abort();
    }

    int32_t pid{}, key{};
    bool cancel_requested{};
    // In a transaction (or a statement's span): acquire() to release().
    // Nothing is held by the server: the store's writer is waited for by the
    // statement that writes (P4; CC8: the memory store's too), readers do
    // not wait.
    bool held{};
    // A cancel of a statement running (it may wait for the writer).
    // Its client gone while a statement runs (or waits): cancelled, as by
    // CancelRequest; its error's write then fails, the session ends.
    void check_client()
    {
        if (idle || ending_ || closing_ || !io_ || !io_->tcp().peer_gone()) return;
        cancel_running();
    }
    // Reading the client's next bytes, no statement of its runs, on this thread or another.
    void drop_unused_plans()
    {
        if (idle && !ending_ && !closing_ && db_) db_->drop_unused_plans();
    }
    void cancel_running()
    {
        if (idle || !interrupt_) return;
        interrupt_->request();
        // A wait for a place on its thread ends too (P5c).
        srv_.workers_[size_t(cpu_)].cv.notify_all();
    }
    std::atomic<bool> idle{};   // reading the client's next bytes: nothing of ours being written
    std::atomic<bool> terminating_{};   // pg_terminate_backend's (P-R10)
    bool writing_{};                     // in flush()'s write (X-R2), on the session's thread
    int cpu() const noexcept { return cpu_; }
    // A copy of the session's settings made at the startup: its entry in the
    // registry of sessions (notifications, pg_stat_activity), shared with
    // the database's.
    sql::Database::Settings entry;
    // A setting's value as set (none: not set).
    std::optional<std::string> setting(std::string_view name) const
    {
        const auto s = db_->settings();
        if (auto it = s.values.find(std::string(name)); it != s.values.end()) return it->second;
        return std::nullopt;
    }

private:
    struct Prep {
        std::string text;
        bool empty{};
        SK kind{};
        std::string target;               // DEALLOCATE's name (empty: ALL)
        std::optional<sql::Statement> st;
        std::vector<uint32_t> declared;   // Parse's parameter types (0: unspecified)
    };
    struct Portal {
        std::shared_ptr<Prep> prep;       // the statement it runs: its own when another portal ran origin's (Q-R9)
        std::vector<int16_t> formats;     // Bind's result formats
        bool started{}, done{};
        std::shared_ptr<Prep> origin;     // the session's statement it was bound of
        bool suspended{};                 // a PortalSuspended sent: CommandComplete counts the last Execute's rows
        // Its statement reset when the portal goes (Close, a Bind over it, the
        // transaction's or the batch's end): a suspended portal's query is a
        // suspended fiber (docs/session-store-design.md 7.3.3), drained by the
        // session's next statement unless stopped.
        std::shared_ptr<void> ends;
    };

    // I/O
    Expected<bool> fill();
    Expected<void> flush();
    // The next message (the untyped first ones before startup), or nothing at
    // the connection's end.
    // `max_len`, `types`: FrameBuffer::next's (a state's bounds; Q-R9).
    Expected<std::optional<pgwire::Frame>> next(bool untyped = false, size_t max_len = pgwire::MaxMessage,
                                                std::string_view types = {});

    Expected<bool> startup();
    Expected<bool> authenticate(const std::string& user, const std::optional<sql::Database::LoginRole>& role,
                                const std::string& dbname);
    // CL6: a cleartext password (pg_hba.conf's `password`) checked against `known`.
    Expected<bool> authenticate_cleartext(const std::string& user, const std::optional<pgwire::ScramVerifier>& known);
    void fatal(std::string_view state, std::string_view message);
    void fatal_detail(std::string_view state, std::string_view message, std::string_view detail);
    void error(const Error& e);
    void error(std::string_view state, std::string_view message);

    // The transaction lock (one writing transaction at a time, until P4).
    Expected<void> enter();
    // ReadyForQuery; the lock released when no transaction is open.
    Expected<void> ready();

    Expected<void> simple_query(std::string_view text);
    // COPY's protocol (docs/sql-copy-design.md): CopyIn/OutResponse and the
    // statement's streams over CopyData before its run; CopyDone after.
    Expected<void> copy_start(sql::Statement& st);
    void copy_end(const sql::Statement& st);
    Expected<void> parse(std::string_view body);
    Expected<void> bind(std::string_view body);
    Expected<void> describe(std::string_view body);
    Expected<void> execute(std::string_view body);
    Expected<void> close(std::string_view body);
    Expected<void> sync();
    // DEALLOCATE name | ALL: the session's named statements and their
    // portals dropped (ALL: not the unnamed one, PostgreSQL's); its tag.
    Expected<std::string> deallocate(const std::string& name);
    // The named statement: Parse's, or PREPARE's (the engine's, one namespace
    // with Parse's, PostgreSQL's); none: null.
    std::shared_ptr<Prep> find_statement(const std::string& name);
    // A statement and its portals dropped (Close's, DEALLOCATE's).
    std::map<std::string, std::shared_ptr<Prep>>::iterator drop_statement(std::map<std::string, std::shared_ptr<Prep>>::iterator it);
    // DISCARD ALL's part of the protocol's (Q-R26: kept): its named statements
    // and its portals, the running one (`keep`) apart.
    void discard_protocol(const Portal* keep);

    // An implicit transaction around a Query's statements and an extended
    // batch's (PostgreSQL's): opened before a statement when none is open.
    Expected<void> before_statement(SK kind, bool& skip);
    Expected<void> end_implicit(bool commit);
    void after_statement(SK kind, const std::vector<std::pair<std::string, std::string>>* before);

    void row_description(const sql::Statement& st, const std::vector<int16_t>& formats);
    // The statement's notices (S2 of docs/sql-session-messages-design.md), as
    // client_min_messages lets through.
    void send_notices(const sql::Statement& st);
    // Notifications for this session (another's commit): sent now when it is
    // idle outside a transaction, else before its next ReadyForQuery.
    void notify_idle();
    // The fiber that writes them (Q-R26: the notifier's fiber wrote them,
    // blocking its statement on a client that does not read, and the session
    // could end under that write): one at a time, the session's end waits for it.
    void notifier();
    bool notify_wanted_{}, notifier_running_{};
    std::atomic<bool> ending_{};   // read by check_client() on the server's thread (X-R3)
    // Its notifications received, as NotificationResponses into `out`.
    void put_notifications(std::string& out);
    fibers::mutex write_mutex_;   // the socket's writes: the session's and notify_idle's
    // A step of the statement; its notices sent before its error (PostgreSQL's:
    // a NOTICE raised before the ERROR reaches the client first).
    Expected<bool> step(sql::Statement& st);
    Expected<int64_t> stream_rows(sql::Statement& st, const std::vector<int16_t>& formats);
    Expected<void> data_row(const sql::Statement& st, const std::vector<int16_t>& formats);
    bool returns_rows(const Prep& p) const { return !p.empty && p.st && p.st->returns_rows(); }

    Server& srv_;
    std::shared_ptr<Hosted> host_;
    std::optional<sql::Database> db_;
    // Its interrupt, for this thread: a memory store's session is made and ended on the
    // home one, and a cancel (a stop's) may come meanwhile. None: there is none yet, or no more.
    std::shared_ptr<sql::Interrupt> interrupt_;
    // Of its statement that runs on its own thread, while it does.
    Admission* place_{};
    bool listening_{};                   // the statement that runs is changes_of
    // `db_` is a new one.
    void made()
    {
        interrupt_ = db_->interrupt();
        db_->set_waiting([this](bool waits) {
            // changes_of has given all it has: the client gets it now. One that is gone is seen by check_client().
            if (waits && listening_ && !out_.empty() && !flush()) interrupt_->request();
            if (!place_ || reactor::engine().cpu() != cpu_) return;
            if (waits) place_->leave();
            else place_->come_back(*interrupt_);
        });
    }
    std::unique_ptr<http::Stream> io_;
    // P3.2 (docs/msqld-parallelism-design.md): the session's thread, its
    // socket's. A message it does not run there (a write, a transaction's)
    // runs on the database's thread (home), its socket's reads and writes
    // done here still (io()).
    const int cpu_;
    // The session alive: a notification's wake from another thread is posted
    // here and checks it (the session ends on this thread).
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    // A Query's statements parsed when its thread was chosen.
    std::optional<std::vector<sql::StmtP>> parsed_;
    Expected<bool> message(const pgwire::Frame& f);
    bool runs_here(const pgwire::Frame& f);
    // `fn` on the database's thread, this fiber waiting; here when it is that
    // thread. It runs on the session's fiber there (made at the first use):
    // a transaction's writer is its fiber's (the store checks it), and the
    // engine's recursion wants a statement's stack.
    template <typename Fn> auto at_home(Fn&& fn) -> decltype(fn());
    struct HomeFiber {
        fibers::mutex mutex;
        fibers::condition_variable cv;
        std::function<void()> task;   // the next to run; empty: none
        bool done{}, stop{};
        fibers::fiber fiber;
    };
    // The session's fibers on other threads, by thread (the home one's, and
    // those it runs reads on when its own thread is busy, P5d): each made,
    // used and ended on its thread.
    std::vector<std::unique_ptr<HomeFiber>> fibers_;
    void end_home();
    // `fn` on `cpu` (inline on it), on the session's fiber there.
    template <typename Fn> auto at(int cpu, Fn&& fn) -> decltype(fn());
    // P5d: the thread its reads run on (its own unless that is busy), and
    // the rebalancing epoch it last looked at.
    int exec_cpu_;
    uint64_t seen_epoch_{~0ull};
    int read_cpu();
    bool portal_open() const noexcept
    {
        for (const auto& [name, p]: portals_) {
            if (p.started && !p.done) return true;
        }
        return false;
    }
    // `fn` on the session's thread (its socket's).
    template <typename Fn> auto io(Fn&& fn) -> decltype(fn());
    pgwire::FrameBuffer in_;
    // The text of the statement an error is reported for and its offset there
    // (ErrorResponse's P, docs/sql-session-messages-design.md S1); empty: none.
    std::string_view err_text_;
    size_t err_offset_ = 0;
    std::string parse_text_;   // the last Parse's query (err_text_ while its errors are reported)
    std::string out_;
    std::string copy_chunk_;   // a COPY FROM STDIN's CopyData, until the next
    std::string user_;
    // H-R13: its login counted by the server until it ends.
    struct LoginSlot {
        Server& srv;
        std::string db, user;
        ~LoginSlot() { srv.release_login(db, user); }
    };
    std::unique_ptr<LoginSlot> login_slot_;
    bool ssl_{};   // the connection's TLS (pg_hba.conf's hostssl, CL6)
    std::map<std::string, std::shared_ptr<Prep>> preps_;
    std::map<std::string, Portal> portals_;
    bool implicit_{};          // the open transaction is an implicit one
    bool ignore_till_sync_{};  // an extended batch failed: its messages to Sync dropped
    // A FATAL sent: nothing more goes out, the session ends (Q-R21: an ERROR
    // and ReadyForQuery followed it).
    std::atomic<bool> closing_{};   // read by check_client() on the server's thread (X-R3)
    bool extended_{};          // an extended batch since the last Sync
    // The parameters the client was told (ParameterStatus): any change sent
    // before the next ReadyForQuery (Q-R27: only a SET's and a DISCARD's were,
    // not a ROLLBACK's, a set_config's, a SET LOCAL's end).
    std::vector<std::pair<std::string, std::string>> reported_;
    void report_changes();
    // memoria_checkout's branch taken (BR2): the session goes on in that
    // branch's database, its settings with it.
    void checkout();
    // An extended batch's settings-only statements run beside another's
    // transaction: their implicit block opened, the settings before it (put
    // back when the batch fails, Q-R27).
    struct SettingsSnapshot {
        std::map<std::string, std::string> values;
        std::vector<std::string> search_path;
    };
    std::optional<SettingsSnapshot> batch_snapshot_;
    SettingsSnapshot snapshot() const
    {
        auto s = db_->settings();
        return {std::move(s.values), std::move(s.search_path)};
    }
    void restore(const SettingsSnapshot& s);
};

template <typename Fn>
auto Session::at_home(Fn&& fn) -> decltype(fn())
{
    return at(host_->home, std::forward<Fn>(fn));
}

template <typename Fn>
auto Session::at(int cpu, Fn&& fn) -> decltype(fn())
{
    using R = decltype(fn());
    if (reactor::engine().cpu() == cpu) return fn();
    // A session's committed snapshot, kept between its statements, is of its
    // thread's read context: let go on that thread, before the statement
    // goes and after it ran there (P-R2: one taken on a thread and dropped on
    // another, or read there, used fiber primitives of another scheduler:
    // abort). Not in a transaction (all of it on the home thread) nor with a
    // portal open (its rows read from it; it ends on the thread that opened it).
    auto let_go = [&] {
        if (!db_) return;
        // SS6c: a suspended query's fiber is this thread's: settled here (an
        // open portal's drained, its rows read here later).
        db_->settle_rows(portal_open());
        if (!portal_open()) db_->release_view();
    };
    let_go();
    return reactor::engine().run_at(cpu, [&]() -> R {
        auto& slot = fibers_[size_t(cpu)];
        if (!slot) {
            slot = std::make_unique<HomeFiber>();
            slot->fiber = fibers::fiber(fibers::attributes{"msqld session (away)", 8u << 20}, [h = slot.get()] {
                std::unique_lock lk(h->mutex);
                while (true) {
                    h->cv.wait(lk, [&] { return h->stop || h->task; });
                    if (!h->task) return;
                    auto t = std::move(h->task);
                    h->task = {};
                    lk.unlock();
                    t();
                    lk.lock();
                    h->done = true;
                    h->cv.notify_all();
                }
            });
        }
        std::optional<R> r;
        auto& h = *slot;
        std::unique_lock lk(h.mutex);
        h.done = false;
        h.task = [&] { r.emplace(fn()); let_go(); };
        h.cv.notify_all();
        h.cv.wait(lk, [&] { return h.done; });
        return std::move(*r);
    });
}

int Session::read_cpu()
{
    const uint64_t epoch = srv_.workers_[size_t(cpu_)].epoch.load(std::memory_order_relaxed);
    if (epoch == seen_epoch_) return exec_cpu_;
    seen_epoch_ = epoch;
    exec_cpu_ = srv_.rebalance(cpu_, exec_cpu_);
    return exec_cpu_;
}

void Session::end_home()
{
    for (int cpu = 0; cpu < int(fibers_.size()); cpu++) {
        if (cpu == cpu_) continue;
        reactor::engine().run_at_v(cpu, [this, cpu] {
            auto& slot = fibers_[size_t(cpu)];
            if (!slot) return;
            {
                std::lock_guard lk(slot->mutex);
                slot->stop = true;
            }
            slot->cv.notify_all();
            if (auto j = slot->fiber.join(); !j) std::cerr << "msqld: a session's fiber on CPU " << cpu << " ended with " << to_string(j.error()) << "\n";
            slot.reset();
        });
    }
}

template <typename Fn>
auto Session::io(Fn&& fn) -> decltype(fn())
{
    if (reactor::engine().cpu() == cpu_) return fn();
    return reactor::engine().run_at(cpu_, std::forward<Fn>(fn));
}

Expected<bool> Session::fill()
{
    if (reactor::engine().cpu() != cpu_) return io([&] { return fill(); });
    uint8_t buf[16384];
    idle = true;
    struct Idle {
        std::atomic<bool>& f;
        ~Idle() { f = false; }
    } idle_guard{idle};
    // A NOTIFY of another thread whose wake ran while the session was busy
    // after its ReadyForQuery: sent now (it waited for the next statement).
    if (entry.has_notifications()) notify_idle();
    LOGOS_TRY(size_t n, io_->read(buf, sizeof buf));
    if (n == 0) return false;
    in_.feed(std::string_view(reinterpret_cast<const char*>(buf), n));
    return true;
}

void Session::put_notifications(std::string& out)
{
    for (const auto& n: entry.take_notifications()) pgwire::notification_response(out, n.pid, n.channel, n.payload);
}

void Session::notify_idle()
{
    // Another thread's NOTIFY: posted to the session's (P3.2).
    if (reactor::engine().cpu() != cpu_) {
        reactor::engine().run_at_async(cpu_, [w = std::weak_ptr<bool>(alive_), this] {
            if (w.lock()) notify_idle();
        });
        return;
    }
    // In a transaction (holding the database): at its end, PostgreSQL's.
    if (!idle || held || !io_ || ending_) return;
    notify_wanted_ = true;
    if (notifier_running_) return;
    notifier_running_ = true;
    // Posted: the notifying statement goes on, no fiber switch inside it.
    fibers::fiber(fibers::launch::post, [this] { notifier(); }).detach();
}

void Session::notifier()
{
    while (notify_wanted_ && !ending_) {
        notify_wanted_ = false;
        // Busy again: its ReadyForQuery sends them.
        if (!idle || held) break;
        std::string out;
        put_notifications(out);
        if (out.empty()) continue;
        std::lock_guard lk(write_mutex_);
        if (!io_->write(reinterpret_cast<const uint8_t*>(out.data()), out.size()) || !io_->flush()) break;
    }
    notifier_running_ = false;
}

Expected<void> Session::flush()
{
    if (out_.empty()) return {};
    if (reactor::engine().cpu() != cpu_) return io([&] { return flush(); });
    std::lock_guard lk(write_mutex_);
    struct Writing {
        bool& on;
        explicit Writing(bool& o): on(o) { on = true; }
        ~Writing() { on = false; }
    } writing{writing_};
    LOGOS_TRY_VOID(io_->write(reinterpret_cast<const uint8_t*>(out_.data()), out_.size()));
    out_.clear();
    return io_->flush();
}

constexpr size_t AuthMessageMax = 65535;

Expected<std::optional<pgwire::Frame>> Session::next(bool untyped, size_t max_len, std::string_view types)
{
    while (true) {
        auto f = untyped ? in_.next_untyped() : in_.next(max_len, types, true);   // a client's: its per-type limits (X-R6)
        if (f) return f;
        if (!in_.error().empty()) {
            fatal("08P01", in_.error());
            return std::optional<pgwire::Frame>();
        }
        LOGOS_TRY(bool more, fill());
        if (!more) return std::optional<pgwire::Frame>();
    }
}

void Session::fatal(std::string_view state, std::string_view message)
{
    if (closing_) return;
    pgwire::error_response(out_, pgwire::error_fields("FATAL", state, message));
    (void)flush();
    closing_ = true;
}

void Session::fatal_detail(std::string_view state, std::string_view message, std::string_view detail)
{
    if (closing_) return;
    pgwire::error_response(out_, pgwire::error_fields("FATAL", state, message, detail));
    (void)flush();
    closing_ = true;
}

void Session::error(std::string_view state, std::string_view message)
{
    if (closing_) return;
    pgwire::error_response(out_, pgwire::error_fields("ERROR", state, message));
}

void Session::error(const Error& e)
{
    if (closing_) return;
    // A statement the server's stop or pg_terminate_backend cancelled, a
    // session's pg_terminate_backend of itself: PostgreSQL's FATAL.
    if (((srv_.stopping_ || terminating_) && sql::sqlstate(e) == "57014") || sql::sqlstate(e) == "57P01") {
        fatal("57P01", ends_why());
        return;
    }
    auto n = pgwire::error_fields("ERROR", sql::sqlstate(e), sql::sql_message(e));
    // Who runs the server hears of a disk that fails, not its clients alone.
    if (const auto state = sql::sqlstate(e); (state == "58030" || state == "XX001") && host_) [[unlikely]] srv_.tell_disk(host_->name, e);
    if (auto d = sql::sql_detail(e); !d.empty()) n.set('D', std::move(d));
    if (auto h = sql::sql_hint(e); !h.empty()) n.set('H', std::move(h));
    if (auto q = sql::sql_internal_query(e); !q.empty()) {
        n.set('p', std::to_string(sql::sql_internal_position(e)));
        n.set('q', std::move(q));
    }
    if (auto c = sql::sql_context(e); !c.empty()) n.set('W', std::move(c));
    for (char f: {'s', 't', 'c', 'd', 'n'}) {   // F14: the object's fields
        if (auto v = sql::sql_error_object(e, f); !v.empty()) n.set(f, std::move(v));
    }
    // PostgreSQL's routine of a re-planned statement whose result changed:
    // the drivers (pgjdbc, asyncpg) prepare their cached statement again on
    // it (Q-R19: without it every later run failed).
    if (sql::sqlstate(e) == "0A000" && sql::sql_message(e) == "cached plan must not change result type") {
        n.set('R', "RevalidateCachedQuery");
    }
    if (const int p = sql::pg_error_position(e, err_text_, err_offset_); p > 0 && !err_text_.empty()) {
        n.set('P', std::to_string(p));
    }
    err_text_ = {};
    pgwire::error_response(out_, n);
}

// One message of the client's; false: the session ends.
Expected<bool> Session::message(const pgwire::Frame& f)
{
    const char type = f.type;
    switch (type) {
        case 'Q': {
            pgwire::Reader rd(f.body);
            auto text = std::string(rd.str());
            if (!rd.done()) {
                // PostgreSQL's: an ERROR, the session goes on (Q-R9).
                error("08P01", "invalid message format");
                if (held) db_->fail_transaction();
                LOGOS_TRY_VOID(ready());
                break;
            }
            LOGOS_TRY_VOID(simple_query(text));
            break;
        }
        case 'P': case 'B': case 'D': case 'E': case 'C': {
            extended_ = true;
            const std::string body(f.body);
            Expected<void> step = type == 'P' ? parse(body)
                                : type == 'B' ? bind(body)
                                : type == 'D' ? describe(body)
                                : type == 'E' ? execute(body)
                                              : close(body);
            if (!step) {
                error(step.error());
                ignore_till_sync_ = true;
                // Any error in a transaction aborts it (Q-R5).
                if (held) db_->fail_transaction();
                // PostgreSQL's: the error goes out at once; a Flush after
                // it is dropped with the batch's other messages, and a
                // client waiting on that Flush (asyncpg's prepare) waits
                // for this.
                LOGOS_TRY_VOID(flush());
            }
            if (out_.size() > 65536) {
                LOGOS_TRY_VOID(flush());
            }
            break;
        }
        case 'S': {
            LOGOS_TRY_VOID(sync());
            break;
        }
        case 'H': {
            LOGOS_TRY_VOID(flush());
            break;
        }
        case 'X': return false;
        case 'F': {
            error("0A000", "function calls of the protocol are not supported");
            LOGOS_TRY_VOID(ready());
            break;
        }
        case 'd': case 'c': case 'f':
            break;   // COPY data outside a COPY: dropped, as PostgreSQL's
        default:
            fatal("08P01", std::format("invalid frontend message type {}", int(uint8_t(type))));
            return false;
    }
    return true;
}

// A message runs on the session's thread when it reads only and the session
// has no transaction (its state is no thread's): a Query of one SELECT, SHOW,
// EXPLAIN or SET, an Execute of a portal of one, the extended protocol's other
// messages. The database's own thread runs every message.
bool Session::runs_here(const pgwire::Frame& f)
{
    parsed_.reset();
    if (cpu_ == host_->home) return true;
    // A point's database is read at home (BR3).
    if (host_->pinned) return false;
    // A memory store's database is its home thread's alone (A-R2: with many
    // databases its sessions are placed on any thread; one ran a statement
    // on its own and took the database's lock from another scheduler).
    if (!host_->shared || !db_->portable()) return false;
    auto reads = [](SK k) { return k == SK::select || k == SK::show || k == SK::explain || k == SK::set; };
    switch (f.type) {
        case 'Q': {
            pgwire::Reader rd(f.body);
            auto text = rd.str();
            if (!rd.done() || !check_text(text)) return true;   // its error, here
            auto stmts = db_->parse(text);
            if (!stmts) return true;                              // its error, here
            if (stmts->size() > 1) return false;                  // an implicit transaction
            if (stmts->size() == 1 && !reads((*stmts)[0]->kind)) return false;
            // A data-modifying CTE writes (WITH x AS (UPDATE ...) SELECT ...).
            if (stmts->size() == 1 && sql::writes_in_with(*(*stmts)[0])) return false;
            // nextval and setval write (docs/sql-sequences-design.md, W): by
            // the text, before it is bound, or a view's that calls them.
            if (stmts->size() == 1 && (calls_sequence_write(text) || db_->views_write_sequences())) return false;
            // A user function that may write (docs/sql-functions-design.md, F-L10).
            if (stmts->size() == 1 && db_->calls_writing_function(text)) return false;
            parsed_ = std::move(*stmts);
            return true;
        }
        case 'E': {
            auto m = pgwire::decode_execute(f.body);
            if (!m) return true;
            auto it = portals_.find(m->portal);
            if (it == portals_.end() || !it->second.prep) return true;   // its error
            const auto& p = *it->second.prep;
            // G-R1: a function that names memoria_ by Execute too.
            return p.empty || (reads(p.kind) && !(p.st && (p.st->writes_sequences() || p.st->writes_in_with())) && !calls_sequence_write(p.text)
                               && !db_->calls_writing_function(p.text));
        }
        default:
            return true;
    }
}

void Session::run()
{
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY(bool go, startup());
        if (!go) return {};
        while (true) {
            // The other sessions' turn between two messages: a client's
            // pipelined batch already buffered ran without a switch, every
            // other session (a lock wait's timeout, SHOW, a new connection)
            // stalled until it ended (Q-R16).
            fibers::this_fiber::yield();
            // The types a session takes: another is refused from its first
            // byte, its body not read (Q-R9).
            if (closing_) return {};
            // A statement that ran on while the server stopped (or the session
            // was terminated): no next one.
            if (srv_.stopping_ || terminating_) {
                fatal("57P01", "terminating connection due to administrator command");
                return {};
            }
            LOGOS_TRY(auto f, next(false, pgwire::MaxMessage, "QPBDECSHXFdcf"));
            if (!f) return {};
            if (ignore_till_sync_ && f->type != 'S' && f->type != 'X') continue;
            // P3.2: a read of a session with no transaction runs here; the
            // rest on the database's thread.
            Expected<bool> go = true;
            if (runs_here(*f)) {
                // P5c: a statement of a session with no transaction waits for
                // a place on its thread (one in a transaction does not: the
                // writer it holds may be what a statement with a place waits for).
                std::optional<Admission> place;
                if (srv_.options_.max_active > 0 && !held && (f->type == 'Q' || f->type == 'E')) place.emplace(srv_, cpu_, *db_->interrupt());
                place_ = place ? &*place : nullptr;
                // P5d: a session of another thread than the home one, with no
                // transaction (runs_here()), runs its reads where its thread's
                // load says; its socket stays.
                // Only a Query with no portal open (P-R2: a portal's rows read
                // from the other thread's read context, ended on this one).
                const int where = cpu_ != host_->home && srv_.options_.rebalance && f->type == 'Q' && !portal_open() ? read_cpu() : cpu_;
                go = where == cpu_ ? message(*f) : at(where, [&] { return message(*f); });
                place_ = nullptr;
            }
            else {
                go = at_home([&] { return message(*f); });
            }
            LOGOS_TRY(bool more, std::move(go));
            if (!more) return {};
        }
    }();
    (void)r;
    // No more notifications for it (its wake refers to this session); a write
    // of them in progress ended (the socket closed under it) and waited for.
    entry.end_session();
    ending_ = true;
    if (notifier_running_) {
        if (io_) io_->abort();
        while (notifier_running_) fibers::this_fiber::yield();
    }
    // A transaction left open is rolled back (on the database's thread).
    if (held && db_->in_transaction()) (void)at_home([&] { return db_->exec("ROLLBACK"); });
    // The session's temporary relations go with its store (docs/session-store-design.md,
    // SS-1): no lock, nothing of the database written.
    if (db_ && db_->settings().has_temp()) at_home([&] { db_->drop_session_store(); return 0; });
    if (held) at_home([&] { srv_.release(*this); return 0; });
    portals_.clear();
    preps_.clear();
    // SS7 (docs/session-store-design.md 8.3): the results stores of the
    // threads its statements ran on, closed each on its thread, but the one
    // of the thread the session ends on (an OLTP store's: its own; a memory
    // store's: the home one), which goes with it.
    if (db_) {
        const int last = host_->shared ? cpu_ : host_->home;
        for (int cpu = 0; cpu < int(fibers_.size()); cpu++) {
            if (cpu == last) continue;
            if (cpu != cpu_ && cpu != host_->home && !fibers_[size_t(cpu)]) continue;
            at(cpu, [&] { db_->close_thread_results(); return 0; });
        }
    }
    interrupt_.reset();
    if (db_ && !host_->shared) at_home([&] { db_.reset(); return 0; });
    end_home();
    if (io_) {
        (void)io_->shutdown();
        io_->abort();
    }
}

// ---- startup

Expected<bool> Session::startup()
{
    // PostgreSQL's ProcessStartupPacket: an SSLRequest, a GSSENCRequest once
    // each; after TLS neither (Q-R32: a second SSLRequest inside TLS took the
    // TLS stream for a TCP one and crashed msqld). Again: a protocol unknown.
    bool ssl_done = false, gss_done = false;
    while (true) {
        LOGOS_TRY(auto f, next(true));
        if (!f) return false;
        auto st = pgwire::decode_startup(f->body);
        if (!st) {
            fatal("08P01", "invalid startup packet layout");
            return false;
        }
        if (st->code == pgwire::SslRequestCode && !ssl_done) {
            ssl_done = true;
            if (in_.buffered() != 0) {
                fatal("08P01", "received unencrypted data after SSL request");
                return false;
            }
            if (!srv_.options_.tls) {
                out_ += 'N';
                LOGOS_TRY_VOID(flush());
                continue;
            }
            out_ += 'S';
            LOGOS_TRY_VOID(flush());
            std::unique_ptr<http::TcpStream> tcp(static_cast<http::TcpStream*>(io_.release()));
            LOGOS_TRY(auto tls, http::TlsStream::server(srv_.options_.tls, std::move(tcp)));
            LOGOS_TRY_VOID(tls->handshake());
            io_ = std::move(tls);
            ssl_ = true;
            gss_done = true;
            continue;
        }
        if (st->code == pgwire::GssEncRequestCode && !gss_done) {
            gss_done = true;
            out_ += 'N';
            LOGOS_TRY_VOID(flush());
            continue;
        }
        if (st->code == pgwire::CancelRequestCode) {
            srv_.cancel(st->pid, st->key);
            return false;
        }
        if ((st->code >> 16) != 3) {
            fatal("0A000", std::format("unsupported frontend protocol {}.{}: server supports 3.0 to 3.0", st->code >> 16, st->code & 0xFFFF));
            return false;
        }
        // PostgreSQL's canAcceptConnections (X-R7): past max_connections a
        // connection is refused before it authenticates (sessions starting
        // counted: each holds its socket).
        if (srv_.sessions() > size_t(srv_.options_.max_connections)) {
            fatal("53300", "sorry, too many clients already");
            return false;
        }

        // Its names and values are text: valid UTF-8, the only encoding
        // (A-R5: a user's name of invalid bytes was taken, and reached the
        // catalog as a table's owner and every session's pg_stat_activity).
        for (const auto& [k, v]: st->params) {
            auto r = check_text(k);
            // application_name's bytes are kept as \xNN (PostgreSQL's).
            if (r && k != "application_name") r = check_text(v);
            if (!r) {
                fatal(sql::sqlstate(r.error()), sql::sql_message(r.error()));
                return false;
            }
        }
        std::vector<std::string> unknown_options;
        for (const auto& [k, v]: st->params) {
            if (k.starts_with("_pq_.")) unknown_options.push_back(k);
        }
        if ((st->code & 0xFFFF) != 0 || !unknown_options.empty()) {
            pgwire::negotiate_protocol_version(out_, 0x30000, unknown_options);
        }
        // PostgreSQL's: the names cut to a name's 63 bytes, at a character's
        // start (A-R1: a database's name, cut by the lexer at its CREATE, was
        // not found by its full name at a connection).
        user_ = clip_name(st->param("user"));
        if (user_.empty()) {
            fatal("28000", "no PostgreSQL user name specified in startup packet");
            return false;
        }
        if (auto rep = st->param("replication"); !rep.empty() && rep != "false" && rep != "0" && rep != "off") {
            fatal("08P01", "replication connections are not supported");
            return false;
        }
        // Its database (docs/msqld-databases-design.md, D4): the startup's
        // `database`, the user's name when none (PostgreSQL's); a server of
        // one database serves it by any name.
        std::string dbname = st->param("database");
        if (dbname.empty()) dbname = user_;
        // `db/branch` (docs/sql-branches-design.md 4.1): the branch of a
        // store of branches.
        // `db@at` (BR3): a point's database, read only.
        // Each part cut to a name's bytes, not the whole (G-R6: a branch of
        // 63 bytes, made, could not be connected to).
        std::string branch;
        if (auto cut = dbname.find_first_of("/@"); cut != std::string::npos) {
            branch = dbname.substr(dbname[cut] == '/' ? cut + 1 : cut);
            dbname.resize(cut);
            if (auto at = branch.find('@'); at != std::string::npos) {
                branch = clip_name(branch.substr(0, at)) + branch.substr(at, 64);
            }
            else {
                branch = clip_name(std::move(branch));
            }
        }
        dbname = clip_name(std::move(dbname));
        if (const auto why = srv_.gets_nobody_in()) {
            fatal_detail("57P03", "the database system is not ready to accept connections", *why);
            return false;
        }
        host_ = srv_.attach(pid, dbname);
        if (!host_ && (srv_.takes_state_ || srv_.is_not_here(dbname))) {
            fatal_detail("57P03", "the database system is not ready to accept connections", "This server gets its databases from another one of the group.");
            return false;
        }
        if (!host_ && srv_.is_closed(dbname)) {
            fatal_detail("57P03", "the database system is not ready to accept connections",
                         "The database is being opened again after an error of its disk: msql_health and the server's log say more.");
            return false;
        }
        if (!host_) {
            // Authenticated first: no database's name told to a stranger.
            LOGOS_TRY(bool ok, authenticate(user_, std::nullopt, dbname));
            if (!ok) return false;
            if (const auto why = srv_.why_damaged(dbname)) {
                fatal_detail("58030", std::format("database \"{}\" can't be opened", dbname), *why);
                return false;
            }
            fatal("3D000", std::format("database \"{}\" does not exist", dbname));
            return false;
        }
        // PostgreSQL's words of a server that is not ready, before anybody is asked who they are: no session is to read the database.
        if (srv_.not_ready(*host_)) {
            fatal_detail("57P03", "the database system is not ready to accept connections",
                         "The server's copy of the database has not heard from the other servers yet, or can't be used: msql_copies and the server's log say more.");
            return false;
        }
        if (!branch.empty()) {
            auto b = host_->db->has_branches()
                         ? srv_.join_branch(pid, host_, branch)
                         : Expected<std::shared_ptr<Hosted>>(sql_failure("3D000", std::format("database \"{}\" has no branches", dbname)));
            if (!b) {
                srv_.detach(pid, *host_);
                host_.reset();
                LOGOS_TRY(bool ok, authenticate(user_, std::nullopt, dbname));
                if (!ok) return false;
                fatal(sql::sqlstate(b.error()), sql::sql_message(b.error()));
                return false;
            }
            host_ = std::move(*b);
        }
        // A memory store's session is made (and ended) on its home thread:
        // its store's shared state is that thread's (A-R2).
        if (host_->shared) {
            db_.emplace(host_->db->session());
        }
        else {
            at_home([&] { db_.emplace(host_->db->session()); return 0; });
        }
        made();
        // G7c (docs/sql-pg-gaps-design.md, R5): a role of the database logs in
        // by its password when it has one, then needs LOGIN and a free
        // CONNECTION LIMIT; another user (the bootstrap superuser) as before.
        const auto role = db_->login_role(user_);
        {
            LOGOS_TRY(bool ok, authenticate(user_, role, dbname));
            if (!ok) return false;
        }
        // CL4 (docs/msqld-cluster-design.md, C4): a user that is no role logs
        // in as the bootstrap superuser when it is its name, or with
        // --superuser-for-unknown (the behaviour before).
        if (!role && user_ != srv_.superuser() && !srv_.options_.superuser_for_unknown) {
            fatal("28000", std::format("role \"{}\" does not exist", user_));
            return false;
        }
        if (role && !role->login) {
            fatal("28000", std::format("role \"{}\" is not permitted to log in", user_));
            return false;
        }
        // The database's CONNECT privilege (a superuser has it).
        if (role && !role->super) {
            auto may = db_->may_connect(user_);
            if (!may) {
                fatal(sql::sqlstate(may.error()), sql::sql_message(may.error()));
                return false;
            }
            if (!*may) {
                fatal_detail("42501", std::format("permission denied for database \"{}\"", host_->name.empty() ? dbname : host_->name),
                             "User does not have CONNECT privilege.");
                return false;
            }
        }
        // CL5: the database's ALLOW_CONNECTIONS (everyone's) and CONNECTION
        // LIMIT (a superuser's not counted), PostgreSQL's CheckMyDatabase.
        {
            const auto dbl = db_->login_database();
            const std::string shown = host_->name.empty() ? dbname : host_->name;
            if (!dbl.allow) {
                fatal("55000", std::format("database \"{}\" is not currently accepting connections", shown));
                return false;
            }
            // H-R13: checked and counted in one step (a superuser counted, not limited).
            const bool limited = role && !role->super;
            const int a = srv_.admit_login(shown, user_, limited ? int64_t(dbl.connlimit) : -1, limited ? int64_t(role->connlimit) : -1);
            if (a == 1) {
                fatal("53300", std::format("too many connections for database \"{}\"", shown));
                return false;
            }
            if (a == 2) {
                fatal("53300", std::format("too many connections for role \"{}\"", user_));
                return false;
            }
            login_slot_.reset(new LoginSlot{srv_, shown, user_});   // (a temporary's destructor would release it)
        }

        // The session's settings: the defaults, the user, the startup's
        // parameters (unknown ones ignored), `options`' -c pairs.
        // Its entry in the engine's registry of sessions: NOTIFY's sender ID, and
        // the wake that sends an idle session its notifications (docs/sql-notify-design.md).
        db_->set_session(pid, [this] { notify_idle(); });
        entry = db_->settings();
        std::vector<std::pair<std::string, std::string>> given;
        given.emplace_back("session_authorization", user_);
        for (const auto& [k, v]: st->params) {
            if (k == "user" || k == "database" || k == "replication" || k.starts_with("_pq_.")) continue;
            if (k == "options") {
                for (auto& kv: parse_options(v)) given.push_back(std::move(kv));
                continue;
            }
            given.emplace_back(k, v);
        }
        // CL5: the settings of the role and the database (pg_db_role_setting),
        // before the client's own; checked when they were set, ignored if
        // one fails now (PostgreSQL warns).
        for (const auto& [k, v]: db_->login_settings(user_)) (void)db_->set_startup(k, v);
        std::optional<Error> bad;
        for (const auto& [k, v]: given) {
            auto r = db_->set_startup(k, v);
            if (!r && sql::sqlstate(r.error()) != "42704" && !bad) bad = std::move(r.error());
        }
        auto reported = db_->reported();
        if (bad) {
            fatal(sql::sqlstate(*bad), sql::sql_message(*bad));
            return false;
        }
        pgwire::auth_ok(out_);
        for (const auto& [k, v]: reported) pgwire::parameter_status(out_, k, v);
        reported_ = std::move(reported);
        pgwire::backend_key_data(out_, pid, key);
        LOGOS_TRY_VOID(ready());
        return true;
    }
}

Expected<bool> Session::authenticate(const std::string& user, const std::optional<sql::Database::LoginRole>& role,
                                     const std::string& dbname)
{
    const auto& users = srv_.options_.users;
    // The verifier: the role's password (G7c; past its VALID UNTIL or not
    // SCRAM's: none, its proof fails), else `--passwords`' entry; neither and
    // no `--passwords` nor pg_hba.conf: trust.
    std::optional<pgwire::ScramVerifier> known;
    const bool by_role = role && role->password;
    if (by_role) {
        if (!role->expired) known = pgwire::ScramVerifier::parse(*role->password);
    }
    else if (auto it = users.find(user); it != users.end()) {
        known = it->second;
    }
    // CL6 (docs/msqld-cluster-design.md, C5): pg_hba.conf's first rule that
    // matches the connection names the method (PostgreSQL's check_hba).
    if (const auto hba = srv_.hba()) {
        pgwire::HbaConnection c;
        c.ssl = ssl_;
        // The peer: "tcp A.B.C.D:PORT" or "tcp [V6]:PORT".
        std::string host(io_->tcp().peer());
        if (host.starts_with("tcp ")) host.erase(0, 4);
        if (const auto colon = host.rfind(':'); colon != std::string::npos) host.resize(colon);
        if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
        if (auto ip = pgwire::parse_ip(host)) {
            c.family = ip->first;
            c.addr = ip->second;
        }
        c.user = user;
        c.database = dbname;
        c.member_of = [&](std::string_view of) { return db_ && db_->role_member(user, of); };
        const auto* rule = pgwire::check_hba(*hba, c);
        const std::string where = std::format("host \"{}\", user \"{}\", database \"{}\", {}", host, user, dbname,
                                              ssl_ ? "SSL encryption" : "no encryption");
        if (!rule) {
            fatal("28000", "no pg_hba.conf entry for " + where);
            return false;
        }
        if (rule->method == "reject") {
            fatal("28000", "pg_hba.conf rejects connection for " + where);
            return false;
        }
        if (rule->method == "trust") return true;
        // Nobody is asked for one on this port (docs/reeve-services-design.md, SV5: HRPC's callers are).
        if (rule->method == "cert") {
            fatal("28000", "connection requires a valid client certificate");
            return false;
        }
        if (rule->method == "password") return authenticate_cleartext(user, known);
        // scram-sha-256, md5 (the verifiers are SCRAM's: PostgreSQL's md5
        // with a SCRAM password runs SCRAM): the exchange below.
    }
    else if (!known && users.empty() && !by_role) {
        return true;   // trust
    }
    pgwire::auth_sasl(out_, {"SCRAM-SHA-256"});
    LOGOS_TRY_VOID(flush());

    auto failed = [&] {
        fatal("28P01", std::format("password authentication failed for user \"{}\"", user));
        return false;
    };
    // PostgreSQL's PG_MAX_AUTH_TOKEN_LENGTH: an unauthenticated client's
    // message is small (Q-R9: one of 1 GB was buffered whole).
    LOGOS_TRY(auto f1, next(false, AuthMessageMax, "p"));
    if (!f1) return false;
    if (f1->type != 'p') {
        fatal("08P01", std::format("expected SASL response, got message type {}", int(uint8_t(f1->type))));
        return false;
    }
    pgwire::Reader r(f1->body);
    const auto mech = std::string(r.str());
    const auto len = r.i32();
    const auto first = std::string(r.bytes(size_t(len < 0 ? 0 : len)));
    if (!r.done() || mech != "SCRAM-SHA-256") {
        fatal("28000", "client selected an invalid SASL authentication mechanism");
        return false;
    }
    // An unknown user goes through the exchange with a verifier of no
    // password: its proof fails as a wrong password's (no user enumeration).
    pgwire::ScramServer scram(known ? *known : pgwire::scram_verifier(std::to_string(random_key()), 4096));
    auto server_first = scram.first(first);
    if (!server_first) {
        fatal("08P01", "malformed SCRAM message");
        return false;
    }
    pgwire::auth_sasl_continue(out_, *server_first);
    LOGOS_TRY_VOID(flush());

    LOGOS_TRY(auto f2, next(false, AuthMessageMax, "p"));
    if (!f2) return false;
    if (f2->type != 'p') return failed();
    auto server_final = scram.final(f2->body);
    if (!server_final || !known) return failed();
    pgwire::auth_sasl_final(out_, *server_final);
    return true;
}

Expected<bool> Session::authenticate_cleartext(const std::string& user, const std::optional<pgwire::ScramVerifier>& known)
{
    pgwire::auth_cleartext(out_);
    LOGOS_TRY_VOID(flush());
    LOGOS_TRY(auto f, next(false, AuthMessageMax, "p"));
    if (!f) return false;
    if (f->type != 'p') {
        fatal("08P01", std::format("expected password response, got message type {}", int(uint8_t(f->type))));
        return false;
    }
    pgwire::Reader r(f->body);
    const std::string password(r.str());
    if (!r.done()) {
        fatal("08P01", "invalid password packet size");
        return false;
    }
    if (password.empty()) {
        fatal("28P01", "empty password returned by client");
        return false;
    }
    // The password's SCRAM keys with the verifier's salt and iterations
    // (PostgreSQL's scram_verify_plain_password).
    if (!known || pgwire::scram_verifier(password, known->iterations, known->salt).stored_key != known->stored_key) {
        fatal("28P01", std::format("password authentication failed for user \"{}\"", user));
        return false;
    }
    return true;
}

// ---- the lock

Expected<void> Session::enter()
{
    if (held) return {};
    LOGOS_TRY_VOID(flush());
    return srv_.acquire(*this);
}

void Session::checkout()
{
    if (!db_) return;
    auto to = db_->take_checkout();
    if (!to) return;
    // The branch gone since the statement: the client has been told that it is there, and is not left where it was.
    auto target = srv_.join_branch(pid, host_, *to);
    if (!target) {
        fatal(sql::sqlstate(target.error()), sql::sql_message(target.error()));
        return;
    }
    if (*target == host_) return;
    const auto old = db_->settings();
    entry.end_session();
    host_ = std::move(*target);
    // Its prepared statements go with it, planned again on the branch (G-R2:
    // drivers prepare on their own, and checkout was refused for them).
    portals_.clear();
    auto from = std::move(*db_);
    db_.emplace(host_->db->session());
    made();
    sql::Database::Settings s;
    s.search_path = old.search_path;
    s.values = old.values;
    db_->set_settings(std::move(s));
    db_->adopt_prepared(from);
    for (auto& [name, p]: preps_) {
        if (p->st) p->st->move_to(*db_);
    }
    db_->set_session(pid, [this] { notify_idle(); });
    entry = db_->settings();
}

Expected<void> Session::ready()
{
    if (closing_) return {};
    char status = 'I';
    if (held) {
        status = db_->transaction_status();
        if (status == 'I') {
            portals_.clear();   // a transaction's portals end with it
            srv_.release(*this);
        }
    }
    if (status == 'I') {
        checkout();
        if (closing_) return {};
    }
    report_changes();
    // Notifications at a transaction's end (and an idle session's not sent yet).
    if (status == 'I') put_notifications(out_);
    pgwire::ready_for_query(out_, status);
    return flush();
}

// ---- statements

Expected<void> Session::before_statement(SK kind, bool& skip)
{
    skip = false;
    // A read on the session's own thread (P3.2: runs_here()) opens no
    // implicit transaction: it runs as a statement of its own, its view
    // dropped at its end on this thread; a write later in the batch opens
    // one on the database's thread. A read in a transaction does not hold
    // off the others' commits either (a write goes on them), so the batch
    // sees what it would.
    if (reactor::engine().cpu() != host_->home) return {};
    if (implicit_) {
        if (kind == SK::begin) {
            // BEGIN in an implicit transaction makes it the explicit one.
            implicit_ = false;
            db_->set_implicit_transaction(false);
            skip = true;
            return {};
        }
        if (ends_transaction(kind)) {
            implicit_ = false;
            return {};
        }
        // PostgreSQL's: an implicit transaction is not a block (Q-R5).
        if (kind == SK::savepoint || kind == SK::release || kind == SK::rollback_to) {
            const char* what = kind == SK::savepoint ? "SAVEPOINT" : kind == SK::release ? "RELEASE SAVEPOINT" : "ROLLBACK TO SAVEPOINT";
            return sql_failure("25P01", std::format("{} can only be used in transaction blocks", what));
        }
        return {};
    }
    // WAIT FOR LSN: none, or what is waited for would not be in the batch's snapshot.
    // CREATE, DROP, ALTER DATABASE: none (D3: not in a transaction block).
    const bool database = kind == SK::create_database || kind == SK::drop_database || kind == SK::alter_database;
    if (db_->transaction_status() == 'I' && kind != SK::begin && !ends_transaction(kind) && kind != SK::checkpoint && kind != SK::wait_for && !database &&
        kind != SK::savepoint && kind != SK::release && kind != SK::rollback_to) {
        LOGOS_TRY_VOID(db_->exec("BEGIN"));
        db_->set_implicit_transaction();
        implicit_ = true;
    }
    return {};
}

Expected<void> Session::end_implicit(bool commit)
{
    if (!implicit_) return {};
    implicit_ = false;
    if (!db_->in_transaction()) return {};
    if (commit && db_->transaction_status() == 'T') {
        auto r = db_->exec("COMMIT");
        if (!r) {
            if (db_->in_transaction()) (void)db_->exec("ROLLBACK");
            return r;
        }
        return {};
    }
    return db_->exec("ROLLBACK");
}

void Session::after_statement(SK kind, const std::vector<std::pair<std::string, std::string>>* before)
{
    if (!reads_only(kind)) host_->dirty = true;
    // A SET of a reported parameter: its new value to the client now (others
    // before the ReadyForQuery).
    if (before) report_changes();
}

void Session::report_changes()
{
    // The session's settings, its database's. The told values are replaced
    // only when one changed.
    size_t i = 0;
    auto each = [&](std::string_view k, std::string_view v) {
        if (i < reported_.size() && reported_[i].first == k) {
            if (reported_[i].second != v) {
                reported_[i].second = v;
                pgwire::parameter_status(out_, k, v);
            }
        }
        else {
            pgwire::parameter_status(out_, k, v);
            auto it = std::ranges::find(reported_, k, &std::pair<std::string, std::string>::first);
            if (it != reported_.end()) it->second = v;
            else reported_.emplace_back(k, v);
        }
        i++;
    };
    db_->each_reported(each);
}

void Session::restore(const SettingsSnapshot& snap)
{
    auto s = db_->settings();
    s.values = snap.values;
    s.search_path = snap.search_path;
    s.local_saved.clear();
    s.local_search_path.reset();
    db_->set_settings(std::move(s));
}

Expected<bool> Session::step(sql::Statement& st)
{
    auto r = st.step();
    if (!r) send_notices(st);
    return r;
}

// docs/sql-streaming-results.md: each row encoded as the plan makes it,
// flushed every 64 KiB; the flush waits on the socket with the statement
// suspended (S6), so a slow client slows its query, not the server's memory.
Expected<int64_t> Session::stream_rows(sql::Statement& st, const std::vector<int16_t>& formats)
{
    int64_t sent = 0;
    struct Listening {
        bool& on;
        ~Listening() { on = false; }
    } const listening{listening_ = st.listens()};
    auto r = st.stream([&]() -> Expected<void> {
        LOGOS_TRY_VOID(data_row(st, formats));
        sent++;
        if (out_.size() > 65536) {
            sql::Statement::Suspension suspended;
            return flush();
        }
        return {};
    });
    if (!r) {
        send_notices(st);
        return std::unexpected(std::move(r.error()));
    }
    return sent;
}

void Session::send_notices(const sql::Statement& st)
{
    if (st.notices().empty()) return;
    // PostgreSQL's levels: debug5..debug1, log, notice, warning, error.
    std::string level = "notice";
    if (auto v = db_->show("client_min_messages")) level = *v;
    for (auto& c: level) c = char(std::tolower(uint8_t(c)));
    // A message's rank against the level's (INFO always sent, PostgreSQL's).
    auto rank = [](std::string_view l) {
        return l.starts_with("debug") ? 1 : l == "log" ? 2 : l == "notice" ? 3 : l == "warning" ? 4 : 5;
    };
    const int min = rank(level);
    for (const auto& n: st.notices()) {
        std::string sev = n.severity;
        for (auto& c: sev) c = char(std::tolower(uint8_t(c)));
        if (sev != "info" && rank(sev) < min) continue;
        auto f = pgwire::error_fields(n.severity, n.sqlstate, n.message, n.detail);
        if (!n.hint.empty()) f.set('H', n.hint);
        if (n.position > 0 && !err_text_.empty()) {
            // As an error's (sql::pg_error_position): characters to the place.
            const size_t end = std::min(err_text_.size(), err_offset_ + size_t(n.position - 1));
            int chars = 1;
            for (size_t i = 0; i < end; i++) chars += (uint8_t(err_text_[i]) & 0xC0) != 0x80;
            f.set('P', std::to_string(chars));
        }
        if (!n.context.empty()) f.set('W', n.context);
        pgwire::notice_response(out_, f);
    }
}

void Session::row_description(const sql::Statement& st, const std::vector<int16_t>& formats)
{
    std::vector<pgwire::Field> fs;
    const size_t n = st.column_count();
    for (size_t i = 0; i < n; i++) {
        pgwire::Field f;
        f.name = st.column_name(i);
        const auto origin = st.column_origin(i);
        f.table_oid = origin.table_oid;
        f.column = origin.column;
        const auto t = st.column_type(i);
        f.type_oid = sql::result_oid(t);
        f.type_len = t.id == sql::TypeId::unknown ? int16_t(-1) : sql::pg_type_len(t.id);
        // The catalog's typmod (Q-R19: a timestamp(p)'s, an interval's, an
        // array's were -1; a record's mod is its shape's id, not one).
        f.type_mod = t.id == sql::TypeId::record ? -1 : sql::pg_typmod(t);
        f.format = formats.empty() ? 0 : formats.size() == 1 ? formats[0] : formats[i];
        fs.push_back(std::move(f));
    }
    pgwire::row_description(out_, fs);
}

Expected<void> Session::data_row(const sql::Statement& st, const std::vector<int16_t>& formats)
{
    const size_t n = st.column_count();
    const size_t start = out_.size();
    pgwire::Writer w(out_);
    w.begin('D').i16(int16_t(n));
    for (size_t i = 0; i < n; i++) {
        const auto& v = st.column(i);
        if (v.null) {
            w.i32(-1);
            continue;
        }
        const int16_t fmt = formats.empty() ? 0 : formats.size() == 1 ? formats[0] : formats[i];
        std::optional<std::string> bytes;
        if (fmt == 1) bytes = sql::to_binary(v);
        else if (auto t = sql::text_of(v)) bytes = std::move(*t);
        else {
            out_.resize(start);     // the row unsent
            return std::unexpected(std::move(t).error());
        }
        if (!bytes) {
            out_.resize(start);   // the row unsent
            return sql_failure("0A000", std::format("no {} format for the type of column \"{}\"", fmt == 1 ? "binary" : "text",
                                                    st.column_name(i)));
        }
        w.i32(int32_t(bytes->size())).bytes(*bytes);
    }
    w.end();
    return {};
}

Expected<void> Session::copy_start(sql::Statement& st)
{
    const auto dir = st.copy_direction();
    if (dir == sql::CopyDir::none) return {};
    if (dir == sql::CopyDir::out) {
        pgwire::copy_out_response(out_, st.copy_binary(), st.copy_column_count());
        st.copy_streams({.in = {}, .out = [this](std::string_view b) -> Expected<void> {
            pgwire::copy_data(out_, b);
            if (out_.size() > 65536) return flush();
            return {};
        }});
        return {};
    }
    // COPY FROM STDIN: CopyData until CopyDone or CopyFail (copyfromparse.c's
    // CopyGetData); Flush and Sync ignored, another message an error.
    // CopyInResponse goes at the first read, as PostgreSQL's: the statement is checked and has the
    // database by then, so a client that has seen it is before every statement sent after.
    st.copy_streams({.in = [this, binary = st.copy_binary(), columns = st.copy_column_count(),
                            asked = false]() mutable -> Expected<std::optional<std::string_view>> {
        if (!std::exchange(asked, true)) {
            pgwire::copy_in_response(out_, binary, columns);
            LOGOS_TRY_VOID(flush());
        }
        while (true) {
            LOGOS_TRY(auto f, next(false, pgwire::MaxMessage, "QPBDECSHXFdcf"));
            if (!f) return sql_failure("08P01", "unexpected EOF on client connection with an open transaction");
            switch (f->type) {
                case 'd':
                    copy_chunk_.assign(f->body);
                    return std::optional<std::string_view>(copy_chunk_);
                case 'c': return std::optional<std::string_view>();
                case 'f': {
                    pgwire::Reader rd(f->body);
                    return sql_failure("57014", std::format("COPY from stdin failed: {}", rd.str()));
                }
                case 'H': case 'S': continue;
                default: {
                    // CopyGetData's ERROR, raised with the message unread: the
                    // error recovery's FATAL ends the connection.
                    error("08P01", std::format("unexpected message type 0x{:02X} during COPY from stdin", int(uint8_t(f->type))));
                    fatal("08P01", "terminating connection because protocol synchronization was lost");
                    return sql_failure("08P01", "protocol synchronization was lost");
                }
            }
        }
    }, .out = {}});
    return {};
}

void Session::copy_end(const sql::Statement& st)
{
    if (st.copy_direction() == sql::CopyDir::out) pgwire::copy_done(out_);
}

Expected<void> Session::simple_query(std::string_view text)
{
    if (auto c = check_text(text); !c) {
        error(c.error());
        if (held) db_->fail_transaction();
        return ready();
    }
    // A Query ends the extended batch's unnamed statement and portal.
    preps_.erase("");
    portals_.erase("");
    err_text_ = text;
    err_offset_ = 0;
    entry.set_client_query(std::string(text));   // pg_stat_activity's (Q-R26)
    auto run = [&]() -> Expected<void> {
        std::vector<sql::StmtP> stmts;
        if (parsed_) stmts = std::move(*std::exchange(parsed_, std::nullopt));   // runs_here()'s
        else {
            LOGOS_TRY(auto p, db_->parse(text));
            stmts = std::move(p);
        }
        if (stmts.empty()) {
            pgwire::empty_query_response(out_);
            return {};
        }
        bool settings_only = true;
        for (const auto& s: stmts) settings_only &= lock_free(s->kind);
        // More than one statement with a LISTEN, UNLISTEN or NOTIFY: the
        // Query's implicit transaction's, its NOTIFYs folded (Q-R26).
        if (stmts.size() > 1) {
            for (const auto& s: stmts) {
                if (s->kind == SK::listen || s->kind == SK::unlisten || s->kind == SK::notify) settings_only = false;
            }
        }
        if (settings_only && !held) {
            // More than one: PostgreSQL's implicit block (SET LOCAL lasts to its
            // end; a failure undoes its SETs).
            const bool block = stmts.size() > 1;
            const auto snap = snapshot();
            auto r = std::invoke([&]() -> Expected<void> {
                if (block) db_->set_implicit_block(true);
                struct End {
                    sql::Database& db;
                    bool on;
                    ~End() { if (on) db.end_implicit_block(); }
                } end{*db_, block};
                for (const auto& s: stmts) {
                    if (s->kind == SK::deallocate) {
                        LOGOS_TRY(auto tag, deallocate(std::string(sql::UtilRef(*s).name())));
                        pgwire::command_complete(out_, tag);
                        continue;
                    }
                    auto before = db_->reported();
                    err_offset_ = s->pos;
                    LOGOS_TRY(auto st, db_->prepare(s));
                    LOGOS_TRY_VOID(st.require_no_params());
                    if (st.returns_rows()) row_description(st, {});
                    LOGOS_TRY_VOID(stream_rows(st, {}).transform([](int64_t) {}));
                    send_notices(st);
                    pgwire::command_complete(out_, st.tag());
                    after_statement(s->kind, &before);
                }
                return {};
            });
            if (!r && block) restore(snap);
            return r;
        }
        LOGOS_TRY_VOID(enter());
        const bool many = stmts.size() > 1;
        for (const auto& s: stmts) {
            const SK kind = s->kind;
            if (kind == SK::deallocate) {
                if (db_->transaction_status() == 'E') {
                    return sql_failure("25P02", "current transaction is aborted, commands ignored until end of transaction block");
                }
                LOGOS_TRY(auto tag, deallocate(std::string(sql::UtilRef(*s).name())));
                pgwire::command_complete(out_, tag);
                continue;
            }
            bool skip = false;
            if (many && db_->transaction_status() != 'E') {
                LOGOS_TRY_VOID(before_statement(kind, skip));
            }
            if (skip) {
                pgwire::command_complete(out_, "BEGIN");
                continue;
            }
            auto before = kind == SK::set || kind == SK::discard ? std::optional(db_->reported()) : std::nullopt;
            err_offset_ = s->pos;
            LOGOS_TRY(auto st, db_->prepare(s));
            LOGOS_TRY_VOID(st.require_no_params());
            LOGOS_TRY_VOID(copy_start(st));
            const bool rows = st.returns_rows();
            if (rows) row_description(st, {});
            LOGOS_TRY_VOID(stream_rows(st, {}).transform([](int64_t) {}));
            send_notices(st);
            copy_end(st);
            pgwire::command_complete(out_, st.tag());
            after_statement(kind, before ? &*before : nullptr);
            if (kind == SK::discard && st.tag() == "DISCARD ALL") discard_protocol(nullptr);
            if (kind == SK::rollback_to) portals_.clear();   // execute()'s reason
        }
        return end_implicit(true);
    };
    if (auto r = run(); !r) {
        error(r.error());
        if (held) {
            // Any error in a transaction aborts it, a parse's too (Q-R5).
            if (!implicit_) db_->fail_transaction();
            (void)end_implicit(false);
        }
    }
    return ready();
}

Expected<void> Session::parse(std::string_view body)
{
    auto m = pgwire::decode_parse(body);
    if (!m) return sql_failure("08P01", "invalid Parse message");
    if (!m->name.empty() && (preps_.contains(m->name) || db_->find_prepared(m->name).has_value())) {
        return sql_failure("42P05", std::format("prepared statement \"{}\" already exists", m->name));
    }
    LOGOS_TRY_VOID(check_text(m->query));
    // The unnamed statement ends before the new one is prepared (PostgreSQL's
    // drop_unnamed_stmt), its kept plan free for it.
    if (m->name.empty()) preps_.erase("");
    parse_text_ = std::move(m->query);
    err_text_ = parse_text_;
    err_offset_ = 0;
    LOGOS_TRY(auto stmts, db_->parse(parse_text_));
    if (stmts.size() > 1) return sql_failure("42601", "cannot insert multiple commands into a prepared statement");
    auto p = std::make_shared<Prep>();
    p->text = parse_text_;
    p->declared = m->param_types;
    p->empty = stmts.empty();
    if (!p->empty) {
        p->kind = stmts[0]->kind;
        p->target = p->kind == SK::deallocate ? std::string(sql::UtilRef(*stmts[0]).name()) : std::string();   // DEALLOCATE's (M4 B5a)
        if (!lock_free(p->kind)) {
            LOGOS_TRY_VOID(enter());
        }
        // Parse's parameter types, PostgreSQL's: a value is cast to its
        // declared type. A type the engine does not have is inferred, as 0.
        std::vector<sql::SqlType> declared;
        for (uint32_t o: p->declared) declared.push_back(sql::type_of_oid(o).value_or(sql::SqlType{sql::TypeId::unknown}));
        LOGOS_TRY(auto st, db_->prepare(stmts[0], declared, parse_text_));
        st.fix_result_shape();   // its client holds its description (Q-R16)
        p->st = std::move(st);
        // A named one is EXECUTE's too.
        if (!m->name.empty()) {
            LOGOS_TRY_VOID(db_->add_prepared(m->name, *p->st));
        }
    }
    preps_[m->name] = std::move(p);
    pgwire::parse_complete(out_);
    return {};
}

Expected<void> Session::bind(std::string_view body)
{
    auto m = pgwire::decode_bind(body);
    if (!m) return sql_failure("08P01", "invalid Bind message");
    auto prep = find_statement(m->statement);
    if (!prep) {
        return sql_failure("26000", std::format("prepared statement \"{}\" does not exist", m->statement));
    }
    if (!m->portal.empty() && portals_.contains(m->portal)) {
        return sql_failure("42P03", std::format("cursor \"{}\" already exists", m->portal));
    }
    auto& p = *prep;
    const size_t np = m->params.size();
    if (m->param_formats.size() > 1 && m->param_formats.size() != np) {
        return sql_failure("08P01", std::format("bind message has {} parameter formats but {} parameters", m->param_formats.size(), np));
    }
    const size_t needed = p.empty ? 0 : std::max(p.st->param_count(), p.declared.size());
    if (np != needed) {
        return sql_failure("08P01", std::format("bind message supplies {} parameters, but prepared statement \"{}\" requires {}", np,
                                                m->statement, needed));
    }
    const size_t ncols = p.empty ? 0 : p.st->column_count();
    if (m->result_formats.size() > 1 && m->result_formats.size() != ncols) {
        return sql_failure("08P01", std::format("bind message has {} result formats but query has {} columns", m->result_formats.size(), ncols));
    }
    for (auto f: m->result_formats) {
        if (f != 0 && f != 1) return sql_failure("22023", std::format("unsupported format code: {}", f));
    }
    if (!p.empty && !lock_free(p.kind)) {
        LOGOS_TRY_VOID(enter());
    }
    // Another open portal of the statement keeps its run in the statement:
    // this one runs a statement of its own (Q-R9: two portals shared one
    // cursor, and a Bind reset the other's).
    std::shared_ptr<Prep> run = prep;
    if (!p.empty) {
        for (const auto& [name, q]: portals_) {
            if (name != m->portal && q.prep == prep && !q.done) {
                auto own = std::make_shared<Prep>(p);
                std::vector<sql::SqlType> declared;
                for (uint32_t o: p.declared) declared.push_back(sql::type_of_oid(o).value_or(sql::SqlType{sql::TypeId::unknown}));
                LOGOS_TRY(auto st, db_->prepare(p.text, declared));
                st.fix_result_shape();   // its client holds its description (Q-R16)
                own->st = std::move(st);
                run = own;
                break;
            }
        }
    }
    if (!p.empty) {
        auto& st = *run->st;
        st.reset();
        st.clear_bindings();
        std::string keep;
        for (size_t i = 0; i < np; i++) {
            const auto& v = m->params[i];
            const int16_t fmt = m->param_formats.empty() ? 0 : m->param_formats.size() == 1 ? m->param_formats[0] : m->param_formats[i];
            sql::Value x;
            if (!v) {
                x = sql::Value::null_of(sql::TypeId::unknown);
            }
            else if (fmt == 0) {
                LOGOS_TRY_VOID(check_text(*v));
                x = sql::Value::of_text(sql::TypeId::unknown, *v);
            }
            else if (fmt == 1) {
                uint32_t oid = i < p.declared.size() ? p.declared[i] : 0;
                if (oid == 0) oid = sql::pg_type_oid(st.param_type(i));
                LOGOS_TRY(x, sql::from_binary(oid, *v, keep, int(i + 1)));
                if (!x.null && (sql::is_string(x.type) || x.type == sql::TypeId::unknown)) {
                    LOGOS_TRY_VOID(check_text(x.s));
                }
            }
            else {
                return sql_failure("22023", std::format("unsupported format code: {}", fmt));
            }
            LOGOS_TRY_VOID(st.bind(int(i + 1), x));
        }
    }
    portals_[m->portal] = Portal{run, m->result_formats, false, false, prep, false,
                                 std::shared_ptr<void>(nullptr, [run](void*) { if (run->st) run->st->reset(); })};
    pgwire::bind_complete(out_);
    return {};
}

Expected<void> Session::describe(std::string_view body)
{
    auto m = pgwire::decode_describe(body);
    if (!m) return sql_failure("08P01", "invalid Describe message");
    if (m->kind == 'S') {
        auto prep = find_statement(m->name);
        if (!prep) return sql_failure("26000", std::format("prepared statement \"{}\" does not exist", m->name));
        const auto& p = *prep;
        std::vector<uint32_t> oids;
        const size_t n = p.empty ? p.declared.size() : std::max(p.st->param_count(), p.declared.size());
        for (size_t i = 0; i < n; i++) {
            uint32_t o = i < p.declared.size() ? p.declared[i] : 0;
            if (o == 0) o = p.empty ? 25 : sql::result_oid(p.st->param_type(i));
            oids.push_back(o);
        }
        pgwire::parameter_description(out_, oids);
        if (returns_rows(p)) row_description(*p.st, {});
        else pgwire::no_data(out_);
        return {};
    }
    auto it = portals_.find(m->name);
    if (it == portals_.end()) {
        // An SQL cursor is a portal too (PostgreSQL's; psycopg's named cursors
        // describe theirs so): its columns, as a FETCH of it gives them.
        if (!m->name.empty()) {
            // The session's cursors only: no lock needed, as SET's.
            auto st = db_->prepare("FETCH FORWARD 0 FROM " + sql::sql_ident(m->name));
            if (st) {
                row_description(*st, {});
                return {};
            }
        }
        return sql_failure("34000", std::format("portal \"{}\" does not exist", m->name));
    }
    if (returns_rows(*it->second.prep)) row_description(*it->second.prep->st, it->second.formats);
    else pgwire::no_data(out_);
    return {};
}

Expected<void> Session::execute(std::string_view body)
{
    auto m = pgwire::decode_execute(body);
    if (!m) return sql_failure("08P01", "invalid Execute message");
    auto it = portals_.find(m->portal);
    if (it == portals_.end()) return sql_failure("34000", std::format("portal \"{}\" does not exist", m->portal));
    auto& portal = it->second;
    auto& p = *portal.prep;
    if (p.empty) {
        pgwire::empty_query_response(out_);
        return {};
    }
    err_text_ = p.text;
    err_offset_ = 0;
    entry.set_client_query(p.text);   // pg_stat_activity's: the Parse's text (Q-R26)
    if (p.kind == SK::deallocate) {
        if (db_->transaction_status() == 'E' && held) {
            return sql_failure("25P02", "current transaction is aborted, commands ignored until end of transaction block");
        }
        // The portal and its statement may go with the rest: not used after.
        const auto keep = portal.prep;
        LOGOS_TRY(auto tag, deallocate(keep->target));
        pgwire::command_complete(out_, tag);
        return {};
    }
    // LISTEN, UNLISTEN, NOTIFY in an extended batch are its implicit
    // transaction's: delivered at its end, none if it fails (Q-R26: they were
    // delivered at once, a failing batch's too, duplicates not folded).
    const bool batch_txn = p.kind == SK::listen || p.kind == SK::unlisten || p.kind == SK::notify;
    if (lock_free(p.kind) && !batch_txn && !held) {
        // The batch's implicit block: SET LOCAL lasts to its Sync, a failure
        // undoes its SETs (Q-R27).
        if (!batch_snapshot_) batch_snapshot_ = snapshot();
        return std::invoke([&]() -> Expected<void> {
            db_->set_implicit_block(true, true);
            struct Off {
                sql::Database& db;
                ~Off() { db.set_implicit_block(false); }
            } off{*db_};
            auto& st = *p.st;
            auto before = db_->reported();
            LOGOS_TRY_VOID(stream_rows(st, portal.formats).transform([](int64_t) {}));
            portal.done = true;
            send_notices(st);
            pgwire::command_complete(out_, st.tag());
            after_statement(p.kind, &before);
            return {};
        });
    }
    LOGOS_TRY_VOID(enter());
    auto& st = *p.st;
    // An aborted transaction runs no portal but its end's, a started or a
    // finished one neither (Q-R32: a suspended portal went on returning rows).
    if (db_->transaction_status() == 'E' && p.kind != SK::rollback && p.kind != SK::commit && p.kind != SK::rollback_to) {
        return sql_failure("25P02", "current transaction is aborted, commands ignored until end of transaction block");
    }
    // A portal of rows: its tag counts this Execute's rows (PostgreSQL's), a
    // finished one's none (Q-R32: the whole run's again; Q-R38: a DML
    // RETURNING's too). One of no rows run again is 55000, PORTAL_MULTI_QUERY's
    // (Q-R38: its tag again).
    auto counted = [](std::string tag, int64_t n) {
        const size_t sp = tag.rfind(' ');
        if (sp != std::string::npos && sp + 1 < tag.size() &&
            std::all_of(tag.begin() + ptrdiff_t(sp) + 1, tag.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            tag = tag.substr(0, sp + 1) + std::to_string(n);
        }
        return tag;
    };
    if (portal.done) {
        if (st.column_count() == 0) return sql_failure("55000", std::format("portal \"{}\" cannot be run", m->portal));
        pgwire::command_complete(out_, counted(st.tag(), 0));
        return {};
    }
    std::optional<std::vector<std::pair<std::string, std::string>>> before;
    if (!portal.started) {
        bool skip = false;
        // PostgreSQL's: a batch's first CALL or DO may COMMIT, it is in no transaction block yet.
        const bool commits = (p.kind == SK::call || p.kind == SK::do_block) && !implicit_ && db_->transaction_status() == 'I' && db_->ends_transactions(p.text);
        // changes_of is in none.
        if (!commits && !(st.listens() && !implicit_ && db_->transaction_status() == 'I')) { LOGOS_TRY_VOID(before_statement(p.kind, skip)); }
        if (skip) {
            portal.done = true;
            pgwire::command_complete(out_, "BEGIN");
            return {};
        }
        portal.started = true;
        if (p.kind == SK::set || p.kind == SK::discard) before = db_->reported();   // DISCARD ALL: RESET ALL's
        LOGOS_TRY_VOID(copy_start(st));
    }
    const bool rows = st.column_count() > 0;
    int32_t sent = 0;
    // No row limit: streamed (rows not kept; a portal suspended before: the
    // rows left). A limit: the rows kept, the portal suspended at it.
    if (m->max_rows > 0 && st.listens()) {
        return sql_failure("0A000", "changes_of gives its rows as they come, not some at a time: ask for all of them (a driver's fetch size 0)");
    }
    if (m->max_rows <= 0) {
        LOGOS_TRY(const int64_t n, stream_rows(st, portal.formats));
        sent = int32_t(n);
    }
    else while (true) {
        if (rows && m->max_rows > 0 && sent == m->max_rows) {
            pgwire::portal_suspended(out_);
            portal.suspended = true;
            return {};
        }
        LOGOS_TRY(bool more, step(st));
        if (!more) break;
        LOGOS_TRY_VOID(data_row(st, portal.formats));
        sent++;
        if (out_.size() > 65536) {
            LOGOS_TRY_VOID(flush());
        }
    }
    portal.done = true;
    send_notices(st);
    copy_end(st);
    pgwire::command_complete(out_, portal.suspended && rows ? counted(st.tag(), sent) : st.tag());
    after_statement(p.kind, before ? &*before : nullptr);
    if (p.kind == SK::rollback_to) {
        // ROLLBACK TO ends the portals of the subtransactions it undoes
        // (Q-R32: a portal over a table whose CREATE it undid went on). Their
        // savepoints are not tracked: all but this one end.
        std::erase_if(portals_, [&](const auto& kv) { return &kv.second != &portal; });
    }
    if (p.kind == SK::discard && st.tag() == "DISCARD ALL") {
        discard_protocol(&portal);   // this portal and its statement kept to the return
        return {};
    }
    // A transaction's end ends its portals (PostgreSQL's), a batch's COMMIT
    // too, not only its Sync (Q-R9).
    if ((p.kind == SK::commit || p.kind == SK::rollback) && !db_->in_transaction()) {
        const auto keep = portal.prep;
        portals_.clear();
    }
    return {};
}

Expected<void> Session::close(std::string_view body)
{
    auto m = pgwire::decode_close(body);
    if (!m) return sql_failure("08P01", "invalid Close message");
    if (m->kind == 'S') {
        // The statement's portals go with it (PostgreSQL's).
        if (auto it = preps_.find(m->name); it != preps_.end()) drop_statement(it);
    }
    else {
        portals_.erase(m->name);
    }
    pgwire::close_complete(out_);
    return {};
}

std::shared_ptr<Session::Prep> Session::find_statement(const std::string& name)
{
    if (auto it = preps_.find(name); it != preps_.end()) return it->second;
    if (name.empty()) return nullptr;
    auto st = db_->find_prepared(name);
    if (!st) return nullptr;
    // PREPARE's: its statement's kind from its text (PREPARE name AS statement).
    auto p = std::make_shared<Prep>();
    p->text = st->text();
    if (auto stmts = sql::parse_sql(p->text); stmts && stmts->size() == 1 && (*stmts)[0]->kind == sql::SK::prepare) {
        if (const auto in = sql::inner_of(*(*stmts)[0])) p->kind = in->kind;   // M4 B6d: the item's
    }
    for (size_t i = 0; i < st->param_count(); i++) p->declared.push_back(0);
    p->st = std::move(*st);
    preps_[name] = p;
    return p;
}

std::map<std::string, std::shared_ptr<Session::Prep>>::iterator Session::drop_statement(
    std::map<std::string, std::shared_ptr<Prep>>::iterator it)
{
    for (auto pi = portals_.begin(); pi != portals_.end();) {
        pi = pi->second.origin == it->second ? portals_.erase(pi) : std::next(pi);
    }
    if (!it->first.empty()) db_->drop_prepared(it->first);
    return preps_.erase(it);
}

void Session::discard_protocol(const Portal* keep)
{
    // (The running portal holds its statements: they go with it.)
    std::erase_if(portals_, [&](const auto& kv) { return &kv.second != keep; });
    std::erase_if(preps_, [](const auto& kv) { return !kv.first.empty(); });
}

Expected<std::string> Session::deallocate(const std::string& name)
{
    if (name.empty()) {
        for (auto it = preps_.begin(); it != preps_.end();) it = it->first.empty() ? std::next(it) : drop_statement(it);
        db_->drop_prepared("");
        return std::string("DEALLOCATE ALL");
    }
    auto it = preps_.find(name);
    if (it != preps_.end()) {
        drop_statement(it);
        return std::string("DEALLOCATE");
    }
    // PREPARE's, not used by the protocol yet.
    if (db_->drop_prepared(name)) return std::string("DEALLOCATE");
    return sql_failure("26000", std::format("prepared statement \"{}\" does not exist", name));
}

Expected<void> Session::sync()
{
    if (held) {
        if (auto r = end_implicit(!ignore_till_sync_); !r) error(r.error());
    }
    if (auto snap = std::exchange(batch_snapshot_, std::nullopt)) {
        if (ignore_till_sync_) restore(*snap);
        else db_->end_implicit_block();
    }
    ignore_till_sync_ = false;
    extended_ = false;
    portals_.erase("");
    // The unnamed statement keeps no values past the batch (Q-R32: a 100 MB
    // Bind's held while the session idled), when no portal runs it.
    if (auto it = preps_.find(""); it != preps_.end() && it->second.use_count() == 1 && it->second->st) {
        it->second->st->reset();
        it->second->st->clear_bindings();
    }
    return ready();
}

// ---- the server

namespace {

// `fn` on thread `cpu` (here when it is this one), this fiber waiting.
template <typename Fn>
auto on(int cpu, Fn&& fn) -> decltype(fn())
{
    if (reactor::engine().cpu() == cpu) return fn();
    return reactor::engine().run_at(cpu, std::forward<Fn>(fn));
}

bool name_char(uint8_t c, size_t i)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           (c == '.' && i > 0);
}

// A database's name as its file's (docs/msqld-databases-design.md, D1):
// A-Z a-z 0-9 _ - . kept (not a leading '.'), any other byte %XX.
std::string encode_name(std::string_view name)
{
    std::string r;
    for (size_t i = 0; i < name.size(); i++) {
        const auto c = uint8_t(name[i]);
        if (name_char(c, i)) r.push_back(char(c));
        else r += std::format("%{:02X}", unsigned(c));
    }
    return r;
}

// A file's name (without .mdb) as a database's; none: not one encode_name
// makes (a file not ours).
std::optional<std::string> decode_name(std::string_view file)
{
    std::string r;
    for (size_t i = 0; i < file.size(); i++) {
        if (file[i] != '%') {
            r.push_back(file[i]);
            continue;
        }
        unsigned v = 0;
        if (i + 2 >= file.size()) return std::nullopt;
        auto [p, ec] = std::from_chars(file.data() + i + 1, file.data() + i + 3, v, 16);
        if (ec != std::errc{} || p != file.data() + i + 3) return std::nullopt;
        r.push_back(char(v));
        i += 2;
    }
    if (r.empty() || encode_name(r) != file) return std::nullopt;
    return r;
}

// The actors of the database in `file` (docs/reeve-actors-design.md, 8).
std::string actors_dir(const std::string& file)
{
    return (file.ends_with(".mdb") ? file.substr(0, file.size() - 4) : file) + ".actors";
}

// While a DROP or a RENAME goes on, the directory has a name that no database's name gives (encode_name): what
// the database's file says decides, after a crash, which way it goes.
constexpr std::string_view Gone = "%gone.actors", To = "%to%", Actors = ".actors";

// PostgreSQL's FirstNormalObjectId: a created database's OID is from it.
constexpr uint32_t FirstNormalOid = 16384;

}

Server::Server(ServerOptions options):
    options_(std::move(options)), cpus_allowed_(actors::usable_cpus()),
    main_(reactor::engine().cpu()), cpus_(reactor::engine().cpu_num()), homes_(size_t(cpus_)), local_(size_t(cpus_)),
    workers_(std::make_unique<Worker[]>(size_t(cpus_)))
{
    // Discovered before a thread is bound: a bound thread's affinity is its domain's.
    topology_ = reactor::discover_topology();
}

std::string Server::file_of(std::string_view name) const
{
    return (std::filesystem::path(options_.data) / (encode_name(name) + ".mdb")).string();
}

Expected<void> Server::open()
{
    if (!many()) {
        LOGOS_TRY(single_, host({}, options_.db, 0));
        divide_caches();
        start_actors(single_);
        return {};
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    LOGOS_TRY(held_, hold_directory(options_.data));
    if (!options_.makes_group) {
        LOGOS_TRY(begins_, begins_in_group(options_.group, options_.data, [this](uint32_t oid, const std::string& name) { return group_file(oid, name); }));
        if (begins_ && options_.no_sync) return make_error(ErrorCode::INVALID_ARGUMENT, "{} is of a group, which does not go with --no-sync: a commit that others count on is durable", options_.data);
    }
    const bool group = options_.group.there();
    if (fs::create_directories(options_.data, ec)) { LOGOS_TRY_VOID(store::flush_directory(fs::path(options_.data).parent_path())); }
    if (ec) return make_error(ErrorCode::IO, "{}: {}", options_.data, ec.message());
    if (!held_) { LOGOS_TRY(held_, hold_directory(options_.data)); }
    LOGOS_TRY_VOID(dropped_files());
    // The directory's databases (D1); `postgres` in an empty one.
    std::vector<std::pair<std::string, std::string>> found;
    for (const auto& e: fs::directory_iterator(options_.data, ec)) {
        const auto f = e.path().filename().string();
        // A CREATE cut short by a crash (A-R10: its file stayed, a TEMPLATE
        // copy's as large as its source).
        if (f.ends_with(".mdb.new") && e.is_regular_file()) {
            std::error_code rec;
            fs::remove(e.path(), rec);
            std::fprintf(stderr, "msqld: %s: a CREATE DATABASE's file left by a crash, %s\n", e.path().c_str(),
                         rec ? rec.message().c_str() : "removed");
            continue;
        }
        if (!f.ends_with(".mdb") || !e.is_regular_file()) continue;
        auto name = decode_name(std::string_view(f).substr(0, f.size() - 4));
        if (!name) {
            std::fprintf(stderr, "msqld: %s: not a database's file name, skipped\n", e.path().c_str());
            continue;
        }
        found.emplace_back(std::move(*name), e.path().string());
    }
    if (ec) return make_error(ErrorCode::IO, "{}: {}", options_.data, ec.message());
    if (begins_ && begins_->at.begins) {
        if (!found.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "server {} gets its databases from its group, and {} was put into its directory", options_.group.self, found.front().second);
        }
        std::fprintf(stderr, "msqld: server %llu has nothing yet, and gets its databases from its group\n", (unsigned long long)options_.group.self);
        return open_group();
    }
    if (found.empty() && group) return make_error(ErrorCode::INVALID_ARGUMENT, "{} has no databases", options_.data);
    LOGOS_TRY_VOID(lacks_no_roles(!found.empty()));
    if (found.empty()) found.emplace_back("postgres", file_of("postgres"));
    if (auto r = recover_actors(); !r) {     // a database whose actors it is about says so when they are asked for
        std::fprintf(stderr, "msqld: %s\n", to_string(r.error()).c_str());
    }
    // postgres first: of two databases of one OID it keeps its own.
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return std::pair(a.first != "postgres", a.first) < std::pair(b.first != "postgres", b.first);
    });
    std::vector<std::shared_ptr<Hosted>> again;
    std::set<uint32_t> oids;
    uint32_t next = FirstNormalOid;
    struct Closed {
        std::string name, path;
        Error why;
    };
    std::vector<Closed> closed;
    for (auto& [name, path]: found) {
        auto hosted = host(name, path, 0);
        if (!hosted && group && begins_->id.server && !options_.group.ends) {
            // Another server gives it.
            std::fprintf(stderr, "msqld: database %s can't be opened, and is asked of the other servers: %s\n", name.c_str(), to_string(hosted.error()).c_str());
            continue;
        }
        if (!hosted && !group && !options_.makes_group) {
            closed.push_back({name, path, std::move(hosted.error())});
            continue;
        }
        LOGOS_TRY(auto h, std::move(hosted));
        if (!oids.insert(h->oid).second) again.push_back(h);
        next = std::max(next, h->oid + 1);
        std::lock_guard lk(dbs_mutex_);
        dbs_[name] = std::move(h);
    }
    // The others are served. Without any nobody could log in.
    if (!closed.empty() && oids.empty()) return std::unexpected(std::move(closed.front().why));
    for (size_t i = 0; i < closed.size(); i++) begins_closed(UnknownOid + uint32_t(i), closed[i].name, closed[i].path, closed[i].why);
    if (group && !again.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "databases {} and another one have the OID {}: a file was put into a group's directory",
                          again.front()->name, again.front()->oid);
    }
    // L3: files copied in kept their OIDs; the later of two gets a new one.
    for (auto& h: again) {
        const uint32_t oid = next++;
        LOGOS_TRY_VOID(on(h->home, [&] { return h->db->set_database_oid(oid); }));
        std::fprintf(stderr, "msqld: database %s had the OID %u of another, now %u\n", h->name.c_str(), h->oid, oid);
        h->oid = oid;
        // Written now (A-R14: a memory store's new OID waited for the first
        // checkpoint; a kill -9 before it gave it again at every start).
        on(h->home, [&] { checkpoint_if_due(*h, true); return 0; });
    }
    if (auto r = open_cluster(); !r) {
        const std::string why = to_string(r.error());
        if (group && begins_->id.server && !options_.group.ends && begins_->at.servers.all.size() > 1 && !cluster_) {
            // Till then nobody logs in.
            std::fprintf(stderr, "msqld: the system database can't be opened, and is asked of the other servers: %s\n", why.c_str());
        }
        else if (group || cluster_ || error_code(r.error()) != ErrorCode::CORRUPT_DATA) return r;
        else {
            return make_error(ErrorCode::CORRUPT_DATA, "the system database, which has the roles, their passwords and the owners of databases, can't be opened: {}. "
                                                       "Put a whole file there, or move {} away to begin without roles", why, (fs::path(options_.data) / "global").string());
        }
    }
    divide_caches();
    if (group) return open_group();
    for (const auto& h: hosts()) start_actors(h);
    return {};
}

// ---- one of a group of servers (docs/msqld-copies-design.md, 13)

Expected<void> Server::make_group()
{
    // Until all of it is ready the directory is no group's.
    LOGOS_TRY_VOID(msqld::leave_group(options_.data));
    const auto all = hosts();
    for (const auto& h: all) {
        std::error_code ec;
        if (std::filesystem::exists(actors_dir(h->path), ec)) {
            return make_error(ErrorCode::UNSUPPORTED, "database {} has actors, and those have no copies on other servers yet", h->name);
        }
    }
    for (const auto& h: all) {
        if (auto r = on(h->home, [&] { return sql::Copies::make_member(*h->db); }); !r) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "database {} can't have copies on other servers: {}", h->name, to_string(r.error()));
        }
    }
    LOGOS_TRY_VOID(on(main_, [&] { return sql::Copies::make_member(*cluster_); }));
    return write_group_id(options_.data, {.group = UUID::make_random().to_u8().to_std_string()});
}

Expected<std::string> Server::ends_group(const std::function<bool ()>& stops)
{
    const auto& copies = *group_->copies;
    const auto began = std::chrono::steady_clock::now();
    std::string halted;
    const auto there = copies.databases().value_or(std::map<uint32_t, std::string>{});
    while (true) {
        const auto s = copies.status();
        bool all = s.settled;
        halted.clear();
        const auto look = [&](const std::string& name, const sql::Copy::Status& c) {
            if (!c.stopped.empty()) halted += std::format("\n  {} had stopped here, and lacks what came after that: {}", name, c.stopped);
            else all &= c.leads;
        };
        for (const auto& h: hosts()) {
            look("database " + h->name, on(h->home, [&] { return h->copy->status(); }));
        }
        for (const auto& [oid, name]: there) if (oid != SystemDatabase && !hosted(oid)) halted += std::format("\n  Database {} has no file here.", name);
        if (cluster_copy_) look("the system database", on(main_, [&] { return cluster_copy_->status(); }));
        if (all) break;
        if (stops()) return make_error(ErrorCode::CLOSED, "it was stopped");
        // Entries are taken as long as there are some. What is wrong with the log does not pass.
        if (!s.trouble.empty() && std::chrono::steady_clock::now() - began > std::chrono::seconds(20)) return make_error(ErrorCode::IO, "{}", s.trouble);
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    }
    const auto& at = begins_->at;
    std::string others;
    for (const auto& [id, one]: at.servers.all) if (id != at.server) others += std::format("{}{} at {}", others.empty() ? "" : ", ", id, shown(one));
    const auto s = copies.status();
    return std::format("server {} gives up its group {}{}{}.\n"
                       "  Its log ended with the entry {} of the term {}, and all of it is in the databases. All up to the entry {} was surely confirmed; of what came after that "
                       "some may be there that no client was told of, and the other servers may have more.{}",
                       at.server, begins_->id.group, others.empty() ? "" : ", which had also the servers ", others, s.found, s.found_term, at.index, halted);
}

Expected<void> Server::open_group()
{
    LOGOS_TRY(group_, GroupPart::open(options_.group, *begins_, options_.data, main_, [this](uint32_t oid) {
        // It was given up, so it is closed.
        const std::string file = closed_file(oid);
        std::error_code ec;
        if (!file.empty()) std::filesystem::remove(file, ec);
    }));
    if (const auto known = group_->copies->databases()) {
        for (const auto& h: hosts()) {
            if (known->contains(h->oid)) continue;
            unknown_files_[h->oid] = h->path;
            {
                std::lock_guard lk(dbs_mutex_);
                dbs_.erase(h->name);
            }
            unhost(*h);
        }
    }
    for (const auto& [oid, name]: group_->copies->databases().value_or(std::map<uint32_t, std::string>{})) {
        if (oid != SystemDatabase && !hosted(oid)) not_here(oid, name);
    }
    for (const auto& h: hosts()) {
        LOGOS_TRY(h->copy, on(h->home, [&] { return group_->copies->attach(h->oid, *h->db, copy_hooks(h), h->name); }));
    }
    if (cluster_) { LOGOS_TRY_VOID(attach_cluster(Attach::start)); }      // else the group knows that it lacks it
    // It waits for threads, this one among them.
    LOGOS_TRY_VOID(reactor::engine().run_in_thread_pool([&] { return group_->copies->start(); }));
    for (const auto& h: hosts()) run_copy(h);
    if (cluster_) run_copy(nullptr);
    on(main_, [&] {
        statements_ = fibers::fiber(fibers::attributes{"msqld databases", 8u << 20}, [this] { run_statements(); });
        return 0;
    });
    // Now it has a state's file, and is not to begin without one again.
    if (auto& id = begins_->id; !id.server || id.joins) {
        id.server = options_.group.self;
        id.joins = false;
        LOGOS_TRY_VOID(write_group_id(options_.data, id));
    }
    return {};
}

std::optional<std::string> Server::gets_nobody_in() const
{
    if (!group_) return std::nullopt;
    const auto s = group_->copies->status();
    if (s.removed) return "This server was removed from its group.";
    if (s.begins) return s.trouble.empty() ? "This server gets its databases from another one of the group." : s.trouble;
    return std::nullopt;
}

Expected<void> Server::attach_cluster(Attach how)
{
    sql::Copy::Hooks hooks;
    hooks.stopped = [this](const std::string& why) {
        std::fprintf(stderr, "msqld: the copy of the system database on this server has stopped: %s\n", why.c_str());
        for (const auto& h: hosts()) {
            end_all(*h, group_->copies->status().removed ? "terminating connection: this server was removed from its group"
                                                         : "terminating connection: the copy of the roles on this server has stopped");
        }
    };
    return on(main_, [&]() -> Expected<void> {
        auto& copies = *group_->copies;
        LOGOS_TRY(auto c, how == Attach::start   ? copies.attach(SystemDatabase, *cluster_, std::move(hooks))
                          : how == Attach::given ? copies.attach_new(SystemDatabase, *cluster_, std::move(hooks))
                                                 : copies.attach_again(SystemDatabase, *cluster_, std::move(hooks)));
        const std::lock_guard lk(cluster_mutex_);
        cluster_copy_ = std::move(c);
        return {};
    });
}

void Server::run_copy(const std::shared_ptr<Hosted>& h)
{
    on(h ? h->home : main_, [&] {
        (h ? h->copying : cluster_copying_) = fibers::fiber(fibers::attributes{"msqld copy", 8u << 20}, [c = h ? h->copy : cluster_copy_] { c->run(); });
        return 0;
    });
}

std::string Server::group_file(uint32_t oid, const std::string& name) const
{
    return oid == SystemDatabase ? (std::filesystem::path(options_.data) / "global" / "catalog.mdb").string() : file_of(name);
}

// Another server's files take the places of those here (docs/msqld-copies-design.md, 16.3).
void Server::take_state(const sql::Copies::Given& given)
{
    static const std::string why = "terminating connection: this server gets the database from another one";
    takes_state_ = true;
    for (const auto& h: hosts()) {
        if (given.stays.contains(h->oid)) continue;
        if (const auto it = given.serves.find(h->oid); it != given.serves.end()) not_here(h->oid, it->second);     // msql_copies goes on telling of it
        unhost_copy(h, why);
    }
    // Of statements that the state has, or that come again.
    for (const auto& [oid, path]: std::exchange(unknown_files_, {})) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    const bool system = given.serves.contains(SystemDatabase);
    if (system && cluster_) {
        // No database has a session of it any more.
        close_cluster();
    }
    sql::Copies::Made made;
    std::vector<std::shared_ptr<Hosted>> opened;
    // The files are here, and another copy would not be better: a disk that fails is waited for. The databases that stay are served meanwhile.
    auto r = patiently("the files that came from another server can't be put in their places", -1, [&]() -> Expected<void> {
        LOGOS_TRY_VOID(reactor::engine().run_in_thread_pool([&] {
            return sql::Copies::put_incoming((std::filesystem::path(options_.data) / "global").string(), [this](uint32_t oid, const std::string& name) { return group_file(oid, name); });
        }));
        return names_changed();
    });
    if (r && system) {
        r = patiently("the system database came from another server and can't be opened", -1, [&]() -> Expected<void> {
            LOGOS_TRY_VOID(open_cluster());
            auto attached = attach_cluster(Attach::given);
            if (!attached) close_cluster();
            return attached;
        });
        if (r) made.emplace_back(SystemDatabase, cluster_copy_);
    }
    const std::string failed = r ? "" : sql::sql_message(r.error());
    if (r) {
        for (const auto& [oid, name]: given.serves) {
            if (oid == SystemDatabase) continue;
            std::shared_ptr<Hosted> h;
            const auto opens = patiently(std::format("database {} came from another server and can't be opened", name), 3, [&]() -> Expected<void> {
                LOGOS_TRY(h, host_copy(name, file_of(name), oid));
                return {};
            });
            if (!opens) {
                not_here(oid, name);
                continue;
            }
            made.emplace_back(oid, h->copy);
            opened.push_back(std::move(h));
        }
    }
    if (!r) std::fprintf(stderr, "msqld: the state of another server is not in its place, and the next start goes on with it: %s\n", failed.c_str());
    group_->copies->done(given, std::move(made), failed);
    if (!failed.empty()) return;            // nobody logs in
    if (system) run_copy(nullptr);
    for (const auto& h: opened) run_copy(h);
    {
        // What was not here has come, or is no more. At once: a database that is neither here nor missing would be none (msql_copies).
        const std::lock_guard lk(dbs_mutex_);
        std::erase_if(not_here_, [&](const auto& d) { return !given.serves.contains(d.first) || std::ranges::contains(opened, d.first, &Hosted::oid); });
        for (const auto& h: opened) dbs_[h->name] = h;
    }
    for (const auto& [oid, name]: given.serves) has_come(oid);
    {
        const std::lock_guard lk(dbs_mutex_);
        std::erase_if(sick_, [&](const auto& s) { return s.second.closed && !given.serves.contains(s.first) && !given.stays.contains(s.first); });
    }
    for (const auto& h: opened) divide_caches(h);
    takes_state_ = false;
}

sql::Copy::Hooks Server::copy_hooks(const std::shared_ptr<Hosted>& h)
{
    static const std::string elsewhere = "terminating connection: another server is to write this database";
    const std::weak_ptr<Hosted> w = h;
    return {
        .lost = [this, w] {
            const auto h = w.lock();
            for (const int32_t pid: h->copy->listeners()) (void)signal(pid, true, elsewhere);
        },
        .end_writers = [this, w] {
            const auto h = w.lock();
            if (const auto pid = h->copy->writer(); pid && *pid) (void)signal(*pid, true, elsewhere);
        },
        .stopped = [this, w](const std::string& why) {
            const auto h = w.lock();
            std::fprintf(stderr, "msqld: the copy of database %s on this server has stopped: %s\n", h->name.c_str(), why.c_str());
            end_all(*h, group_->copies->status().removed ? "terminating connection: this server was removed from its group"
                                                         : "terminating connection: the copy of the database on this server has stopped");
        },
    };
}

bool Server::leads_group() const { return on(main_, [&] { return cluster_copy_ && cluster_copy_->status().leads; }); }

Unexpected Server::not_led(std::string_view what)
{
    return sql_failure("25006", std::format("cannot execute {}: this server does not lead its group", what));
}

// What earlier leaders have said of databases is done here, and seen in dbs_: a new one would get a name or an OID that is taken. With ddl_.
Expected<void> Server::settled(const Hosted& from, std::string_view what)
{
    if (!group_) return {};
    while (leads_group()) {
        if (std::unique_lock closes(replacing_, std::try_to_lock); closes && group_->copies->status().settled) return {};
        // The statements' fiber may wait for this session to end.
        if (stopping_ || !serves(from)) return sql_failure("57P01", "terminating connection due to administrator command");
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
    }
    return not_led(what);
}

std::shared_ptr<Hosted> Server::hosted(uint32_t oid) const
{
    for (auto& h: hosts()) if (h->oid == oid) return h;
    return nullptr;
}

bool Server::is_not_here(std::string_view name) const
{
    const std::lock_guard lk(dbs_mutex_);
    return std::ranges::any_of(not_here_, [&](const auto& d) { return d.second == name; });
}

void Server::not_here(uint32_t oid, const std::string& name)
{
    const std::lock_guard lk(dbs_mutex_);
    if (name.empty()) not_here_.erase(oid);
    else not_here_[oid] = name;
}

// ---- Statements on databases in a group (docs/msqld-copies-design.md, 16)

void Server::run_statements()
{
    while (auto given = group_->copies->next()) {
        const std::unique_lock closes(replacing_);
        if (given->state) {
            take_state(*given);
            continue;
        }
        auto h = do_statement(given->statement);
        if (!h) {
            const auto why = sql::sql_message(h.error());
            std::fprintf(stderr, "msqld: a statement on the database with OID %u can't be done here: %s\n", given->statement.oid, why.c_str());
            if (!given->statement.name.empty()) not_here(given->statement.oid, given->statement.name);
            group_->copies->done(*given, {}, why);
            continue;
        }
        if (!*h) not_here(given->statement.oid, {});
        sql::Copies::Made made;
        if (*h) made.emplace_back((*h)->oid, (*h)->copy);
        const std::string dropped = std::exchange(dropped_file_, {});
        if (group_->copies->done(*given, std::move(made)) && !dropped.empty()) {
            std::error_code ec;
            std::filesystem::remove(dropped, ec);        // else the next start does it
        }
        if (!*h) {
            divide_caches();
            continue;
        }
        run_copy(*h);
        // On the server that leads whoever made it writes to it at once.
        const auto till = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        const auto ready = [&] {
            return (*h)->copy->usable() && (!leads_group() || on((*h)->home, [&] { return (*h)->copy->status().leads; }));
        };
        while (!ready() && !group_->copies->takes_state() && std::chrono::steady_clock::now() < till) fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
        divide_caches(*h);
        std::lock_guard lk(dbs_mutex_);
        not_here_.erase((*h)->oid);
        dbs_[(*h)->name] = *h;
    }
}

Expected<void> Server::wait_hosted(uint32_t oid)
{
    for (int i = 0; i < 30000; i++) {
        if (const auto h = hosted(oid); h && !h->closed) return {};
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
    }
    return sql_failure("58030", "the database is not served yet");
}

Expected<std::shared_ptr<Hosted>> Server::host_copy(const std::string& name, const std::string& path, uint32_t oid, Attach how)
{
    LOGOS_TRY(auto h, host(name, path, 0));
    if (h->oid != oid) {
        const auto has = h->oid;
        unhost(*h);
        return make_error(ErrorCode::CORRUPT_DATA, "{} has the OID {}, and not {}", path, has, oid);
    }
    auto c = on(h->home, [&] {
        return how == Attach::again ? group_->copies->attach_again(oid, *h->db, copy_hooks(h)) : group_->copies->attach_new(oid, *h->db, copy_hooks(h));
    });
    if (!c) {
        unhost(*h);
        return std::unexpected(std::move(c.error()));
    }
    h->copy = std::move(*c);
    return h;
}

// Its sessions end first, however long that takes: the group has said that it goes.
void Server::unhost_copy(const std::shared_ptr<Hosted>& h, const std::string& why)
{
    for (int i = 0;; i++) {
        {
            std::lock_guard lk(dbs_mutex_);
            h->closed = true;
            if (h->pids.empty()) break;
        }
        if (i % 100 == 0) end_all(*h, why);
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    }
    h->copy->stop();
    on(h->home, [&] {
        if (h->copying.joinable()) (void)h->copying.join();
        return 0;
    });
    {
        std::lock_guard lk(dbs_mutex_);
        if (const auto it = dbs_.find(h->name); it != dbs_.end() && it->second == h) dbs_.erase(it);
    }
    unhost(*h);
}

Expected<std::string> Server::make_file(const sql::DatabaseStatement& s, const Hosted* from)
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(options_.data) / "global";
    const std::string path = (dir / (s.mark + ".made")).string(), aside = path + ".new";
    std::error_code ec;
    if (fs::exists(path, ec)) return path;          // of the server that led, or of a start before this one
    fs::remove(aside, ec);
    auto r = on(from ? from->home : main_, [&]() -> Expected<void> {
        if (from) { LOGOS_TRY_VOID(from->db->copy_to(aside)); }
        LOGOS_TRY(auto db, sql::Database::open(aside, sql::StoreKind::oltp));
        LOGOS_TRY_VOID(db.set_database_oid(s.oid));
        if (db.locale() != s.locale) {
            LOGOS_TRY_VOID(db.set_locale(s.locale));
        }
        LOGOS_TRY_VOID(sql::Copies::make_member(db));
        return db.close();
    });
    if (r) {
        fs::rename(aside, path, ec);
        if (ec) r = make_error(ErrorCode::IO, "{}: {}", path, ec.message());
        else r = store::flush_directory(dir);
    }
    if (!r) {
        fs::remove(aside, ec);
        return std::unexpected(std::move(r.error()));
    }
    return path;
}

// Of the server that leads: the file first, then the word of the group.
Expected<void> Server::make_in_group(sql::DatabaseStatement s, const std::shared_ptr<Hosted>& from, const std::function<Expected<void>(uint32_t oid)>& own)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    // Left by statements that nobody confirmed.
    for (const auto& e: fs::directory_iterator(fs::path(options_.data) / "global", ec)) {
        std::error_code none;
        if (e.path().filename().string().contains(".made")) fs::remove(e.path(), none);
    }
    s.mark = UUID::make_random().to_u8().to_std_string();
    // Nobody writes to the template from its copy to the entry: the other servers copy theirs as it is at the entry. It is not closed meanwhile, as for
    // a session: the lead may go, and the state of another server come.
    std::optional<sql::Database> holds;
    const int32_t pid = next_pid_++;
    struct Ends {
        Server& server;
        std::optional<sql::Database>& holds;
        const std::shared_ptr<Hosted>& from;
        int32_t pid;
        ~Ends()
        {
            if (holds) {
                on(from->home, [&] {
                    (void)holds->exec("ROLLBACK");
                    holds.reset();
                    return 0;
                });
            }
            if (from) server.detach(pid, *from);
        }
    } ends{*this, holds, from, pid};
    if (from) {
        if (!join(pid, *from)) return not_led("CREATE DATABASE");
        s.from = from->oid;
        LOGOS_TRY_VOID(on(from->home, [&]() -> Expected<void> {
            holds.emplace(from->db->session());
            LOGOS_TRY_VOID(holds->exec("BEGIN; SELECT pg_advisory_xact_lock(0)"));
            for (;;) {
                const auto st = from->copy->status();
                if (!st.leads) return not_led("CREATE DATABASE");
                s.from_number = st.number;
                if (st.shown == st.number) return {};
                fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
            }
        }));
    }
    auto file = make_file(s, from.get());
    if (!file) {
        return sql_failure(file_state(file.error()), std::format("could not create database \"{}\": {}", s.name, to_string(file.error())));
    }
    auto r = own(s.oid);
    if (r) r = group_->copies->confirm(s);
    if (!r) {
        // One whose outcome is not known may need it.
        if (sql::sqlstate(r.error()) != "40003") fs::remove(*file, ec);
        return r;
    }
    return wait_hosted(s.oid);
}

// What every server does with a statement that the group has confirmed. None: its database is gone.
Expected<std::shared_ptr<Hosted>> Server::do_statement(const sql::DatabaseStatement& s)
{
    namespace fs = std::filesystem;
    using What = sql::DatabaseStatement::What;
    static const std::string gone = "terminating connection: the database is dropped or gets another name";
    std::error_code ec;
    const auto there = hosted(s.oid);
    const auto unknown = unknown_files_.find(s.oid);
    const std::string path = s.name.empty() ? std::string() : file_of(s.name);
    switch (s.what) {
        case What::MAKE: {
            if (there) return make_error(ErrorCode::CONFLICT, "database {} has the OID {}", there->name, s.oid);
            if (unknown != unknown_files_.end()) {
                // It was made before a crash, and nobody has used it.
                const std::string has = unknown->second;
                unknown_files_.erase(unknown);
                if (has == path) return host_copy(s.name, path, s.oid);
                fs::remove(has, ec);
            }
            std::shared_ptr<Hosted> from;
            const auto file = fs::path(options_.data) / "global" / (s.mark + ".made");
            if (s.from && !fs::exists(file, ec)) {
                if (from = hosted(s.from); !from) return make_error(ErrorCode::CORRUPT_DATA, "its template, OID {}, is not here", s.from);
                for (;;) {
                    const auto st = on(from->home, [&] { return from->copy->status(); });
                    if (!st.stopped.empty()) return make_error(ErrorCode::CORRUPT_DATA, "its template {} has stopped here", from->name);
                    if (st.number > s.from_number) {
                        return make_error(ErrorCode::CORRUPT_DATA, "its template {} has transaction {} already, and is to have {}", from->name, st.number, s.from_number);
                    }
                    if (st.shown == s.from_number) break;
                    if (stopping_) return make_error(ErrorCode::CLOSED, "the server stops");
                    if (group_->copies->takes_state()) return make_error(ErrorCode::CLOSED, "the state of another server came");
                    fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
                }
            }
            LOGOS_TRY(const auto made, make_file(s, from.get()));
            if (fs::exists(path, ec)) return make_error(ErrorCode::CONFLICT, "file {} already exists", path);
            fs::rename(made, path, ec);
            if (ec) return make_error(ErrorCode::IO, "{}: {}", path, ec.message());
            LOGOS_TRY_VOID(names_changed());
            return host_copy(s.name, path, s.oid);
        }
        case What::DROP: {
            std::string file;
            if (there) {
                file = there->path;
                unhost_copy(there, gone);
            }
            else if (unknown != unknown_files_.end()) {
                file = unknown->second;
                unknown_files_.erase(unknown);
            }
            else if (file = closed_file(s.oid); !fs::exists(file, ec) && !ec) file.clear();      // it made room for a copy
            if (!file.empty()) {
                // It goes when the group's state says that it is dropped. A server that is killed before that needs it: it would lack a database, and
                // if all of them did, none could lead and tell the others to drop it.
                fs::rename(file, file + Dropped, ec);
                if (ec) return make_error(ErrorCode::IO, "{}: {}", file, ec.message());
                LOGOS_TRY_VOID(names_changed());
                dropped_file_ = file + Dropped;
            }
            has_come(s.oid);
            return nullptr;
        }
        case What::RENAME: {
            const std::string old = there ? there->path : closed_file(s.oid);
            if (old.empty()) return make_error(ErrorCode::CORRUPT_DATA, "it is not here");
            if (there && there->name == s.name) return nullptr;           // done before a crash
            if (there) unhost_copy(there, gone);
            Expected<void> r{};
            if (fs::exists(path, ec)) r = make_error(ErrorCode::CONFLICT, "file {} already exists", path);
            else {
                fs::rename(old, path, ec);
                if (ec) r = make_error(ErrorCode::IO, "{}: {}", path, ec.message());
                else r = names_changed();
            }
            if (!r) return std::unexpected(std::move(r.error()));
            LOGOS_TRY(auto h, host_copy(s.name, path, s.oid));
            has_come(s.oid);
            return h;
        }
    }
    return make_error(ErrorCode::CORRUPT_DATA, "no such statement on a database");
}

void Server::end_all(Hosted& h, const std::string& why)
{
    std::vector<int32_t> pids;
    {
        std::lock_guard lk(dbs_mutex_);
        pids.assign(h.pids.begin(), h.pids.end());
    }
    for (const int32_t pid: pids) (void)signal(pid, true, why);
}

void Server::leave_group()
{
    if (!group_) return;
    group_->copies->end_statements();
    on(main_, [&] {
        if (statements_.joinable()) (void)statements_.join();
        return 0;
    });
    for (const auto& h: hosts()) {
        if (h->copy) h->copy->stop();
    }
    if (cluster_copy_) {
        cluster_copy_->stop();
        on(main_, [&] {
            if (cluster_copying_.joinable()) (void)cluster_copying_.join();
            return 0;
        });
    }
    for (const auto& h: hosts()) {
        if (!h->copy) continue;
        on(h->home, [&] {
            if (h->copying.joinable()) (void)h->copying.join();
            return 0;
        });
    }
    auto r = reactor::engine().run_in_thread_pool([&] { return group_->copies->stop(); });
    if (!r) std::fprintf(stderr, "msqld: the group's state is not written: %s\n", to_string(r.error()).c_str());
}

std::vector<sql::CopyRow> Server::copy_rows() const
{
    std::vector<sql::CopyRow> r;
    const auto compared = group_->copies->status().compared;
    const auto add = [&](const std::string& name, uint32_t oid, int home, const std::shared_ptr<sql::Copy>& copy) {
        // On its thread alone: with the state of another server it goes, and comes anew.
        auto there = on(home, [&] { return copy ? std::optional(std::pair(copy->status(), copy->place())) : std::nullopt; });
        if (!there) return false;
        auto& [s, place] = *there;
        if (s.leads) place.behind_ms.reset();       // it is behind nobody
        r.push_back({.name = name, .state = s.sick ? "sick" : !s.stopped.empty() ? "stopped" : s.doubt ? "starts" : s.leads ? "leads" : s.follows ? "follows" : "waits",
                     .term = int64_t(s.term), .number = int64_t(s.number), .shown = int64_t(s.shown), .stopped = s.stopped, .place = place});
        if (const auto c = compared.find(oid); c != compared.end()) {
            r.back().compared = {c->second.at, int64_t(c->second.number), int64_t(c->second.same.size()), int64_t(c->second.others.size())};
        }
        return true;
    };
    add({}, SystemDatabase, main_, cluster_copy_);
    // Both as they are at one time: a database goes from one to the other.
    std::vector<std::shared_ptr<Hosted>> here;
    std::map<uint32_t, std::string> missing, closed;
    {
        const std::lock_guard lk(dbs_mutex_);
        for (const auto& [oid, s]: sick_) if (s.closed && !s.why.empty()) closed[oid] = s.why;       // else it was given up
        if (single_) here.push_back(single_);
        for (const auto& [name, h]: dbs_) here.push_back(h);
        missing = not_here_;
    }
    for (const auto& h: here) {
        if (add(h->name, h->oid, h->home, h->copy)) {
            missing.erase(h->oid);
            continue;
        }
        const std::lock_guard lk(dbs_mutex_);       // it went meanwhile
        if (const auto it = not_here_.find(h->oid); it != not_here_.end()) missing.insert(*it);
    }
    for (const auto& [oid, name]: missing) {
        if (const auto c = closed.find(oid); c != closed.end()) {
            r.push_back({.name = name, .state = "sick", .stopped = c->second});
            continue;
        }
        r.push_back({.name = name, .state = "stopped", .stopped = "this server has no file of it that can be used, and gets it from another one"});
    }
    return r;
}

namespace {
// What is in a file that was there and is no database is damage; all else may be over at the next try.
Unexpected not_opened(const std::string& path, bool was_there, const Error& e)
{
    const auto code = error_code(e);
    const bool damage = code == ErrorCode::CORRUPT_DATA || (was_there && (code == ErrorCode::INVALID_ARGUMENT || code == ErrorCode::UNSUPPORTED));
    const std::string why = to_string(e);
    return make_error(damage ? ErrorCode::CORRUPT_DATA : ErrorCode::IO, "{}{}", why.contains(path) ? "" : path + ": ", why);
}
}   // namespace

// CL4 (docs/msqld-cluster-design.md, C1, C3): DIR/global/catalog.mdb opened
// after the databases (a head left in doubt resolved by its database's
// decision), then every database joined to it.
Expected<void> Server::open_cluster()
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(options_.data) / "global";
    std::error_code ec;
    const std::string path = (dir / "catalog.mdb").string();
    if (!fs::exists(path, ec)) {
        if (ec) return make_error(ErrorCode::IO, "{}: {}", path, ec.message());
        if (options_.group.there()) return make_error(ErrorCode::CORRUPT_DATA, "{} is not there", path);
        LOGOS_TRY_VOID(make_cluster());
    }
    auto decided = [this](const UUID& mark) {
        for (const auto& h: hosts()) {
            if (h->oid != uint32_t(mark.hi())) continue;
            const bool yes = on(h->home, [&] { return h->db->decided(mark); });
            std::fprintf(stderr, "msqld: a two-phase commit of database %s in doubt: %s\n", h->name.c_str(),
                         yes ? "kept (its database recorded it)" : "dropped (not recorded)");
            return yes;
        }
        if (const auto closed = closed_names(); !closed.empty()) {
            // A client may have been told that it is committed, and nobody that it is not.
            std::fprintf(stderr, "msqld: a two-phase commit of database OID %u in doubt: kept (that may be %s, which can't be opened)\n", unsigned(mark.hi()), closed.front().c_str());
            return true;
        }
        std::fprintf(stderr, "msqld: a two-phase commit of database OID %u in doubt: dropped (no such database)\n",
                     unsigned(mark.hi()));
        return false;
    };
    auto c = options_.group.there() ? sql::Copies::open_database(path) : sql::Database::open_cluster(path, decided);
    if (!c) return not_opened(path, true, c.error());
    tell_dropped_point("the cluster's system database", c->dropped_point());
    {
        auto store = std::make_shared<sql::Database>(std::move(*c));
        const std::lock_guard lk(cluster_mutex_);
        cluster_ = std::move(store);
    }
    const int home = main_;
    cluster_->set_cluster_runner([home](const std::function<void ()>& fn) { on(home, [&] { fn(); return 0; }); });
    if (const auto su = cluster_->cluster_superuser(); su != options_.superuser && options_.superuser != "postgres") {
        std::fprintf(stderr, "msqld: the cluster's superuser is %s (made so); --superuser %s ignored\n", su.c_str(),
                     options_.superuser.c_str());
    }
    for (const auto& h: hosts()) {
        LOGOS_TRY_VOID(join_cluster(h));
    }
    return {};
}

// The first start's: the directory has its name when all is in it.
Expected<void> Server::make_cluster()
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(options_.data) / "global", aside = dir.string() + ".new";
    std::error_code ec;
    fs::remove_all(aside, ec);                  // of a start that was cut short
    if (!ec) fs::create_directory(aside, ec);
    if (ec) return make_error(ErrorCode::IO, "{}: {}", aside.string(), ec.message());
    LOGOS_TRY_VOID(names_changed());
    {
        LOGOS_TRY(auto db, sql::Database::open_cluster((aside / "catalog.mdb").string(), {}));
        LOGOS_TRY_VOID(db.set_cluster_superuser(options_.superuser));
        LOGOS_TRY_VOID(db.close());
    }
    LOGOS_TRY_VOID(store::flush_directory(aside));
    fs::rename(aside, dir, ec);                 // an empty one may be there
    if (ec) return make_error(ErrorCode::IO, "{}: {}", dir.string(), ec.message());
    return names_changed();
}

// A directory that had roles does not begin without them, and nobody told.
Expected<void> Server::lacks_no_roles(bool has_databases) const
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(options_.data) / "global";
    std::error_code ec;
    if (options_.group.there() || !fs::exists(dir, ec) || fs::exists(dir / "catalog.mdb", ec)) return {};
    if (!has_databases && fs::is_empty(dir, ec) && !ec) return {};
    if (ec) return make_error(ErrorCode::IO, "{}: {}", dir.string(), ec.message());
    return make_error(ErrorCode::CORRUPT_DATA, "{} is not there: it has the roles, their passwords and the owners of the databases in {}. Put the file back, or move {} away to begin without roles",
                      (dir / "catalog.mdb").string(), options_.data, dir.string());
}

Expected<void> Server::join_cluster(const std::shared_ptr<Hosted>& h)
{
    if (!cluster_ || !h->db) return {};
    return on(h->home, [&] { return h->db->set_cluster(*cluster_); });
}

std::string Server::superuser() const
{
    const std::lock_guard lk(cluster_mutex_);
    return cluster_ ? cluster_->cluster_superuser() : options_.superuser;
}

// ---- pg_hba.conf (CL6)

std::string Server::hba_path() const
{
    if (!options_.hba.empty()) return options_.hba;
    if (options_.data.empty()) return {};
    const auto p = std::filesystem::path(options_.data) / "pg_hba.conf";
    std::error_code ec;
    return std::filesystem::exists(p, ec) ? p.string() : std::string();
}

namespace {

// PostgreSQL's regular expressions for /regex tokens (H-R14: std::regex's
// ECMAScript took patterns PostgreSQL refuses and matched others otherwise).
pgwire::HbaOptions hba_options(bool tls, bool certificates)
{
    pgwire::HbaOptions o;
    o.ssl = tls;
    o.client_certificates = certificates;
    o.regex.check = [](std::string_view p) { return sql::auth_regex_error(p); };
    o.regex.search = [](std::string_view p, std::string_view t) { return sql::auth_regex_search(p, t); };
    return o;
}

std::string first_error(const pgwire::HbaFile& f)
{
    for (const auto& l: f.lines) {
        if (!l.error.empty()) return std::format("{}:{}: {}", l.file, l.line, l.error);
    }
    return {};
}

}  // namespace

Expected<void> Server::load_hba()
{
    const std::string path = hba_path();
    if (path.empty()) return {};
    auto f = std::make_shared<pgwire::HbaFile>(pgwire::read_hba(path, hba_options(options_.tls != nullptr, !options_.served.client_ca.empty())));
    if (!f->ok()) return make_error(ErrorCode::INVALID_ARGUMENT, "msqld: could not load {}: {}", path, first_error(*f));
    std::lock_guard lk(hba_mutex_);
    hba_ = std::move(f);
    return {};
}

void Server::reload()
{
    (void)reload_hba();
    if (group_) group_->new_certificates();
}

bool Server::reload_hba()
{
    const std::string path = hba_path();
    std::shared_ptr<pgwire::HbaFile> f;
    if (!path.empty()) {
        f = std::make_shared<pgwire::HbaFile>(pgwire::read_hba(path, hba_options(options_.tls != nullptr, !options_.served.client_ca.empty())));
        if (!f->ok()) {
            std::fprintf(stderr, "LOG:  %s was not reloaded: %s\n", path.c_str(), first_error(*f).c_str());
            return false;
        }
    }
    std::lock_guard lk(hba_mutex_);
    // A --hba file gone: its error above; DIR/pg_hba.conf removed: the implicit rules.
    hba_ = std::move(f);
    return true;
}

std::shared_ptr<const pgwire::HbaFile> Server::hba() const
{
    std::lock_guard lk(hba_mutex_);
    return hba_;
}

std::vector<sql::Database::HbaRuleRow> Server::hba_rules() const
{
    std::vector<sql::Database::HbaRuleRow> r;
    const std::string path = hba_path();
    if (path.empty()) return r;
    const auto f = pgwire::read_hba(path, hba_options(options_.tls != nullptr, !options_.served.client_ca.empty()));
    int n = 0;
    for (const auto& l: f.lines) {
        sql::Database::HbaRuleRow row;
        row.file = l.file;
        row.line = l.line;
        row.error = l.error.empty() ? l.note : l.error;
        if (l.error.empty()) {
            // PostgreSQL's: a rule with a note (hostssl without TLS) shown,
            // without a number.
            if (l.note.empty()) row.rule_number = ++n;
            row.type = l.type;
            for (const auto& t: l.databases) row.databases.push_back(t.text);
            for (const auto& t: l.users) row.users.push_back(t.text);
            row.address = l.address;
            row.netmask = l.netmask;
            row.method = l.method;
            row.options = l.options;
        }
        r.push_back(std::move(row));
    }
    return r;
}

std::vector<std::pair<std::string, size_t>> Server::role_references(const Hosted& from, uint64_t rid) const
{
    std::vector<std::pair<std::string, size_t>> r;
    auto count = [&](const Hosted& h, const std::string& name) {
        if (&h == &from || !h.db) return;
        if (const size_t n = h.db->role_references(rid)) r.emplace_back(name, n);
    };
    std::lock_guard lk(dbs_mutex_);
    for (const auto& [name, h]: dbs_) {
        count(*h, name);
        for (const auto& [b, bh]: h->branches) {
            if (bh && !bh->pinned) count(*bh, name + "/" + b);
        }
    }
    return r;
}

Expected<std::shared_ptr<Hosted>> Server::host(std::string name, std::string path, uint32_t oid)
{
    auto h = std::make_shared<Hosted>();
    {
        // Its home: the thread of fewest homes, the main one first.
        std::lock_guard lk(dbs_mutex_);
        h->home = main_;
        for (int cpu = 0; cpu < cpus_; cpu++) {
            if (homes_[size_t(cpu)] < homes_[size_t(h->home)]) h->home = cpu;
        }
        homes_[size_t(h->home)]++;
    }
    h->name = std::move(name);
    h->path = std::move(path);
    std::error_code fec;
    const bool fresh = h->path.empty() || !std::filesystem::exists(h->path, fec);
    auto r = on(h->home, [&]() -> Expected<void> {
        // L1: a database made here now (in memory, or its file new) in the server's locale.
        if (const auto dir = actors_dir(h->path); fresh && !h->path.empty() && sql::ActorHost::there(dir)) {
            return make_error(ErrorCode::CONFLICT, "{} has the actors of another database: move it away or remove it", dir);
        }
        LOGOS_TRY(auto db, h->path.empty() ? sql::Database::open() : options_.group.there() ? sql::Copies::open_database(h->path)
                                                                 : sql::Database::open(h->path, options_.store));
        tell_dropped_point("database " + h->name, db.dropped_point());
        if (many()) db.set_name(h->name);
        if (oid) {
            LOGOS_TRY_VOID(db.set_database_oid(oid));
        }
        if (fresh && db.locale() != options_.locale) {
            LOGOS_TRY_VOID(db.set_locale(options_.locale));
        }
        h->oid = db.database_oid();
        h->shared = db.store_kind() != sql::StoreKind::memory;
        // CC8: a memory store's sessions are its home thread's fibers; they
        // wait for a writer as fibers (no database lock).
        if (!h->shared) db.set_fiber_sessions();
        if (db.has_branches()) db.set_history_retention(options_.history_retention);
        h->db = std::make_shared<sql::Database>(std::move(db));
        return {};
    });
    if (!r) {
        std::lock_guard lk(dbs_mutex_);
        homes_[size_t(h->home)]--;
        return not_opened(h->path, !fresh, r.error());
    }
    set_hooks(h);
    return h;
}

void Server::set_hooks(const std::shared_ptr<Hosted>& h)
{
    h->db->set_service_peers(services_.peers());
    h->db->set_library(deem::library());
    sql::Database::ServerHooks hooks{
        .list = [this] { return domain_rows(); },
        .workers = [this] { return worker_rows(); },
        .caches = [this] { return cache_rows(); },
        .health = [this] { return health_rows(); },
        .thread = [] { return reactor::engine().cpu(); },
        .set = [this](std::string_view spec) { return set_domains(spec); },
        .signal = [this](int32_t pid, bool terminate) { return signal(pid, terminate); },
    };
    hooks.serves_modules = !options_.served.listen.empty();
    hooks.reload_conf = [this] { reload(); return true; };   // PostgreSQL's: true (the signal sent)
    hooks.hba_file_rules = [this] { return hba_rules(); };
    // A branch, a point of history, a database in memory or on a raw device has no actors.
    const auto no_group_yet = [](const char* what) { return sql_failure("0A000", std::format("{} is not possible yet on a server that is one of a group", what)); };
    if (options_.group.there()) {
        hooks.group = [this] { return group_ ? group_->rows() : std::vector<sql::GroupRow>(); };
        hooks.copies = [this] { return copy_rows(); };
        hooks.compare_copies = [this](std::optional<std::string> database) { return compare_copies(database); };
        hooks.change_group = [this](std::optional<int64_t> goes, std::optional<std::string> comes, bool moves) { return group_->change(goes, comes, moves); };
        hooks.place = [this, w = std::weak_ptr<Hosted>(h)]() -> std::optional<sql::LogPlace> {
            const auto own = w.lock();
            if (!own || !own->copy) return std::nullopt;
            std::shared_ptr<sql::Copy> system;
            {
                const std::lock_guard lk(cluster_mutex_);
                system = cluster_copy_;
            }
            auto p = own->copy->place();
            if (system) {
                const auto s = system->place();
                p.shown = std::min(p.shown, s.shown);
                p.behind_ms = p.behind_ms && s.behind_ms ? std::optional(std::max(*p.behind_ms, *s.behind_ms)) : std::nullopt;
            }
            return p;
        };
        hooks.fresh = [this, w = std::weak_ptr<Hosted>(h)](std::chrono::steady_clock::time_point until, std::function<bool ()> gives_up) -> Expected<bool> {
            const auto own = w.lock();
            if (!own || !own->copy) return true;
            std::vector<uint32_t> of{own->oid};
            {
                const std::lock_guard lk(cluster_mutex_);
                if (cluster_copy_) of.push_back(SystemDatabase);
            }
            return group_->copies->fresh(std::move(of), until, std::move(gives_up));
        };
        hooks.actors = [no_group_yet](bool make) -> Expected<std::shared_ptr<sql::ActorHost>> {
            if (make) return no_group_yet("an actor");
            return nullptr;
        };
    }
    else if (std::error_code ec; h->branch.empty() && std::filesystem::is_regular_file(h->path, ec)) {
        std::weak_ptr<Hosted> w = h;
        hooks.actors = [this, w](bool make) { return actors_of(w.lock(), make); };
    }
    if (h->db->has_branches()) {
        // memoria_checkout (BR2): the branch's database opened now (its
        // error the statement's); the session moves to it at its ReadyForQuery.
        std::weak_ptr<Hosted> w = h;
        hooks.checkout = [this, w](int32_t, const std::string& branch) -> Expected<void> {
            auto from = w.lock();
            LOGOS_TRY(auto b, branch_host(from, branch));
            (void)b;
            return {};
        };
        // BR-L6: a branch with the server's sessions is not deleted or reset;
        // else its database is closed (here: the statement runs at home), and
        // a session that has found it and has not joined it looks again.
        hooks.close_branch = [this, w](const std::string& branch) {
            auto from = w.lock();
            std::shared_ptr<Hosted> root = from;
            if (auto p = from->parent.lock()) root = std::move(p);
            // PostgreSQL's DROP DATABASE: sessions ending are waited for, up
            // to 5 s (G-R2: a client's close just sent made it fail 55006).
            std::shared_ptr<Hosted> b;
            for (int i = 0;; i++) {
                {
                    std::lock_guard lk(dbs_mutex_);
                    auto it = root->branches.find(branch);
                    if (it == root->branches.end()) return true;
                    if (it->second->pids.empty()) {
                        b = std::move(it->second);
                        root->branches.erase(it);
                        b->closed = true;
                        break;
                    }
                }
                if (i == 50) return false;
                fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
            }
            // The threads' read contexts are the store's (its other
            // branches'): a head of this one they hold goes at their next
            // publish.
            end_clock(*b);
            b->db.reset();
            return true;
        };
    }
    if (many()) {
        // The server's work on its main thread, the calling session's
        // fiber waiting (its thread's others run). The database is the
        // session's (alive while it is).
        std::weak_ptr<Hosted> w = h;
        hooks.databases = [this] { return database_rows(); };
        hooks.closed_databases = [this] { return closed_names(); };
        hooks.create_database = [this, w](int32_t pid, const std::string& name, const std::string& templ,
                                          const std::string& locale, const std::function<Expected<void>(uint32_t oid)>& own) -> Expected<void> {
            auto from = w.lock();
            const int cpu = reactor::engine().cpu();   // the session's
            return on(main_, [&] {
                return create_database(*from, pid, name, templ, locale, [&](uint32_t oid) { return on(cpu, [&] { return own(oid); }); });
            });
        };
        hooks.drop_database = [this, w](int32_t pid, const std::string& name, bool force) -> Expected<bool> {
            auto from = w.lock();
            return on(main_, [&] { return drop_database(*from, pid, name, force); });
        };
        hooks.rename_database = [this, w](int32_t, const std::string& name, const std::string& target) -> Expected<void> {
            auto from = w.lock();
            return on(main_, [&] { return rename_database(*from, name, target); });
        };
    }
    if (many()) {
        std::weak_ptr<Hosted> w2 = h;
        hooks.role_references = [this, w2](uint64_t rid) {
            auto from = w2.lock();
            return from ? role_references(*from, rid) : std::vector<std::pair<std::string, size_t>>{};
        };
    }
    h->db->set_server_hooks(std::move(hooks));
    h->db->set_plan_budget(plan_budget_);
    // CL4: a database hosted after the start (CREATE DATABASE, a branch's)
    // joins the cluster now.
    if (cluster_) {
        if (auto j = join_cluster(h); !j) {
            std::fprintf(stderr, "msqld: %s: not joined to the cluster: %s\n", h->name.c_str(), to_string(j.error()).c_str());
        }
    }
}

std::vector<std::shared_ptr<Hosted>> Server::hosts() const
{
    std::lock_guard lk(dbs_mutex_);
    std::vector<std::shared_ptr<Hosted>> r;
    if (single_) r.push_back(single_);
    for (const auto& [n, h]: dbs_) r.push_back(h);
    return r;
}

std::vector<sql::Database::DatabaseRow> Server::database_rows() const
{
    std::lock_guard lk(dbs_mutex_);
    std::vector<sql::Database::DatabaseRow> r;
    for (const auto& [n, h]: dbs_) {
        r.push_back({n, h->oid, h->db});
        // Its branches' and points' sessions (G-R7: not in pg_stat_activity,
        // so neither cancelled nor terminated by pid from SQL).
        for (const auto& [bn, b]: h->branches) r.push_back({b->name, h->oid, b->db, true});
    }
    return r;
}

std::shared_ptr<Hosted> Server::attach(int32_t pid, const std::string& name)
{
    std::lock_guard lk(dbs_mutex_);
    std::shared_ptr<Hosted> h = single_ && !single_->closed ? single_ : nullptr;
    if (many()) {
        if (auto it = dbs_.find(name); it != dbs_.end() && !it->second->closed) h = it->second;
    }
    if (h) h->pids.insert(pid);
    return h;
}

int Server::admit_login(const std::string& db, const std::string& user, int64_t db_limit, int64_t role_limit)
{
    std::lock_guard lk(logins_mutex_);
    size_t& d = db_logins_[db];
    size_t& r = role_logins_[user];
    if (db_limit >= 0 && d + 1 > size_t(db_limit)) return 1;
    if (role_limit >= 0 && r + 1 > size_t(role_limit)) return 2;
    d++;
    r++;
    return 0;
}

void Server::release_login(const std::string& db, const std::string& user)
{
    std::lock_guard lk(logins_mutex_);
    if (auto it = db_logins_.find(db); it != db_logins_.end() && it->second && --it->second == 0) db_logins_.erase(it);
    if (auto it = role_logins_.find(user); it != role_logins_.end() && it->second && --it->second == 0) role_logins_.erase(it);
}

bool Server::join(int32_t pid, Hosted& h)
{
    std::lock_guard lk(dbs_mutex_);
    if (h.closed || !h.db) return false;
    h.pids.insert(pid);
    return true;
}

bool Server::serves(const Hosted& h) const
{
    std::lock_guard lk(dbs_mutex_);
    return !h.closed && h.db;
}

void Server::detach(int32_t pid, Hosted& h)
{
    std::lock_guard lk(dbs_mutex_);
    h.pids.erase(pid);
    // A branch's session is its store's too (a DROP DATABASE waits for it).
    if (auto p = h.parent.lock()) p->pids.erase(pid);
}

Expected<std::shared_ptr<Hosted>> Server::branch_host(const std::shared_ptr<Hosted>& from, const std::string& revision)
{
    // The store's database (its main branch's).
    std::shared_ptr<Hosted> h = from;
    if (auto p = from->parent.lock()) h = std::move(p);
    const auto at_pos = revision.find('@');
    const std::string branch = revision.substr(0, at_pos);
    if (at_pos != std::string::npos) {
        // A point: of the branch's database (a time is on that branch).
        const std::string at = revision.substr(at_pos + 1);
        LOGOS_TRY(auto base, branch_host(h, branch));
        std::optional<sql::Database> d;
        std::string key;
        auto r = on(h->home, [&]() -> Expected<void> {
            if (!base->db) return sql_failure("3D000", std::format("branch \"{}\" of database \"{}\" does not exist", branch, h->name));
            LOGOS_TRY(auto p, base->db->at(at));
            key = "@" + p.point_id();
            d.emplace(std::move(p));
            return {};
        });
        if (!r) return std::unexpected(std::move(r.error()));
        std::shared_ptr<Hosted> found;
        {
            std::lock_guard lk(dbs_mutex_);
            if (h->closed) return sql_failure("3D000", std::format("database \"{}\" does not exist", h->name));
            if (auto it = h->branches.find(key); it != h->branches.end()) found = it->second;
        }
        if (found) {
            // Open already: this session's opening let go at home.
            on(h->home, [&] { d.reset(); return 0; });
            return found;
        }
        auto b = std::make_shared<Hosted>();
        b->name = h->name + (branch.empty() ? std::string() : "/" + branch) + "@" + at;
        b->path = h->path;
        b->home = h->home;
        b->oid = h->oid;
        b->shared = h->shared;
        b->branch = key;
        b->pinned = true;
        b->parent = h;
        on(h->home, [&] {
            d->set_name(b->name);
            b->db = std::make_shared<sql::Database>(std::move(*d));
            d.reset();
            return 0;
        });
        set_hooks(b);
        std::shared_ptr<Hosted> other;
        {
            std::lock_guard lk(dbs_mutex_);
            auto [it, made] = h->branches.emplace(key, b);
            if (made) return b;
            other = it->second;
        }
        on(h->home, [&] { b->db.reset(); return 0; });
        return other;
    }
    if (branch == "main" || branch.empty()) return h;
    {
        std::lock_guard lk(dbs_mutex_);
        if (h->closed) return sql_failure("3D000", std::format("database \"{}\" does not exist", h->name));
        if (auto it = h->branches.find(branch); it != h->branches.end()) return it->second;
    }
    auto b = std::make_shared<Hosted>();
    b->name = h->name + "/" + branch;
    b->path = h->path;
    b->home = h->home;
    b->oid = h->oid;
    b->shared = h->shared;
    b->branch = branch;
    b->parent = h;
    auto r = on(h->home, [&]() -> Expected<void> {
        auto d = h->db->branch(branch);
        if (!d) {
            if (sql::sqlstate(d.error()) == "3D000") {
                return sql_failure("3D000", std::format("branch \"{}\" of database \"{}\" does not exist", branch, h->name));
            }
            return std::unexpected(std::move(d.error()));
        }
        d->set_name(b->name);
        b->db = std::make_shared<sql::Database>(std::move(*d));
        return {};
    });
    if (!r) return std::unexpected(std::move(r.error()));
    set_hooks(b);
    std::shared_ptr<Hosted> other;
    {
        std::lock_guard lk(dbs_mutex_);
        auto [it, made] = h->branches.emplace(branch, b);
        if (made) return b;
        other = it->second;
    }
    // Another session opened it meanwhile: ours closed at home.
    on(h->home, [&] { b->db.reset(); return 0; });
    return other;
}

bool Server::move_session(int32_t pid, Hosted& from, Hosted& to)
{
    std::lock_guard lk(dbs_mutex_);
    if (to.closed) return false;
    from.pids.erase(pid);
    to.pids.insert(pid);
    // The store's database keeps it (its branches' sessions are its).
    if (auto p = to.parent.lock()) p->pids.insert(pid);
    else to.pids.insert(pid);
    return true;
}

Expected<std::shared_ptr<Hosted>> Server::join_branch(int32_t pid, const std::shared_ptr<Hosted>& from, const std::string& revision)
{
    for (;;) {
        LOGOS_TRY(auto to, branch_host(from, revision));
        if (to == from || move_session(pid, *from, *to)) return to;
    }
}

Expected<std::shared_ptr<sql::ActorHost>> Server::actors_of(const std::shared_ptr<Hosted>& h, bool make)
{
    {
        std::lock_guard lk(h->actors_mutex);
        if (h->actors) return h->actors;
    }
    const auto dir = actors_dir(h->path);
    // Theirs may still have the name that a RENAME gave them: none are made anew beside those.
    if (names_left_) [[unlikely]] {
        if (auto r = recover_actors(encode_name(h->name)); !r) {
            return sql_failure("58030", std::format("the actors of database \"{}\" have a name between two: {}", h->name, to_string(r.error())));
        }
    }
    if (!make && !sql::ActorHost::there(dir)) return nullptr;
    return on(h->home, [&]() -> Expected<std::shared_ptr<sql::ActorHost>> {
        std::unique_lock one(h->actors_change);
        if (h->actors_ended || stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
        if (h->actors) return h->actors;
        sql::ActorHost::Settings s;
        s.shards = size_t(options_.actor_shards);
        s.cpus = cpus_allowed_;
        s.durable = options_.actor_durable;
        s.two_flushes = options_.commit_flushes == 2;
        s.step_limit = std::chrono::milliseconds(options_.actor_step_limit);
        s.memory_mb = size_t(options_.actor_memory);
        // It reads and flushes files, and waits for the threads that it starts.
        auto host = reactor::engine().run_in_thread_pool([&] { return sql::ActorHost::open(dir, s); });
        if (!host) return sql_failure(file_state(host.error()), std::format("the actors in {} cannot be opened: {}", dir, to_string(host.error())));
        for (const auto& [shard, why]: (*host)->dropped_points()) tell_dropped_point(std::format("the actors of database {}: shard {}", h->name, shard), why);
        {
            auto session = h->db->session();
            if (auto r = (*host)->resume(session); !r) {
                (void)reactor::engine().run_in_thread_pool([&] { return (*host)->stop(); });
                return sql_failure(file_state(r.error()), std::format("the messages to the actors in {} cannot be read: {}", dir, sql::sql_message(r.error())));
            }
        }
        h->actions = fibers::fiber(fibers::attributes{"msqld actions"}, [this, &h = *h, host = *host] { run_actions(h, host); });
        std::lock_guard lk(h->actors_mutex);
        h->actors = *host;
        return h->actors;
    });
}

void Server::start_actors(const std::shared_ptr<Hosted>& h)
{
    if (h->path.empty() || !(names_left_ || sql::ActorHost::there(actors_dir(h->path)))) return;
    // The database is served without them: a statement that wants them has the error.
    if (auto r = actors_of(h, false); !r) std::fprintf(stderr, "msqld: %s: %s\n", h->name.c_str(), sql::sql_message(r.error()).c_str());
}

// On its home thread, till the host has no more: each action on a fiber of its own, in a session of its own.
void Server::run_actions(Hosted& h, const std::shared_ptr<sql::ActorHost>& host)
{
    Places places(options_.actor_actions, options_.actor_waiting);
    while (true) {
        places.room();
        auto a = host->next();
        if (!a) break;
        places.begin();
        fibers::fiber(fibers::attributes{"msqld action", 8u << 20}, [&, a = std::move(a)]() mutable {
            {
                auto session = h.db->session();
                session.set_waiting([&places, left = false, interrupt = session.interrupt()](bool waits) mutable {
                    if (waits) left = places.leave();
                    else if (std::exchange(left, false)) places.come_back(*interrupt);
                });
                host->run(session, a);
                a.reset();
            }
            places.end();
        }).detach();
    }
    places.wait_for_all();
}

// After each change of a name in the data directory, before the next one: what is there after a power cut is then one of the states between
// them, as after a SIGKILL.
// Files of databases whose DROP was not finished in a group.
Expected<void> Server::dropped_files() const
{
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e: fs::directory_iterator(options_.data, ec)) if (e.path().filename().string().ends_with(std::string(".mdb") + Dropped)) files.push_back(e.path());
    if (ec) return make_error(ErrorCode::IO, "{}: {}", options_.data, ec.message());
    if (files.empty()) return {};
    const std::vector<std::string>* const known = begins_ && begins_->at.there ? &begins_->at.names : nullptr;
    for (const fs::path& f: files) {
        const auto name = decode_name(std::string_view(f.filename().string()).substr(0, f.filename().string().size() - std::string_view(Dropped).size() - 4));
        const fs::path was = f.parent_path() / f.stem();
        // The statement comes again if the state has the database.
        if (known && name && std::ranges::contains(*known, *name) && !fs::exists(was, ec)) fs::rename(f, was, ec);
        else fs::remove(f, ec);
        if (ec) return make_error(ErrorCode::IO, "{}: {}", f.string(), ec.message());
    }
    return names_changed();
}

Expected<void> Server::names_changed() const { return store::flush_directory(options_.data); }
// Where the change can't be taken back.
void Server::say_names_changed() const
{
    if (auto r = names_changed(); !r) {
        std::fprintf(stderr, "msqld: a power cut may bring back the names that files of databases had: %s\n", to_string(r.error()).c_str());
    }
}

void Server::end_actors(Hosted& h)
{
    on(h.home, [&] {
        std::unique_lock one(h.actors_change);
        h.actors_ended = true;
        std::shared_ptr<sql::ActorHost> host;
        {
            std::lock_guard lk(h.actors_mutex);
            host.swap(h.actors);
        }
        if (!host) return 0;
        host->end_actions();
        (void)h.actions.join();
        if (auto r = reactor::engine().run_in_thread_pool([&] { return host->stop(); }); !r) {
            std::fprintf(stderr, "msqld: the actors of %s: %s\n", h.path.c_str(), to_string(r.error()).c_str());
        }
        return 0;
    });
}

Expected<void> Server::recover_actors(std::string_view of)
{
    namespace fs = std::filesystem;
    const fs::path data = options_.data;
    std::error_code ec;
    std::vector<std::string> cut;
    for (const auto& e: fs::directory_iterator(data, ec)) {
        const auto f = e.path().filename().string();
        if (!f.ends_with(Actors) || !(f.ends_with(Gone) || f.contains(To))) continue;
        const std::string_view name = std::string_view(f).substr(0, f.ends_with(Gone) ? f.size() - Gone.size() : f.find(To));
        std::error_code dec;
        if (e.is_directory(dec) && (of.empty() || name == of || f.ends_with(std::string(To) + std::string(of) + std::string(Actors)))) cut.push_back(f);
    }
    if (ec) return make_error(ErrorCode::IO, "{}: {}", options_.data, ec.message());
    Expected<void> st{};
    for (const auto& f: cut) {
        std::string back;
        if (f.ends_with(Gone)) {
            const std::string name = f.substr(0, f.size() - Gone.size());
            // The DROP did not get to the file. Beside a directory of the name it is of a database before this one.
            if (fs::exists(data / (name + ".mdb"), ec) && !fs::exists(data / (name + std::string(Actors)), ec)) back = name;
        }
        else {
            const size_t to = f.find(To);
            const std::string name = f.substr(0, to), target = f.substr(to + To.size(), f.size() - Actors.size() - to - To.size());
            back = fs::exists(data / (name + ".mdb"), ec) ? name : target;
        }
        if (back.empty()) fs::remove_all(data / f, ec);
        else fs::rename(data / f, data / (back + std::string(Actors)), ec);
        std::fprintf(stderr, "msqld: %s: left by a crash or an error of the disk, %s\n", (data / f).c_str(),
                     ec ? ec.message().c_str() : back.empty() ? "removed" : ("now " + back + ".actors").c_str());
        if (ec && st) st = make_error(ErrorCode::IO, "{}: {}", (data / f).string(), ec.message());
    }
    if (!st) names_left_ = true;
    else if (of.empty()) names_left_ = false;
    if (!cut.empty() && st) st = names_changed();
    return st;
}

void Server::unhost(Hosted& h)
{
    end_actors(h);
    on(h.home, [&] { modules_.drop_all(h); end_clock(h); return 0; });
    // Its branches' databases first (sessions of the store's: none left).
    std::map<std::string, std::shared_ptr<Hosted>> branches;
    {
        std::lock_guard lk(dbs_mutex_);
        branches.swap(h.branches);
    }
    for (auto& [n, b]: branches) {
        on(h.home, [&] {
            end_clock(*b);
            if (auto r = b->db->close(); !r) {
                std::fprintf(stderr, "msqld: %s branch %s not written: %s\n", h.path.c_str(), n.c_str(), to_string(r.error()).c_str());
            }
            b->db.reset();
            return 0;
        });
    }
    // Every thread's read context of its store (no session of it is left).
    for (int cpu = 0; cpu < cpus_; cpu++) {
        reactor::engine().run_at_v(cpu, [&] { h.db->close_thread_reads_of(); });
    }
    on(h.home, [&] {
        h.copy.reset();             // it has a session
        if (auto r = h.db->close(); !r) {
            std::fprintf(stderr, "msqld: %s not written: %s\n", h.path.c_str(), to_string(r.error()).c_str());
        }
        h.db.reset();
        return 0;
    });
    std::lock_guard lk(dbs_mutex_);
    homes_[size_t(h.home)]--;
}

std::string Server::others_detail(size_t n)
{
    return n == 1 ? std::string("There is 1 other session using the database.")
                  : std::format("There are {} other sessions using the database.", n);
}

// PostgreSQL's CountOtherDBBackends: the database's other sessions given up
// to 5 s to end (50 times 100 ms) before a CREATE from it, a DROP or a RENAME
// is refused (A-R5: a client's sessions just ended had not yet left).
void Server::wait_others(const std::string& name, int32_t pid)
{
    for (int i = 0; i < 50; i++) {
        {
            std::lock_guard lk(dbs_mutex_);
            auto it = dbs_.find(name);
            if (it == dbs_.end() || it->second->pids.size() - it->second->pids.count(pid) == 0) return;
        }
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
    }
}

Expected<void> Server::create_database(const Hosted& from, int32_t pid, const std::string& name, const std::string& templ,
                                       const std::string& locale, const std::function<Expected<void>(uint32_t oid)>& own)
{
    std::unique_lock ddl(ddl_);
    if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
    LOGOS_TRY_VOID(settled(from, "CREATE DATABASE"));
    LOGOS_TRY_VOID(not_closed(name));
    LOGOS_TRY_VOID(not_closed(templ));
    if (!templ.empty()) wait_others(templ, pid);
    std::shared_ptr<Hosted> src;
    uint32_t oid = FirstNormalOid;
    {
        std::lock_guard lk(dbs_mutex_);
        if (dbs_.contains(name) || making_.contains(name)) {
            return sql_failure("42P04", std::format("database \"{}\" already exists", name));
        }
        if (!templ.empty() && templ != "template0" && templ != "template1") {
            auto it = dbs_.find(templ);
            if (it == dbs_.end()) return sql_failure("3D000", std::format("template database \"{}\" does not exist", templ));
            src = it->second;
            const size_t others = src->pids.size() - src->pids.count(pid);
            if (others) {
                return sql::sql_error_detail("55006", std::format("source database \"{}\" is being accessed by other users", templ),
                                             others_detail(others));
            }
        }
        for (const auto& [n, h]: dbs_) oid = std::max(oid, h->oid + 1);
        if (!group_) oid = std::max(oid, free_oid());
        if (group_) oid = std::max(oid, group_->copies->last_oid() + 1);
        making_.insert(name);
    }
    (void)from;
    struct Made {
        Server& s;
        const std::string& name;
        ~Made() { std::lock_guard lk(s.dbs_mutex_); s.making_.erase(name); }
    } made{*this, name};
    // Made aside, its OID written, then renamed in (a CREATE cut short
    // leaves a NAME.mdb.new, not a database).
    const auto path = file_of(name);
    const auto tmp = path + ".new";
    std::error_code ec;
    // What is left of a database that had the name would be taken for this one's.
    if (auto r = recover_actors(encode_name(name)); !r) {
        return sql_failure("58030", std::format("could not create database \"{}\": {}", name, to_string(r.error())));
    }
    std::filesystem::remove(tmp, ec);
    if (std::filesystem::exists(path, ec)) {
        return sql_failure("58P02", std::format("file \"{}\" already exists", path));
    }
    if (const auto dir = actors_dir(path); std::filesystem::exists(dir, ec)) {
        return sql_failure("58P02", std::format("file \"{}\" already exists", dir));
    }
    // L1: a copy keeps its template's locale (PostgreSQL's 22023 for another
    // one, but from template0); a new database the one asked, or the server's.
    std::string lc = locale.empty() ? options_.locale : locale;
    if (src) {
        const std::string had = on(src->home, [&] { return src->db->locale(); });
        if (!locale.empty() && locale != had) {
            return sql::sql_error_detail_hint("22023", std::format("new LC_CTYPE ({}) is incompatible with the LC_CTYPE of the template database ({})",
                                                                   locale, had),
                                              "", "Use the same LC_CTYPE as in the template database, or use template0 as template.");
        }
        lc = had;
    }
    if (group_) return make_in_group({.what = sql::DatabaseStatement::What::MAKE, .oid = oid, .name = name, .locale = lc}, src, own);
    auto made_file = [&]() -> Expected<void> {
        // A copy that fails leaves no NAME.mdb.new either (A-R10).
        if (src) {
            LOGOS_TRY_VOID(on(src->home, [&] { return src->db->copy_to(tmp); }));
        }
        LOGOS_TRY(auto db, sql::Database::open(tmp, options_.store));
        LOGOS_TRY_VOID(db.set_database_oid(oid));
        if (db.locale() != lc) {
            LOGOS_TRY_VOID(db.set_locale(lc));
        }
        return db.close();
    }();
    if (made_file) {
        // Then its owner, and its name last: a crash between them leaves attributes of no database, not a database of another's.
        if (auto r = own(oid); !r) {
            std::filesystem::remove(tmp, ec);
            return r;
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec) made_file = make_error(ErrorCode::IO, "{}: {}", path, ec.message());
        // A start after a power cut would take it for a CREATE that was cut short, and remove what was committed in it since.
        else if (made_file = names_changed(); !made_file) std::filesystem::remove(path, ec);
    }
    if (!made_file) {
        std::filesystem::remove(tmp, ec);
        return sql_failure(file_state(made_file.error()), std::format("could not create database \"{}\": {}", name, to_string(made_file.error())));
    }
    auto hosted = host(name, path, 0);
    if (!hosted) {
        // Its creator is told that there is none.
        std::filesystem::remove(path, ec);
        say_names_changed();
        return std::unexpected(std::move(hosted.error()));
    }
    auto h = std::move(*hosted);
    divide_caches(h);   // its part of the budget before it is served
    std::lock_guard lk(dbs_mutex_);
    dbs_[name] = std::move(h);
    return {};
}

Expected<bool> Server::drop_database(const Hosted& from, int32_t pid, const std::string& name, bool force)
{
    std::unique_lock ddl(ddl_);
    if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
    LOGOS_TRY_VOID(settled(from, "DROP DATABASE"));
    if (why_damaged(name)) return drop_damaged(name);
    LOGOS_TRY_VOID(not_closed(name));
    if (!force) wait_others(name, pid);
    std::shared_ptr<Hosted> h;
    std::vector<int32_t> pids;
    {
        std::lock_guard lk(dbs_mutex_);
        auto it = dbs_.find(name);
        if (it == dbs_.end()) return false;
        h = it->second;
        if (h.get() == &from) return sql_failure("55006", "cannot drop the currently open database");
        if (!h->pids.empty() && !force) {
            return sql::sql_error_detail("55006", std::format("database \"{}\" is being accessed by other users", name),
                                         others_detail(h->pids.size()));
        }
        h->closed = true;   // L2: no session joins it
        pids.assign(h->pids.begin(), h->pids.end());
    }
    // WITH (FORCE): its sessions ended (pg_terminate_backend's), waited for.
    for (int32_t p: pids) (void)signal(p, true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (true) {
        {
            std::lock_guard lk(dbs_mutex_);
            if (h->pids.empty()) break;
            if (std::chrono::steady_clock::now() > deadline) {
                h->closed = false;
                return sql::sql_error_detail("55006", std::format("database \"{}\" is being accessed by other users", name),
                                             others_detail(h->pids.size()));
            }
        }
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    }
    if (group_) {
        auto r = group_->copies->confirm({.what = sql::DatabaseStatement::What::DROP, .oid = h->oid});
        if (r) return true;
        std::lock_guard lk(dbs_mutex_);
        h->closed = false;
        return std::unexpected(std::move(r.error()));
    }
    {
        std::lock_guard lk(dbs_mutex_);
        dbs_.erase(name);
    }
    unhost(*h);
    if (const auto ec = remove_files(name, h->path)) {
        // It is there and would be at the next start: served again, and nobody is told that it is gone.
        if (auto back = host(name, h->path, 0)) {
            divide_caches(*back);
            start_actors(*back);
            std::lock_guard lk(dbs_mutex_);
            dbs_[name] = std::move(*back);
        }
        else {
            std::fprintf(stderr, "msqld: %s is not served till the next start: %s\n", h->path.c_str(), to_string(back.error()).c_str());
            divide_caches();
        }
        return sql_failure("58030", std::format("could not drop database \"{}\": {}", name, ec.message()));
    }
    divide_caches();   // its part to the others
    return true;
}

// Of a database that is not hosted. An error: its file is there.
std::error_code Server::remove_files(const std::string& name, const std::string& path)
{
    // Its actors are out of the way first and gone last (recover_actors()).
    std::error_code ec, aec;
    const std::string actors = actors_dir(path), gone = actors.substr(0, actors.size() - Actors.size()) + std::string(Gone);
    if (auto r = recover_actors(encode_name(name)); !r) {
        ec = aec = std::make_error_code(std::errc::io_error);
    }
    else {
        std::filesystem::rename(actors, gone, aec);
        if (!aec) say_names_changed();
        else if (aec != std::errc::no_such_file_or_directory) ec = aec;
    }
    if (!ec) {
        std::filesystem::remove(path, ec);
        if (!ec) say_names_changed();
    }
    if (!aec) {
        if (ec) {
            std::filesystem::rename(gone, actors, aec);
            say_names_changed();
        }
        else std::filesystem::remove_all(gone, aec);
        if (aec) {
            std::fprintf(stderr, "msqld: %s: %s\n", gone.c_str(), aec.message().c_str());
            names_left_ = true;
        }
    }
    return ec;
}

Expected<void> Server::rename_database(const Hosted& from, const std::string& name, const std::string& target)
{
    std::unique_lock ddl(ddl_);
    if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
    LOGOS_TRY_VOID(settled(from, "ALTER DATABASE .. RENAME"));
    LOGOS_TRY_VOID(not_closed(name));
    LOGOS_TRY_VOID(not_closed(target));
    // The current database is refused at once (below); another's sessions
    // are waited for.
    if (bool other = [&] {
            std::lock_guard lk(dbs_mutex_);
            auto it = dbs_.find(name);
            return it != dbs_.end() && it->second.get() != &from;
        }()) {
        wait_others(name, -1);
    }
    std::shared_ptr<Hosted> h;
    {
        // PostgreSQL's RenameDatabase's order of checks.
        std::lock_guard lk(dbs_mutex_);
        auto it = dbs_.find(name);
        if (it == dbs_.end()) return sql_failure("3D000", std::format("database \"{}\" does not exist", name));
        h = it->second;
        if (dbs_.contains(target) || making_.contains(target)) {
            return sql_failure("42P04", std::format("database \"{}\" already exists", target));
        }
        if (h.get() == &from) return sql_failure("0A000", "current database cannot be renamed");
        if (!h->pids.empty()) {
            return sql::sql_error_detail("55006", std::format("database \"{}\" is being accessed by other users", name),
                                         others_detail(h->pids.size()));
        }
        h->closed = true;
        if (!group_) dbs_.erase(it);
        making_.insert(target);
    }
    struct Made {
        Server& s;
        const std::string& name;
        ~Made() { std::lock_guard lk(s.dbs_mutex_); s.making_.erase(name); }
    } made{*this, target};
    if (group_) {
        auto r = group_->copies->confirm({.what = sql::DatabaseStatement::What::RENAME, .oid = h->oid, .name = target});
        // It is another one when it is there again.
        if (r) return wait_hosted(h->oid);
        std::lock_guard lk(dbs_mutex_);
        h->closed = false;
        return r;
    }
    unhost(*h);
    const auto path = file_of(target);
    std::error_code ec;
    std::string from_path = h->path;
    const std::string actors = actors_dir(from_path), target_actors = actors_dir(path);
    if (!recover_actors(encode_name(name)) || !recover_actors(encode_name(target))) {
        ec = std::make_error_code(std::errc::io_error);
    }
    else if (std::filesystem::exists(path, ec) || std::filesystem::exists(target_actors, ec)) {
        ec = std::make_error_code(std::errc::file_exists);
    }
    else {
        // The actors' directory is between two names while the file gets its own (recover_actors()).
        const std::string between = actors.substr(0, actors.size() - Actors.size()) + std::string(To) + encode_name(target) + std::string(Actors);
        const bool has = std::filesystem::exists(actors, ec);
        if (has) {
            std::filesystem::rename(actors, between, ec);
            if (!ec) say_names_changed();
        }
        if (!ec) {
            std::filesystem::rename(from_path, path, ec);
            if (!ec) say_names_changed();
            std::error_code aec;
            if (has) {
                std::filesystem::rename(between, ec ? actors : target_actors, aec);
                say_names_changed();
            }
            if (aec) {
                std::fprintf(stderr, "msqld: %s: %s\n", between.c_str(), aec.message().c_str());
                names_left_ = true;
            }
        }
    }
    // The file renamed (or not: served again under its name).
    auto back = host(ec ? name : target, ec ? from_path : path, 0);
    if (back) {
        divide_caches(*back);
        start_actors(*back);
        std::lock_guard lk(dbs_mutex_);
        dbs_[(*back)->name] = std::move(*back);
    }
    else {
        divide_caches();
    }
    if (ec) return sql_failure("58030", std::format("could not rename database \"{}\": {}", name, ec.message()));
    if (!back) return std::unexpected(std::move(back.error()));
    return {};
}

void Server::close_all()
{
    // As a DROP's: every thread's read contexts of a store let go before it
    // is closed (A-R1: the main thread's outlived their stores). A CREATE,
    // DROP or RENAME in progress ends first; none starts after (A-R2).
    std::unique_lock ddl(ddl_);
    auto all = hosts();
    {
        std::lock_guard lk(dbs_mutex_);
        dbs_.clear();
        single_.reset();
    }
    for (auto& h: all) unhost(*h);
    for (int cpu = 0; cpu < cpus_; cpu++) {
        reactor::engine().run_at_v(cpu, [&] { services_.close_here(); });
    }
    // The cluster's store after its databases' (their sessions of it gone).
    if (cluster_) on(main_, [&] { cluster_copy_.reset(); cluster_.reset(); return 0; });
}

Expected<std::string> Server::set_domains(std::string_view spec)
{
    if (reactor::engine().cpu() != main_) {
        std::string text(spec);
        return reactor::engine().run_at(main_, [this, text] { return set_domains(text); });
    }
    std::unique_lock change(domains_change_);
    LOGOS_TRY(auto ds, reactor::make_domains(spec, topology_));
    int generation;
    {
        std::lock_guard lk(domains_mutex_);
        generation = ++domains_generation_;
    }
    for (int cpu = 0; cpu < cpus_; cpu++) {
        const auto& d = ds[size_t(cpu) % ds.size()];
        const int key = cache_key(generation, d.id);
        auto r = reactor::engine().run_at(cpu, [d, key]() -> Expected<void> {
            LOGOS_TRY_VOID(reactor::pin_current_thread(d));
            store::set_current_domain(key);
            return {};
        });
        if (!r) return std::unexpected(std::move(r.error()));
    }
    std::lock_guard lk(domains_mutex_);
    domains_ = std::move(ds);
    return reactor::describe_domains(domains_);
}

std::vector<sql::Database::DomainRow> Server::domain_rows() const
{
    std::lock_guard lk(domains_mutex_);
    std::vector<sql::Database::DomainRow> r;
    for (const auto& d: domains_) {
        int threads = 0;
        for (int cpu = 0; cpu < cpus_; cpu++) threads += size_t(cpu) % domains_.size() == size_t(d.id);
        r.push_back({d.id, reactor::format_cpu_list(d.cores), d.node, threads, cache_key(domains_generation_, d.id)});
    }
    return r;
}

int Server::place() noexcept
{
    int best = main_;
    if (parallel()) {
        // The least loaded of all the threads (a few dozen relaxed loads a
        // connection), from a rotating start for the ties. Its count is taken
        // here, before the connection reaches it: a burst of connections
        // sees each other's places (two random choices left 3 to 6 sessions
        // a thread for 33 connections over 8, and the busiest one bounded
        // the throughput).
        const uint32_t start = uint32_t(place_seed_.fetch_add(1, std::memory_order_relaxed) % uint64_t(cpus_));
        int64_t best_load = INT64_MAX;
        for (int i = 0; i < cpus_; i++) {
            const int cpu = int((start + uint32_t(i)) % uint32_t(cpus_));
            // Its sessions, a thread fully busy counting as two more: a busy
            // fraction alone is stale for a burst (they all fled the home
            // thread busy for 100 ms with a load, which then had none).
            const int64_t load = int64_t(workers_[size_t(cpu)].sessions.load(std::memory_order_relaxed)) * 1000
                               + int64_t(reactor::app().busy(cpu)) * 2;
            if (load < best_load) {
                best_load = load;
                best = cpu;
            }
        }
    }
    workers_[size_t(best)].sessions.fetch_add(1, std::memory_order_relaxed);
    return best;
}

int Server::rebalance(int own, int current) noexcept
{
    auto busy = [](int cpu) { return int(reactor::app().busy(cpu)); };
    // Back on its own thread once that is no busier than where it went.
    if (current != own && busy(own) <= busy(current) + 50) return own;
    int idlest = current;
    for (int cpu = 0; cpu < cpus_; cpu++) {
        if (busy(cpu) < busy(idlest)) idlest = cpu;
    }
    if (idlest == current || busy(current) - busy(idlest) <= 200) return current;
    // At most one session leaves a thread an epoch.
    auto& w = workers_[size_t(current)];
    const uint64_t epoch = w.epoch.load(std::memory_order_relaxed);
    uint64_t last = w.moved_epoch.load(std::memory_order_relaxed);
    if (last == epoch || !w.moved_epoch.compare_exchange_strong(last, epoch, std::memory_order_relaxed)) return current;
    w.moves.fetch_add(1, std::memory_order_relaxed);
    return idlest;
}

void Server::check_clients() noexcept
{
    for (auto& [pid, s]: local_[size_t(reactor::engine().cpu())]) s->check_client();
}

void Server::drop_unused_plans() noexcept
{
    plan_budget_->tick(uint32_t(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_).count()));
    if (!plan_budget_->pressed()) return;
    for (auto& [pid, s]: local_[size_t(reactor::engine().cpu())]) s->drop_unused_plans();
}

void Server::tick_epoch() noexcept
{
    workers_[size_t(reactor::engine().cpu())].epoch.fetch_add(1, std::memory_order_relaxed);
}

void Server::unplace(int cpu) noexcept
{
    workers_[size_t(cpu)].sessions.fetch_sub(1, std::memory_order_relaxed);
}

std::vector<sql::Database::WorkerRow> Server::worker_rows() const
{
    std::vector<sql::Database::WorkerRow> r;
    std::vector<int> homes;
    {
        std::lock_guard lk(dbs_mutex_);
        homes = homes_;
    }
    std::lock_guard lk(domains_mutex_);
    for (int cpu = 0; cpu < cpus_; cpu++) {
        const auto& w = workers_[size_t(cpu)];
        r.push_back({cpu, domains_.empty() ? 0 : int(size_t(cpu) % domains_.size()), w.sessions.load(), reactor::app().busy(cpu) / 1000.0,
                     w.running.load(), w.queued.load(), homes[size_t(cpu)] > 0, int64_t(w.moves.load())});
    }
    return r;
}

void Server::serve(std::unique_ptr<http::TcpStream> tcp)
{
    const int cpu = reactor::engine().cpu();
    count_++;
    std::shared_ptr<Hosted> host;
    int32_t pid{};
    {
        Session s(*this, std::move(tcp));
        s.pid = next_pid_++;
        s.key = random_key();
        local_[size_t(cpu)][s.pid] = &s;   // its count taken by place()
        {
            std::lock_guard lk(where_mutex_);
            where_[s.pid] = cpu;
        }
        if (stopping_) s.abort();
        s.run();
        {
            std::lock_guard lk(where_mutex_);
            where_.erase(s.pid);
        }
        local_[size_t(cpu)].erase(s.pid);
        unplace(cpu);
        host = s.host();
        pid = s.pid;
    }
    // Off its database once its session is gone (a DROP waits for that).
    if (host) detach(pid, *host);
    count_--;
}

Expected<void> Server::acquire(Session& s)
{
    // CC8 (docs/msqld-concurrency-design.md): no database lock, for every
    // store; a statement that writes waits for its branch's writer in the
    // store (lock_timeout, statement_timeout, a cancel, the waits-for graph).
    if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
    s.cancel_requested = false;
    s.held = true;
    return {};
}

void Server::release(Session& s)
{
    s.held = false;
    // A memory store's checkpoint due is written between two transactions:
    // under steady load the timer's tick rarely finds no writer (Q-R16: a
    // file not written for the whole of a load).
    Hosted& h = *s.host();
    if (!h.shared) checkpoint_if_due(h, false);
}

void Server::cancel(int32_t pid, int32_t key)
{
    int cpu = -1;
    {
        std::lock_guard lk(where_mutex_);
        if (auto w = where_.find(pid); w != where_.end()) cpu = w->second;
    }
    if (cpu < 0) return;
    // On the session's thread: its state is that thread's.
    reactor::engine().run_at_v(cpu, [&, cpu] { cancel_here(cpu, pid, key); });
}

bool Server::signal(int32_t pid, bool terminate, const std::string& why)
{
    int cpu = -1;
    {
        std::lock_guard lk(where_mutex_);
        if (auto w = where_.find(pid); w != where_.end()) cpu = w->second;
    }
    if (cpu < 0) return modules_.signal(pid, terminate);
    bool found = false;
    reactor::engine().run_at_v(cpu, [&, cpu] {
        auto& sessions = local_[size_t(cpu)];
        auto it = sessions.find(pid);
        if (it == sessions.end()) return;
        found = true;
        if (terminate) it->second->terminate(why);
        else cancel_here(cpu, pid, it->second->key);
    });
    return found;
}

void Server::cancel_here(int cpu, int32_t pid, int32_t key)
{
    auto& sessions = local_[size_t(cpu)];
    auto it = sessions.find(pid);
    if (it == sessions.end() || it->second->key != key) return;
    // PostgreSQL ignores a cancel when nothing runs: one sent while the
    // session was idle cancelled its next wait. A statement running (one
    // waiting for the writer too) is interrupted.
    it->second->cancel_running();
}

void Server::checkpoint_if_due(Hosted& h, bool force)
{
    // An OLTP store's commits are durable: nothing to write; with --no-sync,
    // its heads in memory written by a consistency point (below).
    // dirty: the statements' kinds; the store's own mark too (a SELECT that
    // calls nextval commits; S-R14: its values lost at a kill -9).
    // Its own reference: a DROP's close (on this thread, at the statement
    // lock) may let the database go while the checkpoint waits for that lock.
    const auto db = h.db;
    if (h.path.empty() || !db) return;
    if (h.shared ? !db->dirty() : !(h.dirty || db->dirty())) return;
    // CC8: a memory store's image is not written while a session holds or
    // waits for a writer (an active snapshot); a reader does not hold it back.
    if (!h.shared && db->writing()) return;
    if (!force && std::chrono::steady_clock::now() - h.last_checkpoint < options_.checkpoint_interval) return;
    if (!db->writers_refused().empty()) return;         // it is told of (look_after_disks()), and opened again
    if (auto r = db->checkpoint(); !r) {
        std::fprintf(stderr, "msqld: %s not written: %s\n", h.path.c_str(), to_string(r.error()).c_str());
        return;
    }
    h.dirty = false;
    h.last_checkpoint = std::chrono::steady_clock::now();
}

// docs/msqld-cache-budget-design.md. A store's share S gives it bounds
// in proportion to one store's defaults: f = S / (writer + domain x D +
// reader x T), each bound its default x f (C1). The shares: a floor each,
// the rest by the stores' device reads a division, decayed by 7/8 a
// division (one added to each: none read, equal parts), halfway from the
// shares before; a division in which no store read from the device keeps
// the shares (an idle server evicts nothing), but for stores come or gone
// (C4).
void Server::divide_caches(const std::shared_ptr<Hosted>& joining)
{
    std::vector<std::shared_ptr<Hosted>> hs;
    for (auto& h: hosts()) {
        if (h->shared && h->db && h != joining) hs.push_back(h);
    }
    if (joining && joining->shared && joining->db) hs.push_back(joining);
    if (hs.empty()) return;
    const auto def = sql::Database::default_cache_bounds();
    size_t domains = 1;
    {
        std::lock_guard lk(domains_mutex_);
        domains = std::max<size_t>(1, domains_.size());
    }
    const double unit = double(def.writer) + double(def.domain) * double(domains) + double(def.reader) * double(cpus_);
    if (!(unit > 0)) return;
    // Each cache's least bound (B-R1: they were added past the share: 8
    // threads made a 4 MiB share 10.8 MiB of bounds); the floor at least
    // their sum, the share past them divided in proportion (C1, C5).
    const uint64_t least_w = def.writer ? 1ull << 20 : 0, least_d = def.domain ? 256ull << 10 : 0,
                   least_r = def.reader ? 64ull << 10 : 0;
    const uint64_t least = least_w + least_d * domains + least_r * uint64_t(cpus_);
    const uint64_t Floor = std::max<uint64_t>(4ull << 20, least);
    const size_t n = hs.size();
    const uint64_t budget = options_.cache_budget ? options_.cache_budget : uint64_t(unit);
    // The reads since the last division, each on its store's thread.
    std::vector<double> reads(n);
    double total = 0, fresh_reads = 0;
    bool joined = false;
    for (size_t i = 0; i < n; i++) {
        auto& h = *hs[i];
        const auto [now, resident] = on(h.home, [&] {
            return std::pair{h.db->device_reads().value_or(0), h.db->cache_resident_bytes().value_or(0)};
        });
        std::lock_guard lk(caches_mutex_);
        h.resident = resident;
        // A new store's reads so far (its open, its copy) are its base.
        const double delta = h.share && now >= h.reads_seen ? double(now - h.reads_seen) : 0;
        joined |= !h.share;
        fresh_reads += delta;
        h.reads_rate = h.reads_rate * 7 / 8 + delta;
        reads[i] = h.reads_rate + 1;
        h.reads_seen = now;
        total += reads[i];
    }
    // The shares before: a new store's budget / n, the others' scaled to the rest.
    std::vector<double> before(n);
    double old_sum = 0;
    size_t fresh = 0;
    std::unique_lock clk(caches_mutex_);
    double held = 0;
    for (const auto& h: hs) held += double(h->share);
    if (fresh_reads == 0 && !joined && uint64_t(held) + n >= budget && uint64_t(held) <= budget + n) return;
    for (size_t i = 0; i < n; i++) {
        before[i] = double(hs[i]->share);
        if (hs[i]->share) old_sum += before[i];
        else fresh++;
    }
    const double fresh_share = double(budget) / double(n);
    const double rest = double(budget) - fresh_share * double(fresh);
    for (size_t i = 0; i < n; i++) {
        before[i] = hs[i]->share ? (old_sum > 0 ? before[i] * rest / old_sum : fresh_share) : fresh_share;
    }
    const double floors = double(Floor) * double(n);
    const double spread = double(budget) > floors ? double(budget) - floors : 0;
    std::vector<double> share(n);
    double sum = 0;
    for (size_t i = 0; i < n; i++) {
        const double target = double(Floor) + spread * reads[i] / total;
        share[i] = std::max(double(Floor), (before[i] + target) / 2);
        sum += share[i];
    }
    // C5: the sum within the budget, unless the floors pass it.
    if (sum > double(budget) && double(budget) > floors) {
        const double k = (double(budget) - floors) / (sum - floors);
        for (auto& s: share) s = double(Floor) + (s - double(Floor)) * k;
    }
    // At and above one store's sum: its defaults x share / sum (C6: one
    // store's bounds are today's); below: from the least bounds to the
    // defaults, in step (their sum the share).
    std::vector<sql::Database::CacheBounds> bounds(n);
    for (size_t i = 0; i < n; i++) {
        const double above = share[i] / unit;
        const double below = unit > double(least) ? std::max(0.0, (share[i] - double(least)) / (unit - double(least))) : 0;
        auto part = [&](uint64_t d, uint64_t low) -> uint64_t {
            if (!d) return 0;
            if (share[i] >= unit) return uint64_t(double(d) * above);
            return low + uint64_t(double(d > low ? d - low : 0) * below);
        };
        bounds[i] = {part(def.writer, least_w), part(def.domain, least_d), part(def.reader, least_r)};
        // B-R2: the shares at once (msql_caches saw some old, some new: their
        // sum above the budget).
        hs[i]->share = uint64_t(share[i]);
    }
    clk.unlock();
    // A bound set when it went down (C5 for the bounds set: a share's small
    // fall kept its bounds above it), or up by more than a sixteenth (an
    // eviction costs, a small rise is not worth one). The stores whose
    // bounds go down first: their sum never passes the budget meanwhile.
    auto weight = [&](const sql::Database::CacheBounds& b) {
        return double(b.writer) + double(b.domain) * double(domains) + double(b.reader) * double(cpus_);
    };
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; i++) order[i] = i;
    std::ranges::sort(order, {}, [&](size_t i) { return weight(bounds[i]) - weight(hs[i]->bounds); });
    for (const size_t i: order) {
        auto& h = *hs[i];
        const auto& b = bounds[i];
        auto changed = [](uint64_t a, uint64_t b) { return b < a || (b > a && (a == 0 || b - a > a / 16)); };
        if (changed(h.bounds.writer, b.writer) || changed(h.bounds.domain, b.domain) || changed(h.bounds.reader, b.reader)) {
            auto r = on(h.home, [&] { return h.db->set_cache_bounds(b); });
            if (!r) {
                std::fprintf(stderr, "msqld: %s's caches not bounded: %s\n", h.name.c_str(), to_string(r.error()).c_str());
                continue;
            }
            std::lock_guard lk(caches_mutex_);
            h.bounds = b;
        }
    }
}

std::vector<sql::Database::CacheRow> Server::cache_rows() const
{
    std::vector<sql::Database::CacheRow> r;
    const auto all = hosts();
    std::lock_guard lk(caches_mutex_);
    for (const auto& h: all) {
        if (!h->shared) continue;
        // B-R5: --db's database by the name its sessions give (was empty).
        r.push_back({h->name.empty() && h->db ? h->db->name() : h->name, h->share, h->bounds.writer, h->bounds.domain, h->bounds.reader, h->reads_seen, h->resident});
    }
    std::ranges::sort(r, {}, &sql::Database::CacheRow::name);
    return r;
}

void Server::follow_time(const std::shared_ptr<Hosted>& h)
{
    if (h->copy && h->copy->status().leads == false) return;        // who leads does it, and the rows come from there
    if (h->clock_ended || h->pinned || !h->db || std::chrono::steady_clock::now() < h->clock_next || !h->clock_runs.try_lock()) return;
    h->clock_runs.unlock();
    if (!h->clock) h->clock.emplace(h->db->session());
    // It may wait for the writer: the other databases' clocks and checkpoints go on meanwhile.
    fibers::fiber(fibers::launch::post, fibers::attributes{"msqld clock", 8u << 20}, [h] {
        std::unique_lock one(h->clock_runs, std::try_to_lock);
        if (!one || h->clock_ended) return;
        const auto next = h->clock->tick();
        if (next) {
            h->clock_wait = std::chrono::seconds(1);
            h->clock_said.clear();
            return;
        }
        h->clock_next = std::chrono::steady_clock::now() + h->clock_wait;
        h->clock_wait = std::min(h->clock_wait * 2, std::chrono::seconds(60));
        const std::string what = sql::sql_message(next.error());
        if (h->clock_ended || what == h->clock_said) return;
        std::fprintf(stderr, "msqld: %s: the incremental views do not follow the time: %s\n", (h->name.empty() ? h->db->name() : h->name).c_str(), what.c_str());
        h->clock_said = what;
    }).detach();
}

void Server::end_clock(Hosted& h)
{
    h.clock_ended = true;
    if (h.clock) h.clock->interrupt()->request();
    std::lock_guard one(h.clock_runs);
    h.clock.reset();
}

void Server::tick()
{
    if (group_) group_->look_at_certificates();
    look_after_disks();
    // Not while a CREATE, DROP or RENAME runs (it divides at its end).
    if (std::unique_lock ddl(ddl_, std::try_to_lock); ddl) {
        if (std::unique_lock closes(replacing_, std::try_to_lock); closes) divide_caches();
    }
    modules_.drop_strangers();
    for (auto& h: hosts()) {
        std::vector<std::shared_ptr<Hosted>> with_branches{h};
        {
            std::lock_guard lk(dbs_mutex_);
            for (const auto& [n, b]: h->branches) with_branches.push_back(b);
        }
        on(h->home, [&] {
            for (const auto& x: with_branches) follow_time(x);
            // One that began to listen while the lead was lost.
            if (h->copy && h->copy->status().follows) copy_hooks(h).lost();
            checkpoint_if_due(*h, false);
            modules_.drop_idle(*h);
            return 0;
        });
    }
}

void Server::checkpoint_now()
{
    for (auto& h: hosts()) {
        on(h->home, [&] { checkpoint_if_due(*h, true); return 0; });
    }
}

void Server::stop()
{
    stopping_ = true;
    // Their actions first: they would go on while the sessions end.
    for (const auto& h: hosts()) {
        std::lock_guard lk(h->actors_mutex);
        if (h->actors) h->actors->end_actions();
    }
    modules_.stop();
    // PostgreSQL's goodbye to a session idle or waiting (Q-R16: a bare EOF);
    // one running a statement is cancelled, its statement ends with the
    // FATAL (abort_all() cuts what does not end). Each thread's sessions on
    // it, every thread's cancelled before any is closed: a session closed
    // rolls back its transaction, and a statement of another thread waiting
    // for it, not yet cancelled, ran and was written after the stop.
    for (int cpu = 0; cpu < cpus_; cpu++) {
        reactor::engine().run_at_v(cpu, [this, cpu] {
            for (auto& [pid, s]: local_[size_t(cpu)]) {
                s->goodbye();
                s->cancel_running();   // a wait for the writer ends
            }
        });
    }
    for (int cpu = 0; cpu < cpus_; cpu++) {
        reactor::engine().run_at_v(cpu, [this, cpu] {
            for (auto& [pid, s]: local_[size_t(cpu)]) {
                if (s->closing()) s->abort();
            }
        });
    }
}

void Server::abort_all()
{
    for (int cpu = 0; cpu < cpus_; cpu++) {
        reactor::engine().run_at_v(cpu, [this, cpu] {
            for (auto& [pid, s]: local_[size_t(cpu)]) {
                s->abort();
                s->cancel_running();
            }
        });
    }
}

}
