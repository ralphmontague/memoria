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

// SV2 (docs/reeve-services-design.md, 3): what a service says of itself, the document that
// `logos-idl` makes (Logos's ADR 0064), read into the types of its commands and answers.

#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace memoria::sql::service {

// A type as it is on the wire.
struct Type {
    enum Kind : uint8_t {
        unit, boolean, integer, real, text, bytes,
        any,                              // a document of any form
        ref,                              // an object of the service's: 32 bytes
        option, result, seq, dict,        // args: one; the value and the error; the element; the value
        schema, sum                       // of: its number in the description
    };
    Kind kind{};
    uint8_t bits{};                       // integer, real
    bool sign{};                          // integer
    int of{-1};
    std::vector<Type> args;
    std::string name;                     // ref: the interface's
};

enum class Presence : uint8_t { required, optional, by_default, dynamic, retired };
struct Field {
    std::string name;
    uint8_t key{};
    Presence presence{};
    Type type;
    std::variant<std::monostate, bool, int64_t, double, std::string> value;   // by_default's
    bool needed() const noexcept { return presence == Presence::required && type.kind != Type::option && type.kind != Type::any; }
};
struct Schema {
    std::string name;
    uint64_t code{};
    std::vector<Field> fields;            // those retired are left out
    const Field* field(std::string_view name) const noexcept;
};
struct Variant {
    std::string name;
    int schema{-1};
    uint64_t code{};
};
struct Sum {
    std::string name;
    std::vector<Variant> variants;
    std::unordered_map<uint64_t, int> by_code;      // the variants
};
struct Channel {
    std::string name;
    Type type;
};
struct Method {
    std::string name;
    Schema command;                       // its fields are the method's arguments
    std::vector<Channel> inputs, outputs;
    Type result;
    bool gives{};                         // there may be a `Ref` in its result or in what it sends
};
struct Interface {
    std::string name;
    std::vector<Method> methods;
    const Method* method(std::string_view name) const noexcept;
};
struct Description {
    std::vector<Interface> interfaces;
    std::vector<Schema> schemas;
    std::vector<Sum> sums;
    std::unordered_map<uint64_t, int> by_code;      // the schemas
    const Interface* interface(std::string_view name) const noexcept;
    // A type for people: "int", "[Item]", "text?".
    std::string shown(const Type& t) const;
};
using DescriptionP = std::shared_ptr<const Description>;

// `at` for `t` and each type within it, in the order they are written, through every schema that is not
// in `seen`, one for each of the description's. A chain of schemas is as long as the service likes, so
// what is still to be looked at is in the heap.
template <class Fn>
void each_type(const Description& d, const Type& t, std::vector<bool>& seen, Fn&& at)
{
    struct Next { const Type* type; int schema; };
    std::vector<Next> left{{&t, -1}};
    while (!left.empty()) {
        const Next n = left.back();
        left.pop_back();
        if (!n.type) {
            if (seen[size_t(n.schema)]) continue;
            seen[size_t(n.schema)] = true;
            const auto& fields = d.schemas[size_t(n.schema)].fields;
            for (size_t i = fields.size(); i-- > 0;) left.push_back({&fields[i].type, -1});
            continue;
        }
        at(*n.type);
        for (size_t i = n.type->args.size(); i-- > 0;) left.push_back({&n.type->args[i], -1});
        if (n.type->kind == Type::schema) left.push_back({nullptr, n.type->of});
        if (n.type->kind == Type::sum) {
            const auto& variants = d.sums[size_t(n.type->of)].variants;
            for (size_t i = variants.size(); i-- > 0;) left.push_back({nullptr, variants[i].schema});
        }
    }
}

inline constexpr size_t MostDescription = 1 << 20;   // bytes
inline constexpr size_t MostName = 1000;             // of anything in it, a type too

// The image checked, then read: HV000 with what is wrong in it.
Expected<DescriptionP> read_description(std::span<const uint8_t> image);

// SV5: of what a module has open. Its image; `by_code`s are for who reads, and are not asked for.
Expected<std::vector<uint8_t>> write_description(const Description& d);
// The code of a command, `package::Trait::method`, as Logos makes it.
uint64_t command_code(std::string_view path) noexcept;
// That of a schema which has none of its own, `package::Name`: in a category that nobody else has.
uint64_t schema_code(std::string_view path) noexcept;

}
