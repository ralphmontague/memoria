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

// The scalars' operations of analyze/scalar_ops.hpp for the row engine's expressions.

#include "exec.hpp"

#include "../analyze/scalar_ops.hpp"

namespace memoria::sql {

template void set_key(BExpr&);
template std::string key_text(const BExpr&);
template bool same_node(const BExpr&, const BExpr&);
template BExprP remap(const BExprP&, const std::vector<int>&);
template void slots_of(const BExpr&, std::vector<int>&);
template void conjuncts_of(const BExprP&, std::vector<BExprP>&);

namespace binder_impl {

template CollState coll_state(const BExpr&);
template bool derive_coll(BExpr&);
template BExprP and_all(const std::vector<BExprP>&);
template bool immutable_in(const BExprP&, StoreAccess*, int);

}   // namespace binder_impl

bool immutable_expr(const BExprP& e) { return binder_impl::immutable_in(e, nullptr, 0); }
bool steady_expr(const BExprP& e) { return binder_impl::steady_in(e); }
BExprP over_columns(const BExprP& e, const std::vector<BExprP>& is) { return with_columns<BExprP>(e, [&](const BExprP& c) { return is.at(size_t(c->index)); }); }

}   // namespace memoria::sql
