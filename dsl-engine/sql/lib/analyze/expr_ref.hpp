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

// M4 B2a (docs/sql-binder-writ-design.md, "B2's reading interface"): the binder's
// reading of an expression. ExprRef has ast::Expr's fields as accessors of the same
// names; it borrows (the statement outlives the bind). Until B2c it holds a pointer to
// an ast::Expr, made implicitly of one; in B2c it is a view of an L2 node and args()
// reads the item's fields in ast::Expr's order.

#pragma once

#include <memoria/sql/ast.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace memoria::sql {

class ExprRef {
public:
    ExprRef() = default;
    ExprRef(const ast::Expr& e) noexcept: e_(&e) {}   // implicit: what has not moved passes an ast::Expr
    ExprRef(const ast::ExprP& e) noexcept: e_(e.get()) {}

    explicit operator bool() const noexcept { return e_ != nullptr; }
    // A handle's address is not the expression's identity (a map keyed by &e would key
    // by the handle): id() is.
    void operator&() const = delete("an ExprRef's identity is id(), not its address");
    // Identity: the binder's maps of expressions key by it.
    const void* id() const noexcept { return e_; }
    friend bool operator==(ExprRef a, ExprRef b) noexcept { return a.e_ == b.e_; }

    // An absent operand (a CASE without an operand, an open slice's bound) is a null one.
    class Args {
    public:
        class iterator {
        public:
            using value_type = ExprRef;
            using difference_type = std::ptrdiff_t;
            iterator() = default;
            explicit iterator(const ast::ExprP* p) noexcept: p_(p) {}
            ExprRef operator*() const noexcept { return ExprRef(*p_); }
            iterator& operator++() noexcept
            {
                ++p_;
                return *this;
            }
            iterator operator++(int) noexcept
            {
                auto r = *this;
                ++p_;
                return r;
            }
            friend bool operator==(iterator a, iterator b) noexcept { return a.p_ == b.p_; }

        private:
            const ast::ExprP* p_{};
        };

        explicit Args(const std::vector<ast::ExprP>& v) noexcept: v_(&v) {}
        size_t size() const noexcept { return v_->size(); }
        bool empty() const noexcept { return v_->empty(); }
        ExprRef operator[](size_t i) const noexcept { return ExprRef((*v_)[i]); }
        ExprRef front() const noexcept { return ExprRef(v_->front()); }
        ExprRef back() const noexcept { return ExprRef(v_->back()); }
        iterator begin() const noexcept { return iterator(v_->data()); }
        iterator end() const noexcept { return iterator(v_->data() + v_->size()); }

    private:
        const std::vector<ast::ExprP>* v_;
    };

    ast::EK kind() const noexcept { return e_->kind; }
    ast::Pos pos() const noexcept { return e_->pos; }
    ast::Pos op_pos() const noexcept { return e_->op_pos; }
    ast::Lit lit() const noexcept { return e_->lit; }
    // std::string until the binder's helpers take string_views (before B2c).
    const std::string& text() const noexcept { return e_->text; }
    const std::string& qual() const noexcept { return e_->qual; }
    const std::string& op() const noexcept { return e_->op; }
    Args args() const noexcept { return Args(e_->args); }
    ExprRef else_() const noexcept { return ExprRef(e_->else_); }
    const ast::QueryP& query() const noexcept { return e_->query; }
    const ast::TypeName& type() const noexcept { return e_->type; }
    int param() const noexcept { return e_->param; }
    bool distinct() const noexcept { return e_->distinct; }
    bool star() const noexcept { return e_->star; }
    bool negated() const noexcept { return e_->negated; }
    bool symmetric() const noexcept { return e_->symmetric; }
    bool parens() const noexcept { return e_->parens; }
    bool sql_syntax() const noexcept { return e_->sql_syntax; }
    const std::shared_ptr<ast::WindowDef>& over() const noexcept { return e_->over; }
    ExprRef filter() const noexcept { return ExprRef(e_->filter); }
    const std::shared_ptr<ast::JsonClause>& json() const noexcept { return e_->json; }
    const std::vector<ast::OrderItem>& agg_order() const noexcept { return e_->agg_order; }
    bool within_group() const noexcept { return e_->within_group; }
    const std::vector<std::string>& arg_names() const noexcept { return e_->arg_names; }
    const std::vector<ast::Pos>& arg_name_pos() const noexcept { return e_->arg_name_pos; }
    int variadic() const noexcept { return e_->variadic; }
    const std::shared_ptr<const std::string>& src() const noexcept { return e_->src; }

    // B2a's and B2b's way to what has not moved; gone before B2c.
    const ast::Expr& ast() const noexcept { return *e_; }

private:
    const ast::Expr* e_{};
};

}   // namespace memoria::sql
