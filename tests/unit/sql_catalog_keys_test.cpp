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

// The catalog's Names and Depends (docs/replication-ddl-design.md). The law RD2: they
// have what the objects' documents give, and nothing else: each object found by its
// schema, kind and name, and for each object a document refers to, or its trees name, a
// key of the two RIDs. The test reads the store's file itself, after each statement that
// makes, changes or drops an object. In builds with assertions the engine looks at the
// same before a commit that changed the catalog, and ends the process where it is broken.

#include <memoria/sql/database.hpp>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

namespace lw = logos::writ;

using Objects = Multimap<RowId, UTinyInt>;
using Names = Map<WritKey, WritDoc>;
using Depends = Set<Varchar>;

ApiProfileCtrID<CoreApiProfile> ctr_id(uint64_t n)
{
    ApiProfileCtrID<CoreApiProfile> id(n, 0x5157, 0x5157, n);
    id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
    return id;
}

struct File {
    std::string path = (std::filesystem::temp_directory_path() / std::format("catalog_keys_{}.mdb", ::getpid())).string();
    File() { std::filesystem::remove(path); }
    ~File() { std::filesystem::remove(path); }
};

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) FAIL(text + ": " + to_string(r.error()));
}

struct Object {
    std::string kind, name;
    uint64_t schema{};
    std::vector<uint64_t> refs, names;
};

using Key = std::pair<uint64_t, uint64_t>;   // the object referred to, the one that refers to it

struct Catalog {
    std::map<uint64_t, Object> objects;
    std::set<Key> depends;
    size_t names{};
    std::vector<std::string> wrong;   // the objects that their names do not lead to

    uint64_t rid(std::string_view kind, std::string_view name) const
    {
        for (const auto& [rid, o]: objects) {
            if (o.kind == kind && o.name == name) return rid;
        }
        return 0;
    }
    // The object's schema; nothing: there is no such object.
    std::optional<uint64_t> schema_of(std::string_view kind, std::string_view name) const
    {
        const auto it = objects.find(rid(kind, name));
        return it == objects.end() ? std::nullopt : std::optional(it->second.schema);
    }
    bool has(std::string_view on, std::string_view by) const { return depends.contains({rid("table", on), rid("table", by)}); }
};

Object object_of(std::span<const uint8_t> row)
{
    std::vector<uint64_t> words((row.size() + 7) / 8);
    std::memcpy(words.data(), row.data(), row.size());
    auto doc = writ_load_image({reinterpret_cast<const uint8_t*>(words.data()), row.size()});
    REQUIRE(doc);
    const lw::Object root = doc->root_object();
    const auto& map = root.as_map();
    auto at = [&](std::string_view k) { return lw::Object(map.get(k), nullptr); };
    auto list = [&](std::string_view k) {
        std::vector<uint64_t> r;
        const auto o = at(k);
        if (!o.is_array()) return r;
        for (uint64_t i = 0; i < o.as_array().size(); i++) r.push_back(uint64_t(lw::Object(o.as_array().get(i), nullptr).as_i64().value_or(0)));
        return r;
    };
    return {std::string(at("kind").as_str().value_or("")), std::string(at("name").as_str().value_or("")),
            uint64_t(at("schema").as_i64().value_or(0)), list("refs"), list("names")};
}

// A name's key: the schema's RID, a letter of the kind, the name.
std::string name_of(const Object& o)
{
    static const std::map<std::string, char> letters{
        {"schema", 'n'}, {"tablespace", 't'}, {"database", 'd'}, {"fkey", 'c'}, {"trigger", 'g'}, {"policy", 'y'}, {"function", 'p'},
        {"role", 'a'}, {"collation", 'l'}, {"extension", 'x'}, {"server", 'v'}, {"usermapping", 'u'}, {"wrapper", 'w'},
        {"tsparser", 'S'}, {"tstemplate", 'T'}, {"tsdict", 'D'}, {"tsconfig", 'C'}, {"dbattr", 'b'}, {"predefrole", 'P'},
        {"table", 'r'}, {"view", 'r'}, {"index", 'r'}, {"sequence", 'r'}, {"type", 'r'}};
    INFO(o.kind);
    REQUIRE(letters.contains(o.kind));
    return std::format("{}/{}/{}", o.schema, letters.at(o.kind), o.name);
}

WritKeyImage key_of(std::string_view s)
{
    auto doc = lw::WritCtr::make(64 + s.size());
    REQUIRE(doc);
    auto v = memoria::detail::dt_make_str(doc->arena(), s);
    REQUIRE(v);
    auto k = writ_key_image(datatype_of<Varchar>(), *v);
    REQUIRE(k);
    return std::move(*k);
}

Catalog read(const std::string& path)
{
    Catalog r;
    auto store = open_oltp_store(U8String(path), SWMRParams(32));
    {
        auto snp = store->open();
        const auto objects = find<Objects>(snp, ctr_id(1));
        const auto names = find<Names>(snp, ctr_id(2));
        const auto depends = find<Depends>(snp, ctr_id(3));
        objects->scan(1, [&](uint64_t rid, std::span<const uint8_t> row) {
            r.objects.emplace(rid, object_of(row));
            return true;
        });
        for (const auto& [rid, o]: r.objects) {
            auto d = writ_find(*names, key_of(name_of(o)).view());
            REQUIRE(d);
            const int64_t to = *d ? lw::Object((*d)->root_object().as_map().get("oid"), nullptr).as_i64().value_or(0) : 0;
            if (uint64_t(to) != rid) r.wrong.push_back(std::format("{} {} \"{}\": {}", o.kind, rid, o.name, to));
        }
        r.names = size_t(names->size());
        for (auto cur = ctr::cursor(*depends, 0); cur; cur.advance()) {
            const auto view = cur.key();
            const std::string k(view.data(), view.size());
            const auto on = dense::key_int(k, 0);
            const auto by = dense::key_rid(k, dense::key_column_size(k, 0));
            REQUIRE((on && by));
            r.depends.emplace(uint64_t(*on), uint64_t(*by));
        }
    }
    store->close();
    return r;
}

std::string shown(const Catalog& c, uint64_t rid)
{
    const auto it = c.objects.find(rid);
    return it == c.objects.end() ? std::format("{} (none)", rid) : std::format("{} {} \"{}\"", it->second.kind, rid, it->second.name);
}

void check_keys(const Catalog& c)
{
    for (const auto& w: c.wrong) FAIL_CHECK("a name does not lead to its object: " << w);
    CHECK(c.names == c.objects.size());
    std::set<Key> want;
    for (const auto& [rid, o]: c.objects) {
        for (uint64_t r: o.refs) want.emplace(r, rid);
        for (uint64_t r: o.names) want.emplace(r, rid);
    }
    for (const auto& [on, by]: want) {
        if (!c.depends.contains({on, by})) FAIL_CHECK("no key of " << shown(c, by) << " on " << shown(c, on));
    }
    for (const auto& [on, by]: c.depends) {
        if (!want.contains({on, by})) FAIL_CHECK("a key too many, of " << shown(c, by) << " on " << shown(c, on));
        if (!c.objects.contains(on)) FAIL_CHECK("a key on an object that is not there, of " << shown(c, by));
    }
}

struct Store {
    File file;
    std::optional<Database> db;
    void open()
    {
        db.reset();
        auto o = Database::open(file.path, StoreKind::oltp);
        REQUIRE(o);
        db.emplace(std::move(*o));
    }
    // The statements run one by one, the store read after each.
    Catalog run(const std::vector<std::string>& statements)
    {
        Catalog c;
        for (const auto& s: statements) {
            INFO(s);
            open();
            exec(*db, s);
            db.reset();
            c = read(file.path);
            check_keys(c);
        }
        return c;
    }
};

}   // namespace

TEST_CASE("catalog keys: a partition's parent, attached and detached", "[sql][catalog-keys]")
{
    Store s;
    s.run({"CREATE TABLE p(a int, b int) PARTITION BY LIST (a); CREATE TABLE q(a int, b int) PARTITION BY LIST (a)",
           "CREATE TABLE p1 PARTITION OF p FOR VALUES IN (1)",
           "CREATE TABLE x(a int, b int)",
           "CREATE TABLE y(a int, b int) PARTITION BY RANGE (b); CREATE TABLE y1 PARTITION OF y FOR VALUES FROM (0) TO (10)"});
    auto c = s.run({"ALTER TABLE p ATTACH PARTITION x FOR VALUES IN (2)", "ALTER TABLE p ATTACH PARTITION y FOR VALUES IN (3)"});
    CHECK(c.has("p", "p1"));
    CHECK(c.has("p", "x"));
    CHECK(c.has("p", "y"));
    CHECK(c.has("y", "y1"));
    CHECK_FALSE(c.has("p", "y1"));

    c = s.run({"ALTER TABLE p DETACH PARTITION p1", "ALTER TABLE p DETACH PARTITION y"});
    CHECK_FALSE(c.has("p", "p1"));
    CHECK(c.has("p", "x"));
    CHECK_FALSE(c.has("p", "y"));
    CHECK(c.has("y", "y1"));

    // To another parent, and both in one transaction.
    c = s.run({"ALTER TABLE q ATTACH PARTITION p1 FOR VALUES IN (1)",
               "BEGIN; ALTER TABLE p DETACH PARTITION x; ALTER TABLE q ATTACH PARTITION x FOR VALUES IN (2); COMMIT"});
    CHECK(c.has("q", "p1"));
    CHECK(c.has("q", "x"));
    CHECK_FALSE(c.has("p", "x"));

    // A leaf with a key of its own; a table written anew while it is a partition.
    c = s.run({"CREATE TABLE k(a int, b int, PRIMARY KEY (a, b)) PARTITION BY LIST (a)",
               "CREATE TABLE k1(a int NOT NULL, b int NOT NULL)",
               "ALTER TABLE k ATTACH PARTITION k1 FOR VALUES IN (1)",
               "ALTER TABLE k ADD COLUMN c text DEFAULT 'x'",
               "ALTER TABLE k DETACH PARTITION k1"});
    CHECK_FALSE(c.has("k", "k1"));

    // What was a partition stays when its old parent goes.
    c = s.run({"DROP TABLE p", "DROP TABLE k", "DROP TABLE q"});
    CHECK(c.rid("table", "y"));
    CHECK(c.rid("table", "k1"));
    CHECK_FALSE(c.rid("table", "x"));
    CHECK(s.run({"DROP TABLE y, k1"}).rid("table", "y1") == 0);
}

TEST_CASE("catalog keys: objects given another name, schema or definition", "[sql][catalog-keys]")
{
    Store s;
    const auto all = [](const Catalog& c) {
        std::set<std::string> r;
        for (const auto& [rid, o]: c.objects) {
            if (o.kind != "wrapper" && o.kind != "predefrole") r.insert(o.kind + " " + o.name);   // (these stay, once made)
        }
        return r;
    };
    s.open();
    s.db.reset();
    const auto empty = all(read(s.file.path));
    s.run({"CREATE SCHEMA s1"});
    // Tables, their constraints and indexes, views.
    auto c = s.run({"CREATE TABLE t(a int PRIMARY KEY, b text); CREATE TABLE u(a int CONSTRAINT u_fk REFERENCES t, b text)",
                    "CREATE INDEX t_b ON t(b)",
                    "ALTER TABLE t RENAME TO t2",
                    "ALTER INDEX t_b RENAME TO t_b2",
                    "ALTER TABLE u RENAME CONSTRAINT u_fk TO u_fk2",
                    "CREATE VIEW v AS SELECT a, b FROM t2",
                    "ALTER VIEW v RENAME TO v2",
                    "CREATE OR REPLACE VIEW v2 AS SELECT a, b FROM u"});
    CHECK((c.rid("table", "t2") && !c.rid("table", "t")));
    CHECK((c.rid("index", "t_b2") && !c.rid("index", "t_b")));
    CHECK(c.rid("fkey", std::format("{}:u_fk2", c.rid("table", "u"))));
    CHECK((c.rid("view", "v2") && !c.rid("view", "v")));
    CHECK(c.depends.contains({c.rid("table", "u"), c.rid("view", "v2")}));
    CHECK_FALSE(c.depends.contains({c.rid("table", "t2"), c.rid("view", "v2")}));
    c = s.run({"CREATE OR REPLACE VIEW v2 AS SELECT u.a, t2.b FROM u JOIN t2 ON t2.a = u.a"});
    CHECK(c.depends.contains({c.rid("table", "u"), c.rid("view", "v2")}));
    CHECK(c.depends.contains({c.rid("table", "t2"), c.rid("view", "v2")}));

    // Functions: a name, what the body names, types of rows.
    c = s.run({"CREATE FUNCTION f(x int) RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT count(*) FROM t2; END",
               "ALTER FUNCTION f(int) RENAME TO g",
               "CREATE OR REPLACE FUNCTION g(x int) RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT count(*) FROM u; END"});
    const auto g = [&] {
        for (const auto& [rid, o]: c.objects) {
            if (o.kind == "function") return rid;
        }
        return uint64_t(0);
    };
    CHECK(c.depends.contains({c.rid("table", "u"), g()}));
    CHECK_FALSE(c.depends.contains({c.rid("table", "t2"), g()}));
    c = s.run({"ALTER TABLE t2 ADD COLUMN n bigint DEFAULT g(1)"});
    CHECK(c.depends.contains({g(), c.rid("table", "t2")}));
    c = s.run({"ALTER TABLE t2 ALTER COLUMN n DROP DEFAULT"});
    CHECK_FALSE(c.depends.contains({g(), c.rid("table", "t2")}));

    // One with a table's row type and another schema; what its body names is among its references. One that calls
    // itself has no key on itself.
    c = s.run({"CREATE FUNCTION h(r t2) RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT 1; END",
               "ALTER FUNCTION h(t2) SET SCHEMA s1",
               "CREATE OR REPLACE FUNCTION s1.h(r t2) RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT count(*) FROM u; END"});
    const uint64_t h = [&] {
        for (const auto& [rid, o]: c.objects) {
            if (o.kind == "function" && o.schema == c.rid("schema", "s1")) return rid;
        }
        return uint64_t(0);
    }();
    REQUIRE(h);
    const auto refers = [&](uint64_t rid) { return std::ranges::contains(c.objects.at(h).refs, rid); };
    CHECK((refers(c.rid("schema", "s1")) && refers(c.rid("table", "t2")) && refers(c.rid("table", "u"))));
    CHECK(c.depends.contains({c.rid("table", "t2"), h}));
    const auto before = s.run({"CREATE FUNCTION rec(n int) RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 0; END"});
    c = s.run({"CREATE OR REPLACE FUNCTION rec(n int) RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT CASE WHEN n > 0 THEN rec(n - 1) ELSE 0 END; END"});
    CHECK(c.depends == before.depends);
    s.run({"DROP FUNCTION rec, s1.h"});

    // Sequences, types, triggers, policies.
    c = s.run({"CREATE SEQUENCE sq", "ALTER SEQUENCE sq RENAME TO sq2", "ALTER TABLE u ADD COLUMN n bigint DEFAULT nextval('sq2')",
           "CREATE TYPE e2 AS ENUM ('a', 'b')",
           "CREATE FUNCTION tg() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
           "CREATE TRIGGER g1 BEFORE INSERT ON u FOR EACH ROW EXECUTE FUNCTION tg()", "ALTER TRIGGER g1 ON u RENAME TO g2",
           "CREATE POLICY p1 ON u USING (a > 0)", "ALTER POLICY p1 ON u RENAME TO p2",
           "ALTER POLICY p2 ON u USING (g(a) > 0)", "ALTER POLICY p2 ON u USING (true)"});
    CHECK((c.rid("sequence", "sq2") && !c.rid("sequence", "sq")));
    CHECK(c.depends.contains({c.rid("sequence", "sq2"), c.rid("table", "u")}));
    CHECK(c.rid("trigger", std::format("{}:g2", c.rid("table", "u"))));
    CHECK(c.rid("policy", std::format("{}:p2", c.rid("table", "u"))));

    // Collations, text search, an extension: with a schema that can be changed.
    c = s.run({"CREATE COLLATION cl (provider = icu, locale = 'de')", "ALTER COLLATION cl RENAME TO cl2", "ALTER COLLATION cl2 SET SCHEMA s1",
           "CREATE TEXT SEARCH CONFIGURATION tc (COPY = pg_catalog.english)", "ALTER TEXT SEARCH CONFIGURATION tc RENAME TO tc2",
           "CREATE TEXT SEARCH DICTIONARY td (TEMPLATE = simple)",
           "ALTER TEXT SEARCH CONFIGURATION tc2 ALTER MAPPING FOR asciiword WITH td",
           "ALTER TEXT SEARCH CONFIGURATION tc2 ALTER MAPPING FOR asciiword WITH simple",
           "ALTER TEXT SEARCH DICTIONARY td SET SCHEMA s1", "ALTER TEXT SEARCH CONFIGURATION tc2 SET SCHEMA s1",
           "CREATE EXTENSION pg_trgm", "ALTER EXTENSION pg_trgm SET SCHEMA s1"});
    const uint64_t s1 = c.rid("schema", "s1");
    CHECK(c.schema_of("collation", "cl2") == s1);
    CHECK(c.schema_of("tsconfig", "tc2") == s1);
    CHECK(c.schema_of("tsdict", "td") == s1);
    for (const auto o: {c.rid("collation", "cl2"), c.rid("tsconfig", "tc2"), c.rid("tsdict", "td"), c.rid("extension", "pg_trgm")}) {
        CHECK(c.depends.contains({s1, o}));
    }

    // Roles, servers.
    c = s.run({"CREATE ROLE r1", "ALTER ROLE r1 RENAME TO r2", "GRANT pg_read_all_data TO r2", "REVOKE pg_read_all_data FROM r2",
           "CREATE SERVER sv FOREIGN DATA WRAPPER hrpc OPTIONS (interface 'acme.Mailer', address 'tcp://localhost:1')", "CREATE USER MAPPING FOR r2 SERVER sv", "ALTER SERVER sv RENAME TO sv2"});
    CHECK((c.rid("role", "r2") && !c.rid("role", "r1")));
    CHECK((c.rid("server", "sv2") && !c.rid("server", "sv")));

    // All of it gone.
    c = s.run({"DROP SERVER sv2 CASCADE", "DROP ROLE r2", "DROP EXTENSION pg_trgm", "DROP SCHEMA s1 CASCADE", "DROP TABLE t2, u CASCADE",
               "DROP FUNCTION tg", "DROP SEQUENCE sq2", "DROP TYPE e2"});
    CHECK(all(c) == empty);
}

#ifndef NDEBUG
TEST_CASE("catalog keys: a key that does not follow from the documents ends the process", "[sql][catalog-keys]")
{
    // In turn: nothing, a key gone, a key too many, a name gone, a name too many, a name that leads elsewhere,
    // an object that others refer to gone, with all that is its own.
    for (int damage = 0; damage < 7; damage++) {
        INFO("damage " << damage);
        Store s;
        s.open();
        exec(*s.db, "CREATE TABLE t(a int); CREATE TABLE u(a int); CREATE VIEW v AS SELECT a FROM t");
        exec(*s.db, "CREATE SCHEMA s; CREATE COLLATION s.c (provider = icu, locale = 'de')");
        s.db.reset();
        const auto c = read(s.file.path);
        const uint64_t t = c.rid("table", "t"), u = c.rid("table", "u"), v = c.rid("view", "v");
        REQUIRE((t && u && v));
        {
            auto store = open_oltp_store(U8String(s.file.path), SWMRParams(32));
            const auto st = store->write([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::YES);
                const auto names = find<Names>(txn, ctr_id(2));
                const auto depends = find<Depends>(txn, ctr_id(3));
                const auto key = [&](uint64_t on, uint64_t by) {
                    std::string k;
                    dense::key_append(Value::of_int(TypeId::int8, int64_t(on)), k);
                    dense::key_append_int(int64_t(by), k);
                    return k;
                };
                const auto name = [&](uint64_t rid) { return key_of(name_of(c.objects.at(rid))); };
                const auto put = [&](const WritKeyImage& k, uint64_t of) {
                    auto d = writ_find(*names, name(of).view());
                    REQUIRE((d && *d));
                    auto own = writ_load_image(writ_image_bytes(**d));
                    REQUIRE(own);
                    REQUIRE(writ_upsert(*names, k.view(), *own));
                };
                const std::string there = key(t, v), more = key(u, v);
                switch (damage) {
                    case 1: REQUIRE(depends->remove(U8StringView(there.data(), there.size()))); break;
                    case 2: depends->upsert(U8StringView(more.data(), more.size())); break;
                    case 3: REQUIRE(names->remove_key(name(u).view())); break;
                    case 4: put(key_of(std::format("{}/r/other", c.objects.at(t).schema)), t); break;
                    case 5: put(name(t), u); break;
                    case 6: {
                        const uint64_t gone = c.rid("schema", "s");
                        REQUIRE(gone);
                        REQUIRE(names->remove_key(name(gone).view()));
                        for (const auto& [on, by]: c.depends) {
                            if (by != gone) continue;
                            const std::string k = key(on, by);
                            REQUIRE(depends->remove(U8StringView(k.data(), k.size())));
                        }
                        const auto objects = find<Objects>(txn, ctr_id(1));
                        objects->remove(gone);
                        break;
                    }
                    default: break;
                }
            });
            REQUIRE(st);
            store->close();
        }
        const pid_t child = ::fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            std::set_terminate([] { ::_exit(33); });
            auto o = Database::open(s.file.path, StoreKind::oltp);
            if (!o) ::_exit(1);
            const auto r = o->exec("CREATE TABLE w(a int)");
            ::_exit(r ? 0 : 2);
        }
        int status = 0;
        REQUIRE(::waitpid(child, &status, 0) == child);
        REQUIRE(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == (damage ? 33 : 0));
    }
}
#endif
