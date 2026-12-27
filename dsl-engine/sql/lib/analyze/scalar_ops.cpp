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

#include "scalar_ops.hpp"

namespace memoria::sql {

template void set_key(SNode&);
template std::string key_text(const SNode&);
template bool same_node(const SNode&, const SNode&);
template SExpr with_columns(const SExpr&, const std::function<SExpr (const SExpr&)>&);
template SExpr remap(const SExpr&, const std::vector<int>&);
template void slots_of(const SNode&, std::vector<int>&);
template void conjuncts_of(const SExpr&, std::vector<SExpr>&);

namespace binder_impl {

template CollState coll_state(const SNode&);
template bool derive_coll(SNode&);
template SExpr and_all(const std::vector<SExpr>&);
template bool immutable_in(const SExpr&, StoreAccess*, int);
template bool steady_in(const SExpr&);

}   // namespace binder_impl

}   // namespace memoria::sql
