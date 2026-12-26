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

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/mcp.hpp>

#include <exception>

namespace memoria::datascope {

using logos::writ::Object;
using mcp::ToolError;

namespace {

#ifdef MEMORIA_DATASCOPE_ENGINE
#define DATASCOPE_DIALECT "PostgreSQL dialect, Memoria's SQL engine"
#else
#define DATASCOPE_DIALECT "SQLite dialect"
#endif

constexpr std::string_view instructions =
    "Datascope runs SQL (" DATASCOPE_DIALECT ") over introspection relations of Memoria stores. "
    "Open a store with open_store(name, path); the name is the store_id column of every store "
    "relation, and several stores can be open at once. Call schema first: it lists the relations, their columns with types and docs, and the access "
    "patterns, the column sets that make a lookup cheap. Bind those columns with = in joins and "
    "WITH RECURSIVE queries (each step then is a point lookup, not a scan). Every relation that is "
    "part of a hierarchy carries its parent's key. Query results are limited to `limit` rows "
    "(default 200); `truncated` says when there were more. Columns named error carry read "
    "errors as values, so a damaged object still shows as a row.";

constexpr mcp::Tool tools[] = {
    {"query", "Run SQL",
     "Run SQL (" DATASCOPE_DIALECT ", WITH RECURSIVE included) over the introspection relations. Returns "
     "JSON: {columns, rows (arrays in column order), row_count, truncated}. Several statements may "
     "be given; the result is the last one's.",
     R"({"type":"object","properties":{"sql":{"type":"string","description":"SQL text"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many rows are returned"}},)"
     R"("required":["sql"],"additionalProperties":false})",
     true},
    {"schema", "Relation schema",
     "The relations: name, description, columns (name, type, description) and access patterns "
     "(bound columns, cost, rows). Types: integer, real, text, bytes, identifier (text in SQL).",
     R"({"type":"object","properties":{"relation":{"type":"string","description":"Only this relation"}},"additionalProperties":false})",
     true},
    {"open_store", "Open a store",
     "Open a Memoria store file for inspection under a name, its store_id in every relation. The kind "
     "(swmr-cow, swmr-cowlite, oltp, lmdb, memory) is detected from the file. The store is read as it is on "
     "disk and never written. lock takes a shared lock on an SWMR store, which fails while a writer "
     "has it open; without it a live store can be inspected. Returns the store's name, path, kind and profile.",
     R"({"type":"object","properties":{"name":{"type":"string","description":"The store_id to use"},)"
     R"("path":{"type":"string","description":"The store file; for LMDB, the data file"},)"
     R"("lock":{"type":"boolean","default":false,"description":"Take a shared lock, SWMR only"}},)"
     R"("required":["name","path"],"additionalProperties":false})",
     false},
    {"close_store", "Close a store", "Close a store opened with open_store.",
     R"({"type":"object","properties":{"name":{"type":"string"}},"required":["name"],"additionalProperties":false})",
     false},
    {"list_stores", "List stores", "The stores opened for inspection: name, path, kind, profile, lock.",
     R"({"type":"object","properties":{},"additionalProperties":false})",
     true},
    {"dump_block", "Dump a node",
     "The text dump of one B-tree node of an open store (the node_dump relation): a first line naming the "
     "block, its snapshot and container, then the dump. Without snapshot_id the node is read in the first "
     "snapshot of the history that has it. block_id is a block id or a block UID as nodes.block_id and "
     "nodes.block_uid give them; on a memory store only the UID is the same in every load of the file.",
     R"({"type":"object","properties":{"store":{"type":"string","description":"The store_id"},)"
     R"("block_id":{"type":"string","description":"The block id or block UID, e.g. COW<{1|...}>"},)"
     R"("snapshot_id":{"type":"string","description":"Read the node in this snapshot"}},)"
     R"("required":["store","block_id"],"additionalProperties":false})",
     true},
    {"check", "Check a store",
     "Run the consistency checks of a store, one snapshot of it, or one container in a snapshot (the "
     "checks relation). Returns {store, snapshot_id, ctr_id, findings: [{snapshot_id, ctr_id, severity, "
     "message}], count, truncated}; no findings means the checks passed. A whole-store check reads every "
     "snapshot and can take a while on a large store.",
     R"({"type":"object","properties":{"store":{"type":"string","description":"The store_id"},)"
     R"("snapshot_id":{"type":"string","description":"Only this snapshot"},)"
     R"("ctr_id":{"type":"string","description":"Only this container; needs snapshot_id"}},)"
     R"("required":["store"],"additionalProperties":false})",
     true},
};

std::optional<std::string_view> str_field(const Object& o, std::string_view key) {
    if (auto v = o.get(key)) return v->as_str();
    return std::nullopt;
}

std::string run_query(Session& s, const McpOptions& opts, const Object& args) {
    auto sql = str_field(args, "sql");
    if (!sql) throw ToolError{"query: the argument sql (a string) is required"};
    std::size_t limit = opts.default_limit;
    if (auto l = args.get("limit"); l && !l->is_null()) {
        auto i = l->as_i64();
        if (!i || *i < 1) throw ToolError{"query: limit must be a positive integer"};
        limit = std::min<std::size_t>(static_cast<std::size_t>(*i), opts.max_limit);
    }
    std::vector<ResultSet> results;
    try {
        results = s.db().run(*sql, limit);
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("SQL error: ") + e.what()};
    }
    JsonWriter w;
    w.begin_object();
    w.key("columns").begin_array();
    if (!results.empty())
        for (auto& c: results.back().columns) w.value(c);
    w.end_array();
    w.key("rows").begin_array();
    if (!results.empty())
        for (auto& r: results.back().rows) {
            w.begin_array();
            for (auto& v: r) w.value(v);
            w.end_array();
        }
    w.end_array();
    w.key("row_count").value(static_cast<std::uint64_t>(results.empty() ? 0 : results.back().rows.size()));
    w.key("truncated").value(!results.empty() && results.back().truncated);
    w.end_object();
    return w.take();
}

std::string run_schema(Session& s, const Object& args) {
    auto only = str_field(args, "relation");
    if (args.get("relation") && !only) throw ToolError{"schema: relation must be a string"};
    if (only && !s.catalog().find(*only)) throw ToolError{"schema: no relation named " + std::string(*only)};
    JsonWriter w;
    w.begin_object().key("relations").begin_array();
    for (auto& r: s.catalog().relations()) {
        if (only && r->name() != *only) continue;
        w.begin_object();
        w.key("name").value(r->name());
        w.key("doc").value(r->doc());
        w.key("columns").begin_array();
        for (auto& c: r->columns()) {
            w.begin_object();
            w.key("name").value(c.name);
            w.key("type").value(introspect::to_string(c.type));
            w.key("doc").value(c.doc);
            w.end_object();
        }
        w.end_array();
        w.key("access_patterns").begin_array();
        for (auto& p: r->access_patterns()) {
            w.begin_object().key("bound").begin_array();
            for (auto i: p.bound.indices()) w.value(r->columns()[i].name);
            w.end_array();
            w.key("cost").value(p.cost).key("rows").value(p.rows);
            w.end_object();
        }
        w.end_array();
        w.end_object();
    }
    w.end_array().end_object();
    return w.take();
}


void write_store(JsonWriter& w, const StoreInfo& st) {
    w.begin_object();
    w.key("name").value(st.name);
    w.key("path").value(st.path);
    w.key("kind").value(st.kind);
    w.key("profile").value(st.profile);
    w.key("lock").value(st.shared_lock);
    w.end_object();
}

void require_stores(const Session& s, std::string_view tool) {
    if (!s.has_stores()) throw ToolError{std::string(tool) + ": " + std::string(stores_not_available())};
}

std::string run_open_store(Session& s, const Object& args) {
    require_stores(s, "open_store");
    auto n = str_field(args, "name");
    auto p = str_field(args, "path");
    if (!n || !p) throw ToolError{"open_store: the arguments name and path (strings) are required"};
    bool lock = false;
    if (auto l = args.get("lock"); l && !l->is_null()) {
        auto b = l->as_bool();
        if (!b) throw ToolError{"open_store: lock must be a boolean"};
        lock = *b;
    }
    StoreInfo info;
    try {
        info = s.open_store(*n, *p, lock);
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("open_store: ") + e.what()};
    }
    JsonWriter w;
    write_store(w, info);
    return w.take();
}

std::string run_close_store(Session& s, const Object& args) {
    require_stores(s, "close_store");
    auto n = str_field(args, "name");
    if (!n) throw ToolError{"close_store: the argument name (a string) is required"};
    try {
        s.close_store(*n);
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("close_store: ") + e.what()};
    }
    return "closed " + std::string(*n);
}

std::string run_list_stores(Session& s) {
    require_stores(s, "list_stores");
    JsonWriter w;
    w.begin_object().key("stores").begin_array();
    for (auto& st: s.stores()) write_store(w, st);
    w.end_array().end_object();
    return w.take();
}

std::string run_dump_block(Session& s, const Object& args) {
    require_stores(s, "dump_block");
    auto store = str_field(args, "store");
    if (!store) throw ToolError{"dump_block: the argument store (a string) is required"};
    auto block = str_field(args, "block_id");
    if (!block) throw ToolError{"dump_block: the argument block_id (a string) is required"};
    std::optional<std::string_view> snapshot;
    if (auto v = args.get("snapshot_id"); v && !v->is_null()) {
        auto t = v->as_str();
        if (!t) throw ToolError{"dump_block: snapshot_id must be a string"};
        snapshot = *t;
    }
    try {
        auto d = s.dump_block(*store, *block, snapshot);
        return "block " + d.block_id + " (uid " + d.block_uid + ") in snapshot " + d.snapshot_id + ", container " + d.ctr_id + "\n" + d.text;
    }
    catch (const std::exception& e) {
        std::string m = e.what();
        throw ToolError{m.starts_with("dump_block: ") ? m : "dump_block: " + m};
    }
}

// Reads the checks relation with the store, snapshot and container bound.
std::string run_check(Session& s, const McpOptions& opts, const Object& args) {
    require_stores(s, "check");
    auto store = str_field(args, "store");
    if (!store) throw ToolError{"check: the argument store (a string) is required"};
    auto field = [&](std::string_view key) -> std::optional<std::string_view> {
        auto v = args.get(key);
        if (!v || v->is_null()) return std::nullopt;
        auto t = v->as_str();
        if (!t) throw ToolError{"check: " + std::string(key) + " must be a string"};
        return *t;
    };
    auto snapshot = field("snapshot_id");
    auto ctr = field("ctr_id");
    if (ctr && !snapshot) throw ToolError{"check: ctr_id needs snapshot_id (a container is checked in one snapshot)"};

    bool open = false;
    for (auto& st: s.stores())
        if (st.name == *store) open = true;
    if (!open) throw ToolError{"check: no store named " + std::string(*store) + " is open (open_store first)"};

    auto rel = s.catalog().get("checks");
    if (!rel) throw ToolError{"check: the checks relation is missing"};
    introspect::Bindings b;
    b.bind(0, introspect::Value(std::string(*store)));
    if (snapshot) b.bind(1, introspect::Value::identifier(*snapshot));
    if (ctr) b.bind(2, introspect::Value::identifier(*ctr));

    JsonWriter w;
    w.begin_object();
    w.key("store").value(*store);
    w.key("snapshot_id");
    if (snapshot) w.value(*snapshot); else w.null();
    w.key("ctr_id");
    if (ctr) w.value(*ctr); else w.null();
    w.key("findings").begin_array();
    std::uint64_t count = 0;
    bool truncated = false;
    try {
        auto cur = rel->open_filtered(b);
        while (cur->next()) {
            if (count == opts.max_limit) {
                truncated = true;
                break;
            }
            count++;
            w.begin_object();
            w.key("snapshot_id").value(cur->column(1));
            w.key("ctr_id").value(cur->column(2));
            w.key("severity").value(cur->column(4));
            w.key("message").value(cur->column(5));
            w.end_object();
        }
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("check: ") + e.what()};
    }
    w.end_array();
    w.key("count").value(count);
    w.key("truncated").value(truncated);
    w.end_object();
    return w.take();
}

std::string run(std::string_view tool, Session& session, const McpOptions& opts, const Object& args) {
    if (tool == "query") return run_query(session, opts, args);
    if (tool == "schema") return run_schema(session, args);
    if (tool == "open_store") return run_open_store(session, args);
    if (tool == "close_store") return run_close_store(session, args);
    if (tool == "list_stores") return run_list_stores(session);
    if (tool == "check") return run_check(session, opts, args);
    if (tool == "dump_block") return run_dump_block(session, args);
    throw ToolError{std::string(tool) + ": not implemented"};
}

constexpr mcp::About about_datascope{"datascope", "Memoria Datascope", "0.1.0", instructions};

}

const mcp::About& McpService::about() const noexcept { return about_datascope; }

std::span<const mcp::Tool> McpService::tools() const noexcept { return datascope::tools; }

void McpService::begin() { session_.db().set_budget(opts_.query_budget); }

std::expected<std::string, ToolError> McpService::call(std::string_view tool, const Object& args) {
    try {
        return run(tool, session_, opts_, args);
    }
    catch (const ToolError& e) {
        return std::unexpected(e);
    }
}

}
