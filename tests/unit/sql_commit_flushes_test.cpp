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
// A database whose store left its last commit at the open, and the setting
// that has it fail instead (docs/oltp-single-flush-design.md, 4).

#include "last_point.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;
using memoria::tests::LastPoint;
namespace fs = std::filesystem;

namespace {

struct Dir {
    fs::path path;
    Dir(): path(fs::temp_directory_path() / std::format("memoria-commit-flushes-{}", ::getpid()))
    {
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~Dir()
    {
        Database::set_commit_flushes(0);
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void run(Database& db, std::string_view text)
{
    if (auto r = db.exec(text); !r) FAIL(std::string(text) + ": " + sql_message(r.error()));
}

// The rows' number, or the error.
std::string count(Database& db)
{
    auto st = db.prepare("SELECT count(*) FROM t");
    if (!st) return sql_message(st.error());
    auto more = st->step();
    if (!more) return sql_message(more.error());
    return format(st->column(0)).value_or("NULL");
}

using Open = std::function<Expected<Database>(const std::string&)>;

// What a power cut leaves after the last row's commit has returned.
void make(const Open& open, const std::string& path, const std::string& left, int rows)
{
    auto db = open(path);
    REQUIRE(db);
    CHECK(db->dropped_point() == "");
    run(*db, "CREATE TABLE t(a int)");
    for (int i = 1; i <= rows; i++) run(*db, std::format("INSERT INTO t VALUES ({})", i));
    fs::copy_file(path, left, fs::copy_options::overwrite_existing);
}

LastPoint::Kind damage(const std::string& path, bool damages = true)
{
    auto device = value_or_throw(store::FileDevice::open(path, {}));
    LastPoint point(*device);
    REQUIRE(point.size() > 1);
    if (damages) point.damage_all();
    return point.kind;
}

}

TEST_CASE("sql commit flushes: a damaged last commit is left and told, or is an error", "[sql][commit-flushes]")
{
    if (std::getenv("MEMORIA_SWMR_SINGLE_FLUSH")) SKIP("the environment says how many flushes there are");
    const Dir dir;
    const auto file = [&](const char* name) { return (dir.path / name).string(); };
    const Open database = [](const std::string& p) { return Database::open(p, StoreKind::oltp); };
    // The cluster's system database is opened in a way of its own.
    const Open cluster = [&](const std::string& p) {
        return fs::exists(p) ? Database::open_cluster(p, [](const UUID&) { return false; }) : Database::open(p, StoreKind::oltp);
    };
    for (const auto& [name, open]: {std::pair{"database", database}, std::pair{"cluster", cluster}}) {
        INFO(name);
        // One row more: the last commit is in the other header slot.
        for (const auto [flushes, rows]: {std::pair{1, 3}, std::pair{1, 4}, std::pair{2, 3}, std::pair{2, 4}}) {
            INFO(flushes << " flushes, " << rows << " rows");
            Database::set_commit_flushes(flushes);
            fs::remove(file("db"));
            make(open, file("db"), file("left"), rows);
            // Whole, it has all rows, and nothing is told.
            CHECK(damage(file("left"), false) == (flushes == 1 ? LastPoint::Kind::UNFLUSHED : LastPoint::Kind::FLUSHED));
            fs::copy_file(file("left"), file("whole"), fs::copy_options::overwrite_existing);
            {
                auto db = open(file("whole"));
                REQUIRE(db);
                CHECK(db->dropped_point() == "");
                CHECK(count(*db) == std::to_string(rows));
            }
            damage(file("left"));
            // How the point was written decides, not how the store is opened now.
            Database::set_commit_flushes(3 - flushes);
            auto db = open(file("left"));
            if (flushes == 2) {
                REQUIRE_FALSE(db);
                continue;
            }
            REQUIRE(db);
            CHECK(db->dropped_point().find("is not whole") != std::string::npos);
            CHECK(db->session().dropped_point() == db->dropped_point());
            CHECK(count(*db) == std::to_string(rows - 1));
            // Closed with nothing committed the file is a database yet, and it is said again.
            db = open(file("whole"));           // closes the other
            db = open(file("left"));
            if (!db) FAIL(to_string(db.error()));
            CHECK(db->dropped_point().find("may be gone") != std::string::npos);
            CHECK(count(*db) == std::to_string(rows - 1));
            run(*db, "INSERT INTO t VALUES (4)");
            db = open(file("whole"));
            db = open(file("left"));
            REQUIRE(db);
            CHECK(db->dropped_point() == "");
            CHECK(count(*db) == std::to_string(rows));
        }
    }
}

TEST_CASE("sql commit flushes: a store in memory has no commit to leave", "[sql][commit-flushes]")
{
    auto db = Database::open();
    REQUIRE(db);
    CHECK(db->dropped_point() == "");
}
