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

// A bench (session_calls.hpp): a database in memory, and its one statement, whose body is
// what it is given.

#include "internal.hpp"

namespace memoria::sql::session_impl {

namespace {

class EngineBench final: public Bench {
public:
    EngineBench(Database db, Statement st): db_(std::move(db)), run_(std::move(st)) {}
    Expected<void> run(int64_t now, int64_t actor, const Within& within, const std::function<Expected<void>(Ctx&, Storage&)>& fn) override
    {
        StackSuspend suspend;
        Engine& e = DatabaseAccess::engine(db_);
        e.settings["reeve.actor"] = std::to_string(actor);
        const std::function<Expected<void>(Ctx&, Storage&)> body = [&](Ctx& ctx, Storage& st) {
            ctx.now = ctx.stmt_now = now;
            if (within.interrupt) ctx.interrupt = within.interrupt;
            ctx.deadline = within.deadline;
            return fn(ctx, st);
        };
        e.inner = &body;
        run_.reset();
        auto r = run_.step();
        e.inner = nullptr;
        if (!r) return Unexpected(std::move(r.error()));
        return {};
    }

private:
    Database db_;
    Statement run_;
};

}

Expected<std::unique_ptr<Bench>> make_bench(std::string_view setup)
{
    StackSuspend suspend;
    LOGOS_TRY(auto db, DatabaseAccess::memory());
    LOGOS_TRY_VOID(db.exec("set reeve.actor = 0"));
    if (!setup.empty()) {
        LOGOS_TRY_VOID(db.exec(setup));
        // From here on what is run there is of steps.
        DatabaseAccess::engine(db).st->in_step = true;
    }
    LOGOS_TRY(auto run, db.prepare("do '' language reeve"));
    return std::unique_ptr<Bench>(std::make_unique<EngineBench>(std::move(db), std::move(run)));
}

}
