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

// The table model (docs/sql-architecture-design.md, M1): a session's store; the store's state, its opening and loading.

#include "internal.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace storage_impl {

std::mutex temp_dir_mutex;
std::string temp_dir_set;

std::string session_dir()
{
    std::lock_guard lk(temp_dir_mutex);
    if (!temp_dir_set.empty()) return temp_dir_set;
    const char* d = std::getenv("TMPDIR");
    return d && *d ? d : "/tmp";
}

// A session store's file of a process: its pid, else none.
std::optional<pid_t> session_file_pid(std::string_view name)
{
    if (!name.starts_with(SessionFilePrefix) || !name.ends_with(".mma")) return std::nullopt;
    name.remove_prefix(SessionFilePrefix.size());
    const auto dash = name.find('-');
    if (dash == 0 || dash == std::string_view::npos) return std::nullopt;
    pid_t pid = 0;
    for (char c: name.substr(0, dash)) {
        if (c < '0' || c > '9' || pid > 100000000) return std::nullopt;
        pid = pid * 10 + (c - '0');
    }
    return pid;
}
}   // namespace storage_impl

void Storage::set_temp_dir(std::string dir)
{
    std::lock_guard lk(temp_dir_mutex);
    temp_dir_set = std::move(dir);
}
namespace storage_impl {

// T-R3 (docs/session-store-review.md): a write to a results store that
// failed (a full disk; its writer then can only be rolled back, and the
// store is retired, Impl::results_store()): the user's terms, the store's
// error as the detail.
Unexpected results_write_error(const ResultsStore& s, const Error& e)
{
    return sql_error_detail_hint(sqlstate(e),
        std::format("could not write to the session's store \"{}\"", s.path),
        to_string(e),
        "The spills of operators past work_mem and the rows cursors keep are written there: free space in its "
        "directory (msqld's --temp-dir, else TMPDIR), or raise work_mem.");
}
}   // namespace storage_impl

std::string Storage::temp_dir()
{
    return session_dir();
}

// A session's files are its stores', each flock()ed by its store while open.
// T-R8 (docs/session-store-review.md): a file is removed when its lock is
// free (no process has its store open) and either its pid is not alive here
// or it is older than DeadFileAge. Its pid alone was trusted: a process of
// another pid namespace sharing the directory looked dead (its live file was
// removed), and a dead process's pid taken by another kept its files.
// The age keeps a store's file between its creation and its lock.
size_t Storage::remove_dead_session_files(const std::string& dir)
{
    constexpr int64_t DeadFileAge = 10;   // seconds
    size_t n = 0;
    std::error_code ec;
    for (const auto& e: std::filesystem::directory_iterator(dir, ec)) {
        const auto name = e.path().filename().string();
        const auto pid = session_file_pid(name);
        if (!pid || *pid == ::getpid()) continue;
        const int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {   // open by a live store
            ::close(fd);
            continue;
        }
        struct stat st{};
        const bool old = ::fstat(fd, &st) == 0 && int64_t(::time(nullptr)) - int64_t(st.st_mtime) > DeadFileAge;
        const bool alive = ::kill(*pid, 0) == 0 || errno == EPERM;
        if ((old || !alive) && ::unlink(e.path().c_str()) == 0) n++;
        ::close(fd);
    }
    return n;
}
namespace storage_impl {

// Each its own allocation, held by its user (A-R1: a head's open suspends
// the fiber; another session of the thread opening another store's reader
// grew the vector, and the first one's reference dangled: a null context).
thread_local std::vector<std::shared_ptr<ThreadReader>> thread_readers;

std::shared_ptr<ThreadReader> thread_reader(const std::shared_ptr<OLTPReaderHub>& hub)
{
    std::erase_if(thread_readers, [](const auto& r) { return r->hub.expired(); });
    for (auto& r: thread_readers) {
        if (r->key == hub.get()) return r;
    }
    // The thread's own cache and its domain's (P3.3): MEMORIA_SQL_READER_CACHE
    // and MEMORIA_SQL_DOMAIN_CACHE (bytes) override the defaults; a server's
    // budget sets them per store (the hub's, applied by the context).
    static const SWMRParams params = [] {
        uint64_t writer{}, domain{}, reader{};
        Storage::default_cache_bounds(writer, domain, reader);
        SWMRParams p;
        p.cache_size(reader);
        p.domain_cache_size(domain);
        return p;
    }();
    auto ctx = open_oltp_read_context(hub, params);
    thread_readers.push_back(std::make_shared<ThreadReader>(ThreadReader{hub, hub.get(), std::move(ctx), {}}));
    return thread_readers.back();
}

// The thread's snapshot of the published head (opened again when the store
// published a later one).
std::pair<SharedPtr<ISWMRStoreReadOnlySnapshot<P>>, OLTPPoint> thread_head(ThreadReader& r, const OLTPReaderHub& hub, std::string_view branch)
{
    // Reopened at a new commit, or when the thread was moved to another
    // domain (P3.4): the open takes that domain's cache.
    auto it = r.heads.find(branch);
    if (it == r.heads.end()) it = r.heads.emplace(std::string(branch), ThreadReader::Head{}).first;
    auto& h = it->second;
    const uint64_t published = hub.published_sequence();
    if (!h.snp || published != h.sequence || store::current_domain() != h.domain) {
        h.snp.reset();
        h.domain = store::current_domain();
        // A publish during the open: the next call opens again.
        auto snp = branch.empty() ? r.ctx->open() : r.ctx->open(U8StringView(branch.data(), branch.size()));
        // The open suspends: `h` is looked up again (another fiber of the
        // thread may have added a branch's).
        auto& h2 = r.heads[std::string(branch)];
        h2.snp = std::move(snp);
        h2.sequence = published;
        h2.domain = store::current_domain();
        h2.point = r.ctx->opened();
        return {h2.snp, h2.point};
    }
    return {h.snp, h.point};
}
std::atomic<uint32_t> exports_made{0};
}   // namespace storage_impl

void Storage::close_thread_reads() noexcept
{
    auto r = catch_as_error([&]{ thread_readers.clear(); });
    (void)r;
}

void Storage::release_thread_reads() noexcept
{
    auto r = catch_as_error([&]{
        const auto readers = thread_readers;   // a release may suspend; the list may change meanwhile
        for (auto& t: readers) {
            auto hub = t->hub.lock();
            // A server's bounds for the store applied, the reads reported
            // (docs/msqld-cache-budget-design.md): a thread that opens no new
            // head (no commits) does it here, its idle call.
            if (hub) t->ctx->apply_cache_bounds();
            bool dropped = false;
            for (auto it = t->heads.begin(); it != t->heads.end();) {
                if (!hub || hub->published_sequence() != it->second.sequence) {
                    it = t->heads.erase(it);
                    dropped = true;
                }
                else {
                    ++it;
                }
            }
            if (dropped) t->ctx->release();
        }
    });
    (void)r;
}
namespace storage_impl {

std::atomic<bool> no_sync_stores{false};
std::atomic<bool> no_sync_points{false};
// The stores' parameters with the process's no_sync.
SWMRParams store_params(SWMRParams p)
{
    if (no_sync_stores.load(std::memory_order_relaxed)) p.no_sync();
    return p;
}
}   // namespace storage_impl

void set_store_no_sync(bool on, bool points) noexcept
{
    no_sync_stores.store(on, std::memory_order_relaxed);
    no_sync_points.store(on && points, std::memory_order_relaxed);
}
bool store_no_sync_points() noexcept { return no_sync_points.load(std::memory_order_relaxed); }
bool store_no_sync() noexcept { return no_sync_stores.load(std::memory_order_relaxed); }

Expected<std::unique_ptr<Storage>> Storage::create(std::string oltp_path, bool oltp_temp, StoreKind kind)
{
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });

    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (!oltp_path.empty()) {
            m.sh->path = oltp_path;
            m.sh->oltp_temp = oltp_temp;
            // 4 MiB, grown as the data needs (docs/swmr-file-growth-design.md;
            // A-R7: 64 MiB at once was a server's of many small databases'
            // space each, at the same costs: 300k rows, writers' tps).
            if (kind == StoreKind::swmr) {
                // Block counters (COUNTERS), branches (docs/sql-branches-design.md).
                m.sh->swmr = create_lite_swmr_store(U8String(oltp_path), store_params(SWMRParams(4)));
                m.sh->hub = m.sh->swmr->reader_hub();
            }
            else {
                m.sh->oltp = create_oltp_store(U8String(oltp_path), store_params(SWMRParams(4)));
                m.sh->oltp->set_async(false);
                m.sh->hub = m.sh->oltp->reader_hub();
            }
            m.sh->fiber_waits = true;
            m.owriter = m.sh->begin_writer();
        }
        else {
            m.store = create_memory_store();
            m.snp = store::internal::branch(*m.store->master());
        }
        memoria::create(m.wsnp_of(ObjectsCtr), Objects(), ctr_id(ObjectsCtr));
        memoria::create(m.wsnp(), Names(WritKey::of<Varchar>(), WritDoc()), ctr_id(NamesCtr));
        memoria::create(m.wsnp_of(DependsCtr), Depends(), ctr_id(DependsCtr));
        m.find_catalog();
    }));

    // The bootstrap: the system objects at their fixed OIDs (T7).
    const ObjDoc system[] = {
        {.kind = "database", .name = "memoria"},
        {.kind = "tablespace", .name = "pg_default", .refs = {DatabaseOid}},
        {.kind = "schema", .name = "pg_catalog", .refs = {DatabaseOid}},
        {.kind = "schema", .name = "public", .refs = {DatabaseOid}},
        {.kind = "schema", .name = "information_schema", .refs = {DatabaseOid}},
    };
    const uint64_t oids[] = {DatabaseOid, DefaultTablespaceOid, PgCatalogOid, PublicOid, InformationSchemaOid};
    for (size_t i = 0; i < std::size(system); i++) {
        ObjDoc o = system[i];
        o.pg_oid = system_pg_oid(oids[i]);
        if (oids[i] == DatabaseOid) o.catfmt = CatalogFormat;   // S4c
        // initdb's comment on public (pg_dump writes COMMENT ON SCHEMA public IS '' without it).
        if (oids[i] == PublicOid) o.comments = text_of_comments(ObjectComments{{{'o', std::string()}, "standard public schema"}});
        LOGOS_TRY(uint64_t oid, m.add_object(o));
        if (oid != oids[i]) {
            return make_error(ErrorCode::CORRUPT_DATA, "the system object {} has OID {}, not {}", system[i].name, oid, oids[i]);
        }
    }
    m.wcat().catalog_format = CatalogFormat;
    m.wcat().schemas.emplace("pg_catalog", PgCatalogOid);
    m.wcat().schemas.emplace("public", PublicOid);
    m.wcat().schemas.emplace("information_schema", InformationSchemaOid);
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (m.is_oltp()) {
            store::internal::commit(m.owriter);
        }
        else {
            store::internal::commit(m.snp);
            m.snp->set_as_master();
        }
    }));
    m.sh->commits++;
    m.drop_branch();
    if (m.is_oltp()) {
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (m.sh->swmr) m.sh->swmr->flush();
            m.sh->durable_view = m.sh->open_head();
        }));
        m.sh->durable = m.sh->commits;
    }
    m.keep_committed(s->catalog_->version);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}   // namespace storage_impl

Expected<std::unique_ptr<Storage>> Storage::open(std::string path, StoreKind kind)
{
    std::error_code ec;
    // The path resolved now, symbolic links followed: a save writes the file
    // they point to, where the open was (review Q-R15: the link was replaced
    // by a file, a loop taken for a new database, a relative path resolved
    // against the working directory of the save).
    {
        namespace fs = std::filesystem;
        const bool there = fs::exists(fs::symlink_status(path, ec)) && !ec;
        ec.clear();
        const fs::path resolved = there ? fs::canonical(path, ec) : fs::weakly_canonical(fs::absolute(path, ec), ec);
        if (ec) {
            return make_error(ErrorCode::IO, "{}: the database's path cannot be resolved: {}", path, ec.message());
        }
        path = resolved.string();
    }
    // The files of saves a crash cut short (<path>.tmp.<pid>.<n> of a process
    // no longer running): removed (Q-R39: each kill -9 during a save left up
    // to a whole database beside it, for good). A live process's, another
    // host's process reusing the number, or a name of another form is kept.
    {
        namespace fs = std::filesystem;
        const fs::path p(path);
        const std::string prefix = p.filename().string() + ".tmp.";
        std::error_code dec;
        for (fs::directory_iterator it(p.parent_path().empty() ? fs::path(".") : p.parent_path(), dec), end; !dec && it != end;
             it.increment(dec)) {
            const std::string name = it->path().filename().string();
            if (!name.starts_with(prefix)) continue;
            const std::string_view rest = std::string_view(name).substr(prefix.size());
            const size_t dot = rest.find('.');
            if (dot == 0 || dot == std::string_view::npos || dot + 1 == rest.size()) continue;
            const auto digits = [](std::string_view x) { return std::ranges::all_of(x, [](char c) { return c >= '0' && c <= '9'; }); };
            if (!digits(rest.substr(0, dot)) || !digits(rest.substr(dot + 1)) || dot > 9) continue;
            const pid_t pid = pid_t(std::stol(std::string(rest.substr(0, dot))));
            if (pid <= 0 || pid == ::getpid()) continue;
            if (::kill(pid, 0) == 0 || errno != ESRCH) continue;
            std::error_code rec;
            fs::remove(it->path(), rec);
        }
    }
    // A new database's file is made at its first checkpoint, beside it: its
    // directory must take files now, not first then, when the data would be
    // lost (Q-R10). (An existing file in a read-only directory is read.)
    if (!std::filesystem::exists(path, ec)) {
        const auto dir = std::filesystem::path(path).parent_path();
        const std::string d = dir.empty() ? std::string(".") : dir.string();
        if (::access(d.c_str(), W_OK | X_OK) != 0) {
            return make_error(ErrorCode::IO, "{}: the database's directory {} cannot be written: {}", path, d, std::strerror(errno));
        }
    }
    if (!std::filesystem::exists(path, ec) && kind != StoreKind::memory) {
        return create(std::move(path), false, kind);
    }
    if (!std::filesystem::exists(path, ec)) {
        LOGOS_TRY(auto s, create());
        s->impl_->sh->path = std::move(path);
        s->impl_->sh->dirty = true;   // the file made when the database is closed, or at a checkpoint
        return std::move(s);
    }
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });
    LOGOS_TRY(bool is_oltp, catch_as_error([&]{ return is_oltp_store(U8String(path)); }));
    LOGOS_TRY(bool is_swmr, catch_as_error([&]{ return !is_oltp && is_lite_swmr_store(U8String(path)); }));
    // A raw partition with no store yet (docs/raw-device-design.md): the
    // store is made on it, as on a file not there.
    if (!is_oltp && !is_swmr && kind != StoreKind::memory && std::filesystem::is_block_file(path, ec)) {
        return create(std::move(path), false, kind);
    }
    if (is_oltp || is_swmr) {
        std::unique_ptr<Storage> s(new Storage());
        s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
        auto& m = *s->impl_;
        m.sh->path = std::move(path);
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (is_swmr) {
                m.sh->swmr = open_lite_swmr_store(U8String(m.sh->path), store_params());
                m.sh->hub = m.sh->swmr->reader_hub();
                finish_resets(m);
            }
            else {
                m.sh->oltp = open_oltp_store(U8String(m.sh->path), store_params());
                m.sh->oltp->set_async(false);
                m.sh->hub = m.sh->oltp->reader_hub();
            }
            m.sh->fiber_waits = true;
            m.sh->durable_view = m.sh->open_head();
        }));
        LOGOS_TRY_VOID(m.open_view());
        if (!m.objects || !m.names || !m.depends) {
            m.drop_branch();
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with no SQL catalog", m.sh->path);
        }
        auto l = m.load();
        m.drop_branch();
        LOGOS_TRY_VOID(std::move(l));
        m.keep_committed(s->catalog_->version);
        LOGOS_TRY_VOID(attach_catalog_relations(*s));
        return std::move(s);
    }
    LOGOS_TRY(bool mem, catch_as_error([&]{ return is_memory_store(U8String(path)); }));
    if (!mem) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is not a Memoria database (a memory store's image)", path);
    }
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
    s->impl_->sh->path = std::move(path);
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.store = load_memory_store(U8String(s->impl_->sh->path)); }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with no SQL catalog", s->impl_->sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->catalog_->version);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

void Storage::close_thread_reads_of() const noexcept
{
    const OLTPReaderHub* key = impl_->sh->hub.get();
    if (!key) return;
    auto r = catch_as_error([&]{ std::erase_if(thread_readers, [&](const auto& t) { return t->key == key; }); });
    (void)r;
}

Expected<void> Storage::copy_to(const std::string& path)
{
    if (MMA_UNLIKELY(!impl_->on_home())) {
        return sql_error("0A000", "a database is copied on its own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    if (explicit_) return make_error(ErrorCode::INVALID_ARGUMENT, "a database is copied outside a transaction");
    auto& m = *impl_;
    if (m.sh->swmr) {
        // The file at a consistency point, copied with no other fiber of the
        // thread running (the store is the thread's): what a writer of an
        // open transaction wrote since is in blocks the point does not reach.
        // The copy has the branches and the history.
        return catch_as_error([&]{
            m.sh->flush_store();
            namespace fs = std::filesystem;
            fs::copy_file(m.sh->path, path, fs::copy_options::none);
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0 || ::fsync(fd) != 0) {
                const int e = errno;
                if (fd >= 0) ::close(fd);
                throw_error(make_error(ErrorCode::IO, "{}: the copy is not written: {}", path, std::strerror(e)));
            }
            ::close(fd);
        });
    }
    if (m.is_oltp()) {
        StackSuspend suspend;
        return catch_as_error([&]{ m.sh->oltp->copy_to(U8String(path)); });
    }
    return catch_as_error([&]{ m.store->store(U8String(path)); });
}

void Storage::default_cache_bounds(uint64_t& writer, uint64_t& domain, uint64_t& reader) noexcept
{
    auto env = [](const char* name, uint64_t dflt) {
        const char* v = std::getenv(name);
        return v && *v ? uint64_t(std::strtoull(v, nullptr, 10)) : dflt;
    };
    writer = env("MEMORIA_SWMR_CACHE_BOUND", SWMRParams().cache_size());
    // A small first level, a large shared second (3M rows, 8 threads: 189k
    // point reads a second in 1.1 GiB, against 112k in 2.3 GiB with 256 MiB
    // a thread and no domain cache).
    reader = env("MEMORIA_SQL_READER_CACHE", 32ull << 20);
    domain = env("MEMORIA_SQL_DOMAIN_CACHE", 512ull << 20);
}

Expected<bool> Storage::set_cache_bounds(uint64_t writer, uint64_t domain, uint64_t reader)
{
    auto& m = *impl_;
    if (!m.is_oltp()) return false;
    if (MMA_UNLIKELY(!m.on_home())) {
        return sql_error("0A000", "a database's caches are bounded on its own thread (docs/msqld-cache-budget-design.md)");
    }
    // Its cache's dirty blocks may be written back: the fiber may suspend.
    StackSuspend suspend;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->set_cache_bounds(OLTPCacheBounds{writer, domain, reader}); }));
    return true;
}

std::optional<uint64_t> Storage::device_reads()
{
    auto& m = *impl_;
    if (!m.is_oltp() || !m.on_home()) return std::nullopt;
    return m.sh->device_reads();
}

std::optional<uint64_t> Storage::cache_resident_bytes()
{
    auto& m = *impl_;
    if (!m.is_oltp() || !m.on_home()) return std::nullopt;
    return m.sh->cache_resident_bytes();
}

Expected<void> Storage::save()
{
    if (impl_->sh->path.empty()) return {};
    if (MMA_UNLIKELY(!impl_->on_home())) {
        return sql_error("0A000", "CHECKPOINT runs on the database's own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    if (explicit_) {
        return sql_error("25001", "CHECKPOINT cannot run inside a transaction block");
    }
    auto& m = *impl_;
    if (!m.is_oltp() && m.sh->fiber_waits) {
        LOGOS_TRY_VOID(m.wait_no_writers());
    }
    if (m.is_oltp()) {
        // The file is the store: a consistency point if the head is not one.
        impl_->sh->dirty = false;
        StackSuspend suspend;   // the thread's other statements run during the flush's I/O
        return m.make_durable();
    }
    // A database file we may not write is not replaced (review Q-R15: a
    // 0444 file was).
    struct stat old{};
    const bool existed = ::stat(impl_->sh->path.c_str(), &old) == 0;
    if (existed && ::access(impl_->sh->path.c_str(), W_OK) != 0) {
        return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, std::strerror(errno));
    }
    // A file of this save's own beside the database (review Q-R15: a fixed
    // name, two processes' saves wrote one file, the live one after the first
    // rename), of the database's mode and owner (it was 0666 less the umask),
    // removed when the save fails.
    std::string tmp;
    int tfd = -1;
    for (int k = 0; k < 100 && tfd < 0; k++) {
        tmp = std::format("{}.tmp.{}.{}", impl_->sh->path, ::getpid(), impl_->sh->next_tmp++);
        tfd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);   // less the umask, a new file's
        if (tfd < 0 && errno != EEXIST) break;
    }
    if (tfd < 0) {
        return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, std::strerror(errno));
    }
    ::close(tfd);
    struct RemoveTmp {
        const std::string& path;
        bool keep{};
        ~RemoveTmp() { if (!keep) ::unlink(path.c_str()); }
    } remove_tmp{tmp};
    LOGOS_TRY_VOID(catch_as_error([&]{ m.store->store(U8String(tmp)); }));
    if (existed) {
        (void)::chown(tmp.c_str(), old.st_uid, old.st_gid);   // where we may
        (void)::chmod(tmp.c_str(), old.st_mode & 07777);
    }
    // The file on the disk before it replaces the old one, and the rename
    // too (Q-R5: a power loss after the rename could leave neither).
    auto sync = [&](const std::string& path, int flags) -> Expected<void> {
        const int fd = ::open(path.c_str(), flags | O_CLOEXEC);
        if (fd < 0 || ::fsync(fd) != 0) {
            const int err = errno;
            if (fd >= 0) ::close(fd);
            return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, std::strerror(err));
        }
        ::close(fd);
        return {};
    };
    LOGOS_TRY_VOID(sync(tmp, O_RDONLY));
    std::error_code ec;
    std::filesystem::rename(tmp, impl_->sh->path, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, ec.message());
    }
    remove_tmp.keep = true;
    const auto dir = std::filesystem::path(impl_->sh->path).parent_path();
    LOGOS_TRY_VOID(sync(dir.empty() ? std::string(".") : dir.string(), O_RDONLY | O_DIRECTORY));
    impl_->sh->dirty = false;
    return {};
}

Storage::~Storage() = default;

namespace storage_impl {

// The type's description (enum.hpp's) under the catalog's OIDs.
int32_t describe_type(const UserType& u, uint32_t oid, uint32_t array_oid, std::string_view schema_name,
                      uint32_t mr_oid, uint32_t mr_array_oid, std::string_view mr_schema_name)
{
    // The name as format_type shows it: each part quoted where it must be
    // ("StatusCategory"), the schema outside public's.
    auto shown = [](std::string_view sn, std::string_view n) {
        return sn == "public" || sn.empty() ? sql_ident(n) : std::format("{}.{}", sql_ident(sn), sql_ident(n));
    };
    if (u.kind == 'r') {
        // G14: the range's description, its multirange's names and OIDs.
        RangeDesc d;
        d.oid = oid;
        d.array_oid = array_oid;
        d.mr_oid = mr_oid;
        d.mr_array_oid = mr_array_oid;
        d.name = shown(schema_name, u.name);
        d.mr_name = shown(mr_schema_name, u.mr_name);
        d.in_public = schema_name == "public";
        d.mr_in_public = mr_schema_name == "public";
        d.subtype = u.base;
        return range_type(std::move(d));
    }
    if (u.kind == 'c') {
        // G3c: the record shape naming it.
        RecordName n{oid, array_oid, shown(schema_name, u.name), schema_name == "public"};
        return record_shape(u.attrs, n);
    }
    EnumDesc d;
    d.oid = oid;
    d.array_oid = array_oid;
    d.name = shown(schema_name, u.name);
    d.in_public = schema_name == "public";
    for (const auto& [k, l]: u.labels) d.labels.push_back(EnumLabel{k, l, {}, u.pending.contains(l)});
    return enum_type(std::move(d));
}

// A type with its description: the old's id replaced by the new's in t.
bool retype(SqlType& t, TypeId kind, int32_t from, int32_t to) noexcept
{
    if ((t.id == kind || (t.id == TypeId::array && t.elem == kind)) && t.mod == from) {
        t.mod = to;
        return true;
    }
    return false;
}
}   // namespace storage_impl

Expected<void> Storage::Impl::load()
{
    wcat().tables.clear();
    wcat().indexes.clear();
    wcat().views.clear();
    wcat().schemas.clear();
    wcat().types.clear();
    wcat().next_ctr = FirstCtr;
    wcat().pg_of.clear();
    wcat().rid_of.clear();

    // The objects in OID order, the order they were made in: what an object
    // refers to is before it.
    std::vector<std::pair<uint64_t, ObjDoc>> objs;
    Expected<void> bad = {};
    LOGOS_TRY_VOID(catch_as_error([&]{
        objects->scan(1, [&](uint64_t oid, std::span<const uint8_t> row) {
            auto o = decode(row);
            if (!o) {
                bad = std::unexpected(std::move(o.error()));
                return false;
            }
            objs.emplace_back(oid, std::move(*o));
            return true;
        });
    }));
    LOGOS_TRY_VOID(std::move(bad));

    // The OIDs first: the ones the documents keep; a document of a store made
    // before them gets the system's, or 16384 + its RID while that is free.
    for (auto& [oid, o]: objs) {
        if (!o.pg_oid) continue;
        name_pg_oid(oid, o.pg_oid);
        if (o.pg_oid >= FirstNormalOid && o.pg_oid >= wcat().next_pg) wcat().next_pg = o.pg_oid == UINT32_MAX ? FirstNormalOid : o.pg_oid + 1;
    }
    // The counter as the database object keeps it (S-R9): past the OIDs of
    // objects dropped since, not given again.
    for (auto& [oid, o]: objs) {
        if (o.kind != "database") continue;
        // S4c: a format this build does not know (a newer build's): refused, by its number.
        if (o.catfmt > CatalogFormat) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the database's SQL catalog is format {}: this build of Memoria reads formats 1 to {}",
                              o.catfmt, CatalogFormat);
        }
        wcat().catalog_format = o.catfmt ? uint32_t(o.catfmt) : 1;
        wcat().database_oid = o.datoid;
        wcat().ctype_utf8 = o.locale == "C.UTF-8";
        if (o.twophase.size() == 2) wcat().twophase = UUID(o.twophase[0], o.twophase[1]);
        wcat().superuser = o.superuser;
        if (!o.next_oid) continue;
        wcat().written_next_pg = uint32_t(o.next_oid);
        if (o.next_oid > wcat().next_pg) wcat().next_pg = uint32_t(o.next_oid);
    }
    // The relations' keys' OIDs (series 6 R1).
    for (auto& [oid, o]: objs) {
        LOGOS_TRY(auto ks, keys_of(o));
        for (auto& [kind, name, pg]: ks) {
            wcat().key_oids[{oid, kind, std::move(name)}] = pg;
            wcat().key_oid_set.insert(pg);
        }
    }
    for (auto& [oid, o]: objs) {
        if (o.pg_oid) continue;
        uint32_t pg = system_pg_oid(oid);
        if (!pg && oid + FirstNormalOid <= UINT32_MAX && !wcat().rid_of.contains(uint32_t(oid + FirstNormalOid))) {
            pg = uint32_t(oid + FirstNormalOid);
        }
        if (!pg) {
            LOGOS_TRY(pg, alloc_pg_oid());
        }
        name_pg_oid(oid, pg);
    }

    // A table's (a domain's) types by their names in its SQL: a qualified one's
    // schema; an unqualified one in the object's schema, then public's, then any
    // schema's (the search path it was made under is not kept).
    struct LoadScope final: TypeScope {
        const Catalog* c{};
        uint64_t schema{};
        std::shared_ptr<const UserType> user_type_def(std::string_view s, std::string_view name) const override
        {
            auto in = [&](uint64_t so) -> std::shared_ptr<const UserType> {
                auto it = c->types.find(rel_key(so, name));
                if (it != c->types.end()) return it->second;
                for (const auto& [k, u]: c->types) {   // G14: a range's multirange
                    if (u->kind == 'r' && u->mr_name == name && u->mr_schema == so) return u;
                }
                return nullptr;
            };
            if (!s.empty()) {
                auto it = c->schemas.find(s);
                return it == c->schemas.end() ? nullptr : in(it->second);
            }
            if (auto t = in(schema)) return t;
            if (auto it = c->schemas.find("public"); it != c->schemas.end()) {
                if (auto t = in(it->second)) return t;
            }
            for (const auto& [k, u]: c->types) {
                if (u->name == name) return u;
            }
            return nullptr;
        }
        std::optional<SqlType> user_type(std::string_view s, std::string_view name) const override
        {
            auto u = user_type_def(s, name);
            return u ? std::optional<SqlType>(u->type_named(name)) : std::nullopt;
        }
        std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid) const override
        {
            for (const auto& [k, u]: c->types) {
                if (u->oid == rid) return u;
            }
            return nullptr;
        }
        std::optional<uint16_t> user_collation(std::string_view s, std::string_view name) const override
        {
            // G15: as user_type_def's (the object's schema, public's, any schema's).
            auto in = [&](uint64_t so) -> std::optional<uint16_t> {
                auto it = c->collations.find(rel_key(so, name));
                return it == c->collations.end() ? std::nullopt : std::optional<uint16_t>(it->second->id);
            };
            if (!s.empty()) {
                auto it = c->schemas.find(s);
                return it == c->schemas.end() ? std::nullopt : in(it->second);
            }
            if (auto r = in(schema)) return r;
            if (auto it = c->schemas.find("public"); it != c->schemas.end()) {
                if (auto r = in(it->second)) return r;
            }
            for (const auto& [k, u]: c->collations) {
                if (u->name == name) return u->id;
            }
            return std::nullopt;
        }
    } scope;
    scope.c = &wcat();

    // G3: the user types before the tables (an ALTER TABLE in a table's SQL may
    // use one made after the table), in the order they were made.
    for (auto& [oid, o]: objs) {
        if (o.kind == "schema") wcat().schemas.emplace(o.name, oid);
        if (o.kind == "dbattr") {   // CL5
            LOGOS_TRY(auto a, dbattr_of_doc(oid, o));
            const uint32_t d = a->datoid;
            wcat().dbattrs[d] = std::move(a);
            continue;
        }
        if (o.rolowner) wcat().owners[oid] = o.rolowner;   // G7
        if (auto a = acl_of_doc(o)) wcat().acls[oid] = std::move(a);   // G7b
        if (!o.comments.empty()) wcat().comments[oid] = std::make_shared<const ObjectComments>(comments_of_text(o.comments));   // G10
        if (oid == DatabaseOid) wcat().default_acls = default_acls_of_doc(o);
        if (o.kind == "role") {
            LOGOS_TRY(auto r, role_of_doc(oid, o));
            wcat().roles.emplace(r->name, std::move(r));
        }
        if (o.kind == "predefrole") {   // CL7
            const auto* pd = predefined_role(o.name);
            if (!pd) return make_error(ErrorCode::CORRUPT_DATA, "the members of {}: no such predefined role", o.name);
            LOGOS_TRY(auto r, role_of_doc(oid, o));
            auto x = std::make_shared<Role>(*r);
            x->oid = predef_rid(pd->oid);
            wcat().predef_objs[o.name] = oid;
            // Its comment the role's (H-R15), keyed as the role's RID.
            if (auto it = wcat().comments.find(oid); it != wcat().comments.end()) {
                auto cm = std::move(it->second);
                wcat().comments.erase(it);
                wcat().comments[x->oid] = std::move(cm);
            }
            wcat().roles[o.name] = RoleP(std::move(x));
        }
    }
    // G15: the user collations before the types and the tables (their COLLATE).
    for (auto& [oid, o]: objs) {
        if (o.kind != "collation") continue;
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.size() != 1 || stmts[0]->kind != ast::SK::collation) {
            return make_error(ErrorCode::CORRUPT_DATA, "a collation's catalog object is not a CREATE COLLATION: {}", o.sql);
        }
        auto uc = std::make_shared<UserCollation>();
        uc->name = o.name;
        uc->schema = o.schema;
        uc->oid = oid;
        uc->sql = o.sql;
        CollationDesc d = collation_of_stmt(*stmts[0]);
        d.oid = wcat().pg_of[oid];
        d.name = o.name;
        d.schema = o.schema;
        d.nsp_oid = wcat().pg_of[o.schema];
        LOGOS_TRY(uc->id, register_collation(std::move(d)));
        wcat().collations.emplace(rel_key(uc->schema, uc->name), std::move(uc));
    }
    // FTS3: text search's objects (their references by OID: the RIDs' made now).
    for (auto& [oid, o]: objs) {
        const char kind = ts_kind_of(o.kind);
        if (!kind) continue;
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "a text search object's catalog document: {} {}", o.kind, o.name); };
        auto ref = [&](uint64_t v) -> uint32_t { return v & TsUserRef ? wcat().pg_of[v & ~TsUserRef] : uint32_t(v); };
        auto words = [&] {
            std::vector<std::string> w;
            std::string cur;
            for (char ch: o.sql + " ") {
                if (ch == ' ') {
                    w.push_back(cur == "-" ? std::string() : cur);
                    cur.clear();
                }
                else cur += ch;
            }
            return w;
        };
        std::shared_ptr<tsearch::Object> x;
        if (kind == 'p') {
            auto w = words();
            if (w.size() != 5) return bad();
            auto p = std::make_shared<tsearch::Parser>();
            p->start = w[0], p->token = w[1], p->end = w[2], p->headline = w[3], p->lextype = w[4];
            x = std::move(p);
        }
        else if (kind == 't') {
            auto w = words();
            if (w.size() != 2) return bad();
            auto t = std::make_shared<tsearch::Template>();
            t->init = w[0], t->lexize = w[1];
            x = std::move(t);
        }
        else if (kind == 'd') {
            if (o.trig.size() != 1) return bad();
            auto d = std::make_shared<tsearch::Dict>();
            d->tmpl = ref(o.trig[0]);
            auto opts = tsearch::parse_options_text(o.sql);
            if (!opts) return bad();
            d->options = std::move(*opts);
            x = std::move(d);
        }
        else {
            if (o.trig.size() < 2) return bad();
            auto c = std::make_shared<tsearch::Config>();
            c->parser = ref(o.trig[0]);
            size_t i = 2;
            for (uint64_t e = 0; e < o.trig[1]; e++) {
                if (i + 2 > o.trig.size() || i + 2 + o.trig[i + 1] > o.trig.size()) return bad();
                tsearch::MapEntry m{int(o.trig[i]), {}};
                for (uint64_t k = 0; k < o.trig[i + 1]; k++) m.dicts.push_back(ref(o.trig[i + 2 + k]));
                i += 2 + o.trig[i + 1];
                c->map.push_back(std::move(m));
            }
            x = std::move(c);
        }
        x->kind = kind;
        x->oid = wcat().pg_of[oid];
        x->name = o.name;
        x->rid = oid;
        x->schema = o.schema;
        wcat().ts_objects[oid] = std::move(x);
    }
    // E1: the extensions turned on (the schema given is the object's ref).
    for (auto& [oid, o]: objs) {
        if (o.kind != "extension") continue;
        auto x = std::make_shared<Extension>();
        x->name = o.name;
        x->schema = o.refs.empty() ? 0 : o.refs[0];
        x->version = o.sql;
        x->oid = oid;
        wcat().extensions.emplace(x->name, std::move(x));
    }
    // H-R3: a type whose ALTER TYPE names a type made after it (ADD ATTRIBUTE's)
    // read after the others: the types that fail read again while a round reads one.
    std::vector<std::pair<uint64_t, const ObjDoc*>> type_docs;
    for (auto& [oid, o]: objs) {
        if (o.kind == "type") type_docs.emplace_back(oid, &o);
    }
    auto load_type = [&](uint64_t oid, const ObjDoc& o) -> Expected<void> {
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.empty() || stmts[0]->kind != ast::SK::create_type) {
            return make_error(ErrorCode::CORRUPT_DATA, "a type's catalog object is not a CREATE TYPE: {}", o.sql);
        }
        scope.schema = o.schema;
        auto replay = [&]() -> Expected<std::shared_ptr<UserType>> {
            LOGOS_TRY(auto u, user_type_of(*stmts[0], &scope));
            for (size_t i = 1; i < stmts.size(); i++) {
                if (stmts[i]->kind != ast::SK::alter_type) {
                    return make_error(ErrorCode::CORRUPT_DATA, "type {}: not an ALTER TYPE in its SQL: {}", o.name, stmts[i]->text);
                }
                LOGOS_TRY_VOID(apply_alter_type(*u, *stmts[i], &scope));
            }
            return u;
        };
        std::shared_ptr<UserType> u;
        if (o.def && TypeDefRef(*stmts[0]).object_kind() == "domain") {   // B5d
            // S4 (docs/sql-stored-expressions-design.md): a domain by its definition.
            u = std::make_shared<UserType>();
            u->name = o.name;
            LOGOS_TRY_VOID(l3::domain_from_def(o.def.root_object(), wcat(), *u));
#ifndef NDEBUG
            // L4: the definition is the domain its SQL makes (S4b: one a rename made stale not).
            if (!o.hstale) {
                LOGOS_TRY(auto r, replay());
                r->name = o.name;
                LOGOS_TRY(auto ld, l3::domain_def(*u, wcat(), false));   // (S6c: sources not compared)
                LOGOS_TRY(auto rd, l3::domain_def(*r, wcat(), false));
                if (auto diff = l3::domain_def_diff(ld.root_object(), rd.root_object()); !diff.empty()) {
                    return sql_error("XX000", std::format("domain {}: its definition is not the domain its SQL makes: {}", o.name, diff));
                }
            }
#endif
        }
        else {
            LOGOS_TRY(u, replay());
        }
        u->name = o.name;
        u->schema = o.schema;
        u->oid = oid;
        u->sql = o.sql;
        std::string sname;
        for (const auto& [n, s]: wcat().schemas) {
            if (s == o.schema) sname = n;
        }
        if (u->kind == 'r') {
            // G14: its multirange's schema by the name its SQL gives (else the range's).
            u->mr_schema = o.schema;
            if (!u->mr_schema_name.empty()) {
                if (auto it = wcat().schemas.find(u->mr_schema_name); it != wcat().schemas.end()) u->mr_schema = it->second;
            }
            if (u->mr_name.empty()) {
                const auto at = u->name.find("range");
                u->mr_name = at == std::string::npos ? u->name + "_multirange" : u->name.substr(0, at) + "multi" + u->name.substr(at);
            }
            std::string mname;
            for (const auto& [n, sc]: wcat().schemas) {
                if (sc == u->mr_schema) mname = n;
            }
            u->mod = describe_type(*u, wcat().pg_of[oid], wcat().key_oids[{oid, 'a', std::string()}], sname,
                                   wcat().key_oids[{oid, 'm', std::string()}], wcat().key_oids[{oid, 'M', std::string()}], mname);
        }
        else if (u->kind != 'd') u->mod = describe_type(*u, wcat().pg_of[oid], wcat().key_oids[{oid, 'a', std::string()}], sname);
        u->shown = sname == "public" || sname.empty() ? u->name : std::format("{}.{}", sname, u->name);
        wcat().types.emplace(rel_key(u->schema, u->name), std::move(u));
        return {};
    };
    while (!type_docs.empty()) {
        std::vector<std::pair<uint64_t, const ObjDoc*>> failed;
        Expected<void> first = {};
        for (const auto& [oid, o]: type_docs) {
            auto r = load_type(oid, *o);
            if (r) continue;
            if (first) first = std::move(r);
            failed.emplace_back(oid, o);
        }
        if (failed.size() == type_docs.size()) return first;
        type_docs = std::move(failed);
    }

    std::vector<std::pair<uint64_t, const ObjDoc*>> fkey_docs, function_docs, trigger_docs, policy_docs;
    std::vector<std::pair<uint64_t, const ObjDoc*>> later;   // P1e
    // A table, index or view loaded; false: its parent partition or its table not yet.
#ifndef NDEBUG
    std::vector<std::pair<std::shared_ptr<Table>, const ObjDoc*>> l4_checks;
#endif
    auto load_rel = [&](uint64_t oid, const ObjDoc& o) -> Expected<bool> {
        if (o.kind == "index" && o.def) {
            // S3 (docs/sql-stored-expressions-design.md): its definition, not its SQL parsed.
            Index ix;
            ix.oid = oid;
            ix.name = o.name;
            ix.schema = o.schema;
            ix.sql = o.sql;
            auto t = wcat().tables.end();
            for (auto i = wcat().tables.begin(); i != wcat().tables.end(); ++i) {
                if (!o.refs.empty() && i->second->oid == o.refs.back()) t = i;
            }
            if (t == wcat().tables.end()) return false;   // P1e: a partition's, loaded later
            ix.table = t->first;
            LOGOS_TRY_VOID(l3::index_from_def(o.def.root_object(), *t->second, ix, &wcat()));
            LOGOS_TRY_VOID(l3::check_index(*t->second, ix));
            ix.ctr = o.containers.empty() ? 0 : o.containers[0];
            ix.parent = o.ixparent;   // P1c2a
            ix.valid = !o.ixinvalid;
            if (ix.unique && !ix.derived()) {
                t->second->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
            }
            wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
            return true;
        }
        // S4c: a table of catalog format 2 (its SQL the marker): its definition, no SQL.
        const bool marked = o.kind == "table" && table_marked(o.sql);
        if (marked && !o.def) {
            return make_error(ErrorCode::CORRUPT_DATA, "table {}: its catalog object keeps no definition", o.name);
        }
        // S4d: a partition whose definition keeps its bound: its definition, no SQL.
        const auto def_bound = o.kind == "table" && o.def ? l3::partition_bound_text(o.def.root_object()) : std::nullopt;
        std::vector<ast::StmtP> stmts;
        if (!marked && !def_bound) {
            LOGOS_TRY(stmts, parse_sql(o.sql));
            // A table's (format 1): its CREATE TABLE and the ALTER TABLEs since (T-h).
            if (stmts.empty() || (stmts.size() != 1 && o.kind != "table")) {
                return make_error(ErrorCode::CORRUPT_DATA, "a catalog object's SQL is not one statement: {}", o.sql);
            }
        }
        static const ast::Stmt no_stmt{};
        const auto& s = marked || def_bound ? no_stmt : *stmts[0];
        // M4 B5g2: a table's CREATE TABLE an L2 item: its bound and columns read once.
        const bool s_table = s.item && s.item.m.schema_type_code() == l2::code::TableStmt;
        const auto s_bound = s_table ? CreateTableRef(s).part_bound() : nullptr;
        if (o.kind == "table") {
            scope.schema = o.schema;
            std::shared_ptr<Table> parent;
            if (s_bound || def_bound) {
                // P1e: a partition: its parent's columns, CHECKs (its parent first).
                if (o.refs.size() < 3) return make_error(ErrorCode::CORRUPT_DATA, "partition {}: no parent", o.name);
                for (const auto& [k, x]: wcat().tables) {
                    if (x->oid == o.refs[2]) parent = x;
                }
                if (!parent) return false;
            }
            // The table its SQL makes: its CREATE TABLE, its ALTER TABLEs replayed.
            auto replay = [&]() -> Expected<std::shared_ptr<Table>> {
                std::shared_ptr<Table> t;
                if (s_bound) {
                    LOGOS_TRY(t, partition_table_of(*parent, stmts[0], &scope));
                    if (!o.pkeys) { LOGOS_TRY_VOID(partition_legacy_keys(*parent, *t)); }   // P1c2b: one made before
                    for (uint64_t a: o.colorder) t->col_order.push_back(int16_t(a));   // E4
                    apply_col_order(*t);
                }
                else {
                    LOGOS_TRY(t, table_of(s, &scope));
                }
                for (size_t i = 1; i < stmts.size(); i++) {
                    if (stmts[i]->kind != ast::SK::alter_table) {
                        return make_error(ErrorCode::CORRUPT_DATA, "table {}: not an ALTER TABLE in its SQL: {}", o.name, stmts[i]->text);
                    }
                    LOGOS_TRY_VOID(apply_alter(*t, *stmts[i], &scope));
                }
                unqualify_checks(*t);   // written with the names the table had
                t->name = o.name;   // the document's: a rename does not rewrite the SQL
                t->schema = o.schema;
                t->oid = oid;
                if (o.pkeys || !s_bound) t->sql = o.sql;   // (P1c2b: a partition made before, its SQL naming its keys)
                apply_keytree(*t, o.keytree);   // P1c2b
                return t;
            };
            std::shared_ptr<Table> t;
            if (o.def) {
                // S4 (docs/sql-stored-expressions-design.md): its definition, not its
                // SQL replayed. A partition's bound and its own column options its SQL's
                // (its one CREATE TABLE ... PARTITION OF, generated) until S4c.
                t = std::make_shared<Table>();
                t->name = o.name;
                t->schema = o.schema;
                t->oid = oid;
                t->sql = o.sql;
                LOGOS_TRY_VOID(l3::table_from_def(o.def.root_object(), wcat(), *t));
                if (def_bound) {
                    // S4d: its SQL made from its definition, with the names now, and parsed
                    // for its bound's AST (as CREATE ... PARTITION OF's is).
                    t->part_parent = parent->oid;
                    for (uint64_t a: o.colorder) t->col_order.push_back(int16_t(a));   // E4: its columns already in it
                    auto schema_named = [&](uint64_t oid) {
                        for (const auto& [n, sc]: wcat().schemas) {
                            if (sc == oid) return n;
                        }
                        return std::string("public");
                    };
                    t->sql = ddl_impl::partition_sql(*t, schema_named(t->schema), *parent, schema_named(parent->schema), nullptr, nullptr, &*def_bound);
                    LOGOS_TRY(auto ps, parse_sql(t->sql));
                    if (ps.size() != 1 || ps[0]->kind != ast::SK::create_table || !CreateTableRef(*ps[0]).part_bound()) {
                        return make_error(ErrorCode::CORRUPT_DATA, "partition {}: the SQL of its definition does not parse: {}", o.name, t->sql);
                    }
                    t->part_bound = CreateTableRef(*ps[0]).part_bound();
                    t->part_stmt = ps[0];
                }
                else if (s_bound) {
                    t->part_parent = parent->oid;
                    t->part_bound = s_bound;
                    t->part_stmt = stmts[0];
                    for (uint64_t a: o.colorder) t->col_order.push_back(int16_t(a));   // E4: its columns already in it
                    // S4d: written before it: its own options its SQL's.
                    for (const auto& cd: CreateTableRef(s).columns()) {
                        const int c = t->find(cd.name);
                        if (c < 0) continue;
                        if (cd.not_null) t->cols[size_t(c)].own_nn = true;
                        if (cd.default_) t->cols[size_t(c)].own_default = true;
                    }
                }
                LOGOS_TRY_VOID(l3::check_table(*t));
#ifndef NDEBUG
                // L4: the definition is the table its SQL makes, checked at the load's
                // end (its sequences' defaults set then).
                if (!o.hstale && !marked && !def_bound) {   // (S4b: a history a rename made stale is not the table; S4c, S4d: none)
                    LOGOS_TRY(auto r, replay());
                    l4_checks.emplace_back(std::move(r), &o);
                }
#endif
            }
            else {
                LOGOS_TRY(t, replay());
            }
            if (t->part_spec) {
                // P1e: a partitioned table: no containers.
                for (auto& u: t->uniques) u.ctr = 0;
                t->cluster = -1;
                wcat().tables.emplace(rel_key(t->schema, t->name), t);
                return true;
            }
            if (o.containers.size() == t->uniques.size() + 2) {
                t->large = o.containers.back();   // the large-value table (T6)
            }
            else if (o.containers.size() != t->uniques.size() + 1) {
                return make_error(ErrorCode::CORRUPT_DATA, "table {}: {} containers for {} unique keys", o.name,
                                  o.containers.size(), t->uniques.size());
            }
            t->ctr = o.containers[0];
            for (size_t k = 0; k < t->uniques.size(); k++) {
                t->uniques[k].ctr = o.containers[k + 1];
            }
            if (!o.mvquery.empty()) {   // G11
                LOGOS_TRY(auto mq, parse_sql(o.mvquery));
                if (mq.size() != 1 || !statement_query(*mq[0])) {
                    return make_error(ErrorCode::CORRUPT_DATA, "materialized view {}: its query is not one query: {}", o.name, o.mvquery);
                }
                t->mv_sql = o.mvquery;
                t->mv_query = statement_query(*mq[0]);
                t->populated = !o.mvnodata;
                if (o.mvdef) {   // M3 Q3b: its query made from the tree once all is loaded
                    LOGOS_TRY(auto d, storage_impl::copy_def(o.mvdef));
                    t->mv_def = std::make_shared<const lw::WritCtr>(std::move(d));
                }
            }
            t->cluster = cluster_column(*t);
            if (t->cluster >= 0) {
                LOGOS_TRY(auto c, clustered(t->ctr));
                LOGOS_TRY(auto n, catch_as_error([&]{ return c->size(); }));
                t->size_hint = int64_t(n) + 1;
            }
            else {
                LOGOS_TRY(auto h, heap(t->ctr));
                LOGOS_TRY(auto next, catch_as_error([&]{ return h->next_rid(); }));
                t->size_hint = int64_t(next);
            }
            wcat().tables.emplace(rel_key(t->schema, t->name), t);
        }
        else if (o.kind == "index") {
            // M4 B5f: CREATE INDEX an L2 item.
            const IndexRef ir(s);
            const std::vector<std::string> ir_cols = ir.cols().strings(), ir_opclasses = ir.opclasses().strings();
            const auto ir_exprs = ir.index_exprs();
            const auto ir_opclass_params = ir.opclass_params();
            Index ix;
            ix.oid = oid;
            ix.name = o.name;
            ix.schema = o.schema;
            ix.unique = ir.unique();
            ix.sql = o.sql;
            // Its table by OID: the last of its references.
            auto t = wcat().tables.end();
            for (auto i = wcat().tables.begin(); i != wcat().tables.end(); ++i) {
                if (!o.refs.empty() && i->second->oid == o.refs.back()) t = i;
            }
            if (t == wcat().tables.end()) return false;   // P1e: a partition's, loaded later
            ix.table = t->first;
            for (size_t i = 0; i < ir_cols.size(); i++) {
                const bool expr = i < ir_exprs.size() && ir_exprs[i];
                ix.cols.push_back(expr ? -1 : t->second->find(ir_cols[i]));
                ix.exprs.push_back(expr ? ir_exprs[i] : nullptr);
            }
            ix.nulls_not_distinct = ir.nulls_not_distinct() && ix.unique;   // H-R7
            for (const auto& n: ir.index_include()) {   // PB4
                const int c = t->second->find(n);
                if (c < 0) return make_error(ErrorCode::CORRUPT_DATA, "index {}: its INCLUDE column {} is not its table's", o.name, n);
                ix.include.push_back(c);
            }
            if (!ix.derived()) ix.exprs.clear();
            ix.options = ir.index_options();
            if (std::ranges::all_of(ix.options, [](int16_t o) { return o == 0; })) ix.options.clear();
            ix.where = ir.where();
            LOGOS_TRY_VOID(l3::check_index(*t->second, ix));
            ix.reloptions = ir.reloptions();
            ix.ctr = o.containers.empty() ? 0 : o.containers[0];
            ix.parent = o.ixparent;   // P1c2a
            ix.valid = !o.ixinvalid;
            // R2, FTS4: a gist index is built as GIN (CREATE INDEX refuses another).
            ix.gin = ir.object_kind() == "gin" || ir.object_kind() == "gist";
            ix.gist = ir.object_kind() == "gist";
            if (ix.gin && !ir_opclasses.empty()) ix.opclass = ir_opclasses[0];
            if (ix.gin && !ir_opclass_params.empty()) ix.opclass_params = ir_opclass_params[0];
            if (!ix.gin && std::ranges::any_of(ir_opclasses, [](const std::string& c) { return !c.empty(); })) {
                ix.opclasses = ir_opclasses;   // H-R7
            }
            if (ix.unique && !ix.derived()) {
                t->second->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
            }
            wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
        }
        else {
            View v;
            v.oid = oid;
            v.name = o.name;
            v.schema = o.schema;
            if (s.kind != ast::SK::create_view) return make_error(ErrorCode::CORRUPT_DATA, "view {}: its SQL is not CREATE VIEW", o.name);
            v.cols = ViewRef(s).cols();   // B5g1
            v.query = statement_query(s);
            v.sql = o.sql;
            v.options = ViewRef(s).reloptions();   // H-R5
            for (auto& [n, val]: v.options) if (val.empty()) val = "true";
            if (o.def) {   // M3 Q3: its query made from the tree once all is loaded
                LOGOS_TRY(auto d, storage_impl::copy_def(o.def));
                v.def = std::make_shared<const lw::WritCtr>(std::move(d));
            }
            wcat().views.emplace(rel_key(v.schema, v.name), std::move(v));
        }
        return true;
    };
    for (auto& [oid, o]: objs) {
        saw_containers(o);
        if (o.kind == "fkey") {
            fkey_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "function") {
            function_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "trigger") {
            trigger_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "policy") {
            policy_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "schema") {
            wcat().schemas.emplace(o.name, oid);
        }
        if (o.kind == "sequence") {
            // Its CREATE SEQUENCE, every option written (sequence_sql).
            LOGOS_TRY(auto stmts, parse_sql(o.sql));
            if (stmts.size() != 1 || stmts[0]->kind != ast::SK::create_sequence || o.containers.size() != 1) {
                return make_error(ErrorCode::CORRUPT_DATA, "a sequence's catalog object is not one CREATE SEQUENCE: {}", o.sql);
            }
            LOGOS_TRY(auto def, sequence_of(NamedRef(*stmts[0]).seq(), nullptr, std::nullopt, nullptr));   // B5b
            auto q = std::make_shared<Sequence>(std::move(def));
            q->name = o.name;   // the document's: a rename does not rewrite the SQL
            q->schema = o.schema;
            q->oid = oid;
            q->ctr = o.containers[0];
            q->sql = o.sql;
            if (o.owner.size() >= 2) {
                q->owner = o.owner[0];
                q->owner_col = int16_t(o.owner[1]);
                q->identity = o.owner.size() == 3 && o.owner[2] == 1;
            }
            for (size_t i = 0; i + 1 < o.defaults.size(); i += 2) q->defaults.emplace_back(o.defaults[i], int16_t(o.defaults[i + 1]));
            wcat().sequences.emplace(rel_key(q->schema, q->name), std::move(q));
            continue;
        }
        if (o.kind != "table" && o.kind != "index" && o.kind != "view") {
            continue;
        }
        LOGOS_TRY(bool done, load_rel(oid, o));
        if (!done) later.emplace_back(oid, &o);
    }
    // P1e: a partition whose parent comes later (ATTACH: an older table), an
    // index of such a partition: once what they need is there.
    for (bool progress = true; progress && !later.empty();) {
        progress = false;
        for (size_t k = 0; k < later.size();) {
            LOGOS_TRY(bool done, load_rel(later[k].first, *later[k].second));
            if (done) {
                later.erase(later.begin() + ptrdiff_t(k));
                progress = true;
            }
            else k++;
        }
    }
    if (!later.empty()) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} {}: its parent or table is not in the catalog", later[0].second->kind, later[0].second->name);
    }
    // FK1: the foreign keys, on their tables (by RID: renames keep them).
    for (const auto& [oid, o]: fkey_docs) {
        LOGOS_TRY_VOID(attach_fkey(oid, *o));
    }
    for (const auto& [oid, o]: trigger_docs) {
        LOGOS_TRY_VOID(attach_trigger(oid, *o));
    }
    for (const auto& [oid, o]: policy_docs) {
        LOGOS_TRY_VOID(attach_policy(oid, *o));
    }
    // Functions: their SQL's row types are their tables' (qualified).
    for (const auto& [oid, o]: function_docs) {
        scope.schema = o->schema;   // its user types (G3) as the tables' are found
        LOGOS_TRY(auto f, function_of_sql(o->sql, [&](std::string_view schema, std::string_view name) -> std::optional<RowTypeRef> {
            auto sit = wcat().schemas.find(schema);
            if (sit == wcat().schemas.end()) return std::nullopt;
            auto t = wcat().tables.find(rel_key(sit->second, name));
            if (t == wcat().tables.end()) return std::nullopt;
            return RowTypeRef{t->second, std::string(schema)};
        }, &scope));
        f->schema = o->schema;
        f->oid = oid;
        f->sql = o->sql;
        if (o->def) {   // M3 Q5: its body's tree (its text printed once all is loaded)
            LOGOS_TRY(auto d, storage_impl::copy_def(o->def));
            f->def = std::make_shared<const lw::WritCtr>(std::move(d));
        }
        // Its body's objects: the document's references past its schema and row types.
        const auto rts = f->rowtypes();
        for (uint64_t r: o->refs) {
            if (r != o->schema && std::ranges::find(rts, r) == rts.end()) f->refs.push_back(r);
        }
        wcat().functions[oid] = std::move(f);
    }
    // The defaults nextval of a sequence, with its name now (SQ2: the
    // table's SQL has `serial`, or the name the sequence had then).
    for (const auto& [k, q]: wcat().sequences) {
        for (const auto& [toid, attnum]: q->defaults) seq_default_set(*q, toid, attnum);
        if (q->identity) seq_default_set(*q, q->owner, q->owner_col);   // SQ3: its internal default
    }
    // M3 Q3: a view with a tree: its query made from it, the objects it names by RID
    // (all of them loaded now).
    {
        l3::Scope sc;
        sc.cat = &wcat();
        // Q5: each with the text its tree prints (what a reread compares).
        for (auto& [k, v]: wcat().views) {
            if (!v.def) continue;
            LOGOS_TRY(v.query, l3::query_l2(*v.def, sc));
            LOGOS_TRY(v.def_text, query_sql(*v.query));
        }
        for (auto& [k, t]: wcat().tables) {
            if (t->mv_def) {
                LOGOS_TRY(t->mv_query, l3::query_l2(*t->mv_def, sc));
                LOGOS_TRY(t->mv_def_text, query_sql(*t->mv_query));
            }
            for (auto& pol: t->policies) {   // Q4
                if (!pol.def) continue;
                l3::Scope ps;
                ps.cat = &wcat();
                ps.table = t.get();
                LOGOS_TRY(auto back, l3::policy_ast(*pol.def, ps));
                pol.using_expr = back.using_;
                pol.check_expr = back.check;
                LOGOS_TRY(pol.def_text, storage_impl::printed_policy(*pol.def, *t, wcat()));
            }
        }
        for (auto& [oid, f]: wcat().functions) {
            if (!f->def) continue;
            auto nf = std::make_shared<Function>(*f);
            LOGOS_TRY(nf->def_text, storage_impl::printed_body(nf->body_kind, *nf->def, wcat()));
            f = std::move(nf);
        }
    }
#ifndef NDEBUG
    for (auto& [r, o]: l4_checks) {
        for (const auto& [k, q]: wcat().sequences) {
            auto set = [&](uint64_t toid, int16_t attnum) {
                if (toid != r->oid) return;
                const int c = column_at(*r, attnum);
                if (c >= 0) r->cols[size_t(c)].default_ = seq_default_of(*q);
            };
            for (const auto& [toid, attnum]: q->defaults) set(toid, attnum);
            if (q->identity) set(q->owner, q->owner_col);
        }
        // The table loaded (its sequences' defaults set) against the replay's.
        const Table* loaded = nullptr;
        for (const auto& [k, x]: wcat().tables) {
            if (x->oid == r->oid) loaded = x.get();
        }
        if (!loaded) return sql_error("XX000", std::format("table {}: not loaded", o->name));
        LOGOS_TRY(auto ld, l3::table_def(*loaded, wcat(), false));   // (S6c: sources not compared)
        LOGOS_TRY(auto rd, l3::table_def(*r, wcat(), false));
        if (auto diff = l3::table_def_diff(ld.root_object(), rd.root_object()); !diff.empty()) {
            return sql_error("XX000", std::format("table {}: its definition is not the table its SQL makes: {}", o->name, diff));
        }
    }
#endif
    return {};
}
}   // namespace memoria::sql

