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

#pragma once

#include "analyze.hpp"

#include <functional>
#include <string>
#include <string_view>

namespace memoria::sql {

// S8 (docs/sql-stored-expressions-design.md): the names of a stored expression mean the
// same under any search path.

// Binds an expression where it stands (over its table, over none), for the functions a name
// alone does not tell; its result and its errors are not looked at.
using BindStored = std::function<void (Binder&, ExprRef)>;

// e with the schema of each user object it names bare, the one the session's path finds the
// object in: a function called, a type of a cast, the relation of 'name'::regclass and of
// nextval('name') (made nextval('name'::regclass), as PostgreSQL keeps it). A name that has a
// schema stays, so do a temporary object's and one of nothing there is: with_schemas of its own
// result is that result. S9: a call of a user function has the RID of the one the binder
// chooses there (ExprRef::fn_rid): a rename or an overload made later does not change what is
// called. e itself when nothing changes; its source as written (src) is kept.
ExprH with_schemas(StoreAccess& st, const ExprH& e, const BindStored& bind);

// One over the rows of t (a CHECK, an index's, what is compared with those).
ExprH with_schemas(StoreAccess& st, const ExprH& e, const Table& t);

// The expressions a table, an index, a domain keeps: its own DEFAULTs, generated columns,
// CHECKs, partition key; its keys and predicate; its DEFAULT and CHECKs.
void with_schemas(StoreAccess& st, Table& t);
void with_schemas(StoreAccess& st, const Table& t, Index& ix);
void with_schemas(StoreAccess& st, UserType& u);

// A trigger's WHEN over t's rows NEW and OLD, and a function argument's DEFAULT: the
// expressions, and their texts, as they are when nothing changes. (No expression: the text
// is not one.)
struct StoredText {
    ExprH expr;
    std::string text;
};
StoredText when_with_schemas(StoreAccess& st, const Table& t, std::string_view when);
StoredText default_with_schemas(StoreAccess& st, std::string_view text);
// Such a DEFAULT as it is shown: without the `public` that the search path has.
std::string default_shown(const std::string& text);

}   // namespace memoria::sql
