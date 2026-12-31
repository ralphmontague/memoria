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

// The session (docs/sql-architecture-design.md, M1): a statement's handlers by its
// kind, the table execute_statement and run_ddl dispatch through.

#include <memoria/sql/datalog_engine.hpp>
#include "internal.hpp"
#include "../views/keeper.hpp"

#include <meta>
#include <string>

namespace memoria::sql {

// The row engine stands below the engine of Datalog and runs its programs by this (V-a).
namespace {
constexpr ProgramEngine programs{&DatalogEngine::run_program, &DatalogEngine::program_question};
const bool programs_set = (set_program_engine(&programs), set_view_keeping(&circuit_keeping), true);
}


namespace {

// A handler that ends the statement before its start.
template <auto F>
Expected<bool> ends(Prepared& p)
{
    LOGOS_TRY_VOID(F(p));
    return true;
}

// A run that takes no context.
template <auto F>
Expected<void> no_ctx(Prepared& p, Ctx&)
{
    return F(p);
}

constexpr size_t SkCount = std::meta::enumerators_of(^^SK).size();

// `has`: the kinds that have one. Asking the pointers themselves is no constant expression under
// -fsanitize=undefined, where a function's address may be null.
struct Handlers {
    std::array<StmtHandler, SkCount> of{};
    std::array<bool, SkCount> has{};
};

constexpr Handlers make_handlers()
{
    Handlers t;
    auto set = [&](std::initializer_list<SK> kinds, StmtHandler h) {
        for (SK k: kinds) {
            t.of[size_t(k)] = h;
            t.has[size_t(k)] = true;
        }
    };
    // ---- before the statement's start: transaction control, the session's statements
    set({SK::begin}, {.control = ends<control_begin>});
    set({SK::commit, SK::rollback}, {.control = ends<control_commit>});
    set({SK::savepoint}, {.control = [](Prepared& p) -> Expected<bool> {
        LOGOS_TRY_VOID(engine_savepoint(*p.engine, std::string(UtilRef(*p.stmt).name()), false));
        return true;
    }});
    set({SK::rollback_to}, {.control = [](Prepared& p) -> Expected<bool> {
        LOGOS_TRY_VOID(engine_rollback_to(*p.engine, std::string(UtilRef(*p.stmt).name()), false));
        return true;
    }});
    set({SK::release}, {.control = [](Prepared& p) -> Expected<bool> {
        LOGOS_TRY_VOID(engine_release(*p.engine, std::string(UtilRef(*p.stmt).name()), false));
        return true;
    }});
    set({SK::checkpoint}, {.control = ends<control_checkpoint>});
    set({SK::maintenance}, {.control = ends<run_maintenance>});
    set({SK::close_cursor}, {.control = ends<control_close_cursor>});
    set({SK::listen, SK::unlisten, SK::notify}, {.control = ends<control_notify>});
    set({SK::set}, {.control = ends<control_set>});
    set({SK::deallocate}, {.control = ends<control_deallocate>});
    set({SK::prepare}, {.control = ends<prepare_named>});
    set({SK::execute}, {.control = ends<execute_named>});
    // Run by run_ddl too (a function's statement): ended here when the client's.
    set({SK::set_constraints}, {.control = ends<set_constraints>, .run = no_ctx<set_constraints>});
    set({SK::set_transaction}, {.control = ends<control_set_transaction>, .run = run_set_transaction});

    // ---- queries, DML, cursors, COPY
    set({SK::select, SK::explain}, {.run = run_query, .ddl = false});
    set({SK::show}, {.control = [](Prepared& p) -> Expected<bool> {
        LOGOS_TRY_VOID(bind(p));   // the value now
        return false;
    }, .run = run_query, .ddl = false});
    set({SK::wait_for}, {.control = [](Prepared& p) -> Expected<bool> {
        LOGOS_TRY_VOID(wait_for_place(p));      // before the statement has a snapshot
        LOGOS_TRY_VOID(bind(p));
        return false;
    }, .run = run_query, .ddl = false});
    set({SK::declare_cursor}, {.run = declare_cursor, .ddl = false});
    set({SK::fetch}, {.run = no_ctx<fetch_cursor>, .ddl = false});
    set({SK::insert}, {.run = [](Prepared& p, Ctx& ctx) {
        p.described = true;   // the run binds what describe_dml would
        return run_insert(p, ctx);
    }, .ddl = false});
    set({SK::update, SK::delete_, SK::merge}, {.run = [](Prepared& p, Ctx& ctx) {
        p.described = true;
        return run_dml(p, ctx);
    }, .ddl = false});
    set({SK::copy}, {.control = [](Prepared& p) -> Expected<bool> {
        if (CopyRef(*p.stmt).from()) return false;
        LOGOS_TRY_VOID(run_copy_to(p));
        return true;
    }, .run = run_copy_from, .ddl = false});

    // ---- databases (CL5): the statements that write a database's attributes
    // (the cluster's) run as statements, their writes committed at their end;
    // RENAME and SET TABLESPACE are the server's alone.
    set({SK::create_database, SK::drop_database, SK::alter_database}, {.control = [](Prepared& p) -> Expected<bool> {
        const NamedRef s(*p.stmt);   // B5b
        if (p.stmt->kind != SK::alter_database || (s.alter_op() != "rename" && s.alter_op() != "tablespace")) return false;
        LOGOS_TRY_VOID(database_statement(p));
        return true;
    }, .run = no_ctx<database_statement>, .ddl = false});

    // ---- DDL: run by run_ddl
    set({SK::create_role, SK::alter_role, SK::drop_role, SK::grant_role, SK::revoke_role,
         SK::alter_owner, SK::reassign_owned, SK::drop_owned}, {.run = run_role_stmt});
    set({SK::grant_priv, SK::revoke_priv}, {.run = no_ctx<run_grant>});   // G7b
    set({SK::alter_default_privs}, {.run = no_ctx<run_default_privs>});
    set({SK::comment_on}, {.run = no_ctx<run_comment>});
    set({SK::collation}, {.run = run_collation});
    set({SK::text_search}, {.run = no_ctx<run_text_search>});   // FTS3
    set({SK::extension}, {.run = no_ctx<run_extension>});
    set({SK::server}, {.run = no_ctx<run_server>});   // SV1
    set({SK::user_mapping}, {.run = no_ctx<run_user_mapping>});
    set({SK::policy}, {.run = no_ctx<run_policy>});
    set({SK::alter_view_opts}, {.run = no_ctx<alter_view_options>});
    set({SK::lock_table}, {.run = no_ctx<lock_table>});
    set({SK::refresh_matview}, {.run = refresh_matview});
    set({SK::create_function}, {.run = create_function});
    set({SK::drop_function}, {.run = drop_function});
    set({SK::alter_function}, {.run = no_ctx<alter_function>});
    set({SK::create_trigger}, {.run = no_ctx<create_trigger>});
    set({SK::drop_trigger}, {.run = no_ctx<drop_trigger>});
    set({SK::alter_trigger}, {.run = no_ctx<alter_trigger>});
    set({SK::call}, {.run = run_call});
    set({SK::do_block}, {.run = run_do_block});
    set({SK::discard}, {.run = run_discard});
    set({SK::create_table}, {.run = run_create_table});
    set({SK::alter_table}, {.run = run_alter_table});
    set({SK::truncate}, {.run = run_truncate});
    set({SK::drop_table, SK::drop_view, SK::drop_index}, {.run = run_drop_relation});
    set({SK::create_sequence}, {.run = no_ctx<create_sequence>});
    set({SK::alter_sequence}, {.run = no_ctx<alter_sequence>});
    set({SK::drop_sequence}, {.run = run_drop_sequence});
    set({SK::create_type}, {.run = no_ctx<create_type>});
    set({SK::alter_type}, {.run = alter_type});
    set({SK::drop_type}, {.run = drop_types});
    set({SK::create_schema}, {.run = run_create_schema});
    set({SK::drop_schema}, {.run = run_drop_schema});
#ifndef SQL_HANDLER_ERROR   // tests/sql/CMakeLists.txt: a kind left without its handler
    set({SK::rename}, {.run = run_rename});
#endif
    set({SK::create_index}, {.run = run_create_index});
    set({SK::create_view}, {.run = run_create_view});
    return t;
}

constexpr Handlers made = make_handlers();
constexpr const std::array<StmtHandler, SkCount>& handlers = made.of;

// Every kind has a handler: a statement kind added to SK and not to the table
// fails to compile, by its name.
consteval std::string_view missing_handler()
{
    template for (constexpr auto e: std::define_static_array(std::meta::enumerators_of(^^SK))) {
        if (!made.has[size_t([:e:])]) return std::meta::identifier_of(e);
    }
    return {};
}
static_assert(missing_handler().empty(),
              std::string_view(std::define_static_string(std::string("SK::") + std::string(missing_handler())
                                                         + " has no handler in make_handlers() (lib/session/handlers.cpp)")));

}   // namespace

const StmtHandler& stmt_handler(SK kind)
{
    return handlers[size_t(kind)];
}

}   // namespace memoria::sql
