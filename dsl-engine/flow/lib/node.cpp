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

#include "operators.hpp"

#include "../ir/flow_ir.hpp"

#include <logos/writ/clone.hpp>
#include <logos/writ/image_check.hpp>

namespace memoria::flow {

namespace {

// More columns than any rule or view has; a description beyond it is damaged.
constexpr size_t MAX_COLUMNS = 1 << 16;

Expected<logos::idl::Seq<int64_t>> seq_of(lw::WritCtr& doc, const auto& from, auto&& fn)
{
    LOGOS_TRY(auto s, logos::idl::Seq<int64_t>::make(doc, from.size()));
    for (const auto& x: from) {
        LOGOS_TRY_VOID(fn(s, x));
    }
    return s;
}

Expected<logos::idl::Seq<int64_t>> seq_of(lw::WritCtr& doc, const auto& from)
{
    return seq_of(doc, from, [](auto& s, const auto& x) { return s.push_back(int64_t(x)); });
}

Expected<lw::WritCtr> image_of(lw::WritCtr& doc, const auto& node)
{
    doc.set_root(node.idl_map_.to_anyval());
    LOGOS_TRY(auto copy, lw::compactify(doc));
    return copy;
}

Unexpected refuse(std::string_view node, std::string_view what)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "a node's description: {}: {}", node, what);
}

bool columns_ok(size_t n) noexcept { return n <= MAX_COLUMNS; }

// Positions of a sequence, each under `end`.
std::optional<std::vector<uint32_t>> positions(const logos::idl::Seq<int64_t>& from, size_t end)
{
    std::vector<uint32_t> r;
    for (size_t i = 0; i < from.size(); i++) {
        const int64_t x = from[i];
        if (x < 0 || size_t(x) >= end) {
            return std::nullopt;
        }
        r.push_back(uint32_t(x));
    }
    return r;
}

Expected<std::unique_ptr<Node>> select_of(const ir::Select& d)
{
    const size_t columns = d.columns();
    if (!columns_ok(columns)) {
        return refuse("Select", "too many columns");
    }
    std::vector<Word> consts;
    if (auto c = d.consts()) {
        for (size_t i = 0; i < c->size(); i++) {
            consts.push_back(Word((*c)[i]));
        }
    }
    std::vector<SelectOp> code;
    size_t regs = columns + consts.size();
    if (auto c = d.code()) {
        if (c->size() % 3 != 0) {
            return refuse("Select", "its code is not three numbers an operation");
        }
        for (size_t i = 0; i < c->size(); i += 3, regs++) {
            const int64_t op = (*c)[i], a = (*c)[i + 1], b = (*c)[i + 2];
            if (op < int64_t(Op::eq) || op > int64_t(Op::itof)) {
                return refuse("Select", std::format("there is no operation {}", op));
            }
            if (a < 0 || b < 0 || size_t(a) >= regs || size_t(b) >= regs) {
                return refuse("Select", std::format("operation {} reads a register that comes after it", i / 3));
            }
            code.push_back(SelectOp{Op(op), uint32_t(a), uint32_t(b)});
        }
    }
    const auto keep = d.keep();
    if (keep && *keep >= regs) {
        return refuse("Select", "its condition is no register");
    }
    auto out = positions(d.out(), regs);
    if (!out) {
        return refuse("Select", "a column it puts out is no register");
    }
    return make_select(columns, std::move(consts), std::move(code), keep, std::move(*out));
}

}

Expected<lw::WritCtr> describe_sort(size_t columns)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    LOGOS_TRY(auto d, ir::Sort::make(doc));
    LOGOS_TRY_VOID(d.set_columns(uint32_t(columns)));
    return image_of(doc, d);
}

Expected<lw::WritCtr> describe_merge(size_t columns)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    LOGOS_TRY(auto d, ir::Merge::make(doc));
    LOGOS_TRY_VOID(d.set_columns(uint32_t(columns)));
    return image_of(doc, d);
}

Expected<lw::WritCtr> describe_distinct(size_t columns)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    LOGOS_TRY(auto d, ir::Distinct::make(doc));
    LOGOS_TRY_VOID(d.set_columns(uint32_t(columns)));
    return image_of(doc, d);
}

Expected<lw::WritCtr> describe_extreme(size_t columns, size_t key, bool last)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    LOGOS_TRY(auto d, ir::Extreme::make(doc));
    LOGOS_TRY_VOID(d.set_columns(uint32_t(columns)));
    LOGOS_TRY_VOID(d.set_key(uint32_t(key)));
    LOGOS_TRY_VOID(d.set_last(last));
    return image_of(doc, d);
}

Expected<lw::WritCtr> describe_join(size_t left, size_t right, size_t key, std::span<const uint32_t> out)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    LOGOS_TRY(auto d, ir::Join::make(doc));
    LOGOS_TRY_VOID(d.set_left(uint32_t(left)));
    LOGOS_TRY_VOID(d.set_right(uint32_t(right)));
    LOGOS_TRY_VOID(d.set_key(uint32_t(key)));
    LOGOS_TRY(auto o, seq_of(doc, out));
    LOGOS_TRY_VOID(d.set_out(o));
    return image_of(doc, d);
}

Expected<lw::WritCtr> describe_select(size_t columns, std::span<const Word> consts, std::span<const SelectOp> code,
                                      std::optional<uint32_t> keep, std::span<const uint32_t> out)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make());
    LOGOS_TRY(auto d, ir::Select::make(doc));
    LOGOS_TRY_VOID(d.set_columns(uint32_t(columns)));
    if (!consts.empty()) {
        LOGOS_TRY(auto s, seq_of(doc, consts));
        LOGOS_TRY_VOID(d.set_consts(s));
    }
    if (!code.empty()) {
        LOGOS_TRY(auto s, seq_of(doc, code, [](auto& to, const SelectOp& op) -> logos::expected<void> {
            LOGOS_TRY_VOID(to.push_back(int64_t(op.op)));
            LOGOS_TRY_VOID(to.push_back(int64_t(op.a)));
            return to.push_back(int64_t(op.b));
        }));
        LOGOS_TRY_VOID(d.set_code(s));
    }
    if (keep) {
        LOGOS_TRY_VOID(d.set_keep(*keep));
    }
    LOGOS_TRY(auto o, seq_of(doc, out));
    LOGOS_TRY_VOID(d.set_out(o));
    return image_of(doc, d);
}

Expected<std::unique_ptr<Node>> make_node(std::span<const uint8_t> description)
{
    if (auto fault = lw::check_image(description)) {
        return make_error(ErrorCode::CORRUPT_DATA, "a node's description: {}: {}", fault->path, fault->what);
    }
    LOGOS_TRY(auto doc, lw::WritCtr::from_bytes(description.data(), description.size()));
    const auto root = doc.root_object();
    if (auto d = ir::Sort::view(root)) {
        return columns_ok(d->columns()) ? Expected<std::unique_ptr<Node>>(make_sort(d->columns()))
                                        : refuse("Sort", "too many columns");
    }
    if (auto d = ir::Merge::view(root)) {
        return columns_ok(d->columns()) ? Expected<std::unique_ptr<Node>>(make_merge(d->columns()))
                                        : refuse("Merge", "too many columns");
    }
    if (auto d = ir::Distinct::view(root)) {
        return columns_ok(d->columns()) ? Expected<std::unique_ptr<Node>>(make_distinct(d->columns()))
                                        : refuse("Distinct", "too many columns");
    }
    if (auto d = ir::Extreme::view(root)) {
        if (!columns_ok(d->columns())) {
            return refuse("Extreme", "too many columns");
        }
        if (d->key() > d->columns()) {
            return refuse("Extreme", "a group of more columns than the rows have");
        }
        return make_extreme(d->columns(), d->key(), d->last());
    }
    if (auto d = ir::Join::view(root)) {
        const size_t left = d->left(), right = d->right(), key = d->key();
        if (!columns_ok(left) || !columns_ok(right)) {
            return refuse("Join", "too many columns");
        }
        if (key > left || key > right) {
            return refuse("Join", "a key of more columns than a side has");
        }
        auto out = positions(d->out(), left + right);
        if (!out) {
            return refuse("Join", "a column it puts out is of neither side");
        }
        return make_join(left, right, key, std::move(*out));
    }
    if (auto d = ir::Select::view(root)) {
        return select_of(*d);
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "a node's description: its root is no node of ir/flow.logos");
}

// ---- Node

Expected<void> Node::push(size_t port, BatchView in)
{
    if (port >= in_.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the node has {} ports: there is no port {}", in_.size(), port);
    }
    if (done_[port]) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "port {} is finished: a batch for it comes after a reset", port);
    }
    if (in.columns() != columns_in(port)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "port {} takes {} columns, not {}", port, columns_in(port), in.columns());
    }
    if (in.rows()) {
        in_[port].push_back(in);
    }
    return {};
}

Expected<void> Node::finish(size_t port)
{
    if (port >= in_.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the node has {} ports: there is no port {}", in_.size(), port);
    }
    done_[port] = 1;
    return {};
}

Expected<bool> Node::pull(Frame out)
{
    for (size_t p = 0; p < done_.size(); p++) {
        if (!done_[p]) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a pull before port {} is finished", p);
        }
    }
    if (out.columns() != columns_out() || out.capacity() == 0) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a frame of {} columns and room for {} rows: the node puts out {} columns",
                          out.columns(), out.capacity(), columns_out());
    }
    out.set_rows(0);
    return fill(out);
}

void Node::reset() noexcept
{
    for (auto& p: in_) {
        p.clear();
    }
    std::fill(done_.begin(), done_.end(), uint8_t{0});
    restart();
}

}
