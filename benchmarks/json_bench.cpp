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

// What JSON costs (docs/heap-stack-design.md, HS3 and HS4): instructions of a parse, of a jsonb in and out, of its hash and of
// what is done with one, for documents of a few forms.
//
//   json_bench

#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/text_pool.hpp>

#include "../dsl-engine/sql/lib/exec/gin.hpp"
#include "../dsl-engine/sql/lib/exec/json_ops.hpp"

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

int counter = -1;

template <typename F>
double instructions(int times, F&& f)
{
    f();
    ioctl(counter, PERF_EVENT_IOC_RESET, 0);
    ioctl(counter, PERF_EVENT_IOC_ENABLE, 0);
    for (int i = 0; i < times; ++i) f();
    ioctl(counter, PERF_EVENT_IOC_DISABLE, 0);
    long long n = 0;
    if (read(counter, &n, sizeof n) != sizeof n) return -1;
    return double(n) / times;
}

template <typename T>
T must(Expected<T>&& r)
{
    if (!r) {
        std::printf("%s\n", to_string(r.error()).c_str());
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

struct Counts: JsonEvents {
    size_t n{};
    Expected<void> object_start() override { n++; return {}; }
    Expected<void> array_start() override { n++; return {}; }
    Expected<void> key(std::string_view k) override { n += k.size(); return {}; }
    Expected<void> scalar(JsonScalar, std::string_view s) override { n += s.size(); return {}; }
};

}

int main()
{
    perf_event_attr attr{};
    attr.type = PERF_TYPE_HARDWARE;
    attr.size = sizeof attr;
    attr.config = PERF_COUNT_HW_INSTRUCTIONS;
    attr.disabled = 1;
    attr.exclude_kernel = 1;
    counter = int(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
    if (counter < 0) {
        std::puts("no instruction counter here");
        return 1;
    }

    std::string rows = "[", small = R"({"a": 1, "b": "text", "c": [1, 2, 3], "d": {"e": null, "f": true}})";
    for (int i = 0; i < 1000; i++) rows += std::format(R"({}{{"id": {}, "name": "name {}", "tags": ["x", "y"], "at": {{"lat": 1.5, "lon": -{}}}}})", i ? ", " : "", i, i, i);
    rows += "]";
    const std::pair<const char*, std::string> all[] = {
        {"a number", "12345"}, {"a small document", small}, {"1000 rows", rows},
        {"1000 arrays in one another", std::string(1000, '[') + std::string(1000, ']')},
    };
    std::printf("%-28s %10s %12s %12s %12s %12s %12s\n", "", "bytes", "the syntax", "events", "jsonb in", "jsonb out", "jsonb hash");
    for (const auto& [name, text]: all) {
        const int times = text.size() > 5000 ? 20 : text.size() > 500 ? 200 : 5000;
        const auto image = must(jsonb_in(text));
        size_t sink = 0;
        std::printf("%-28s %10zu %12.0f %12.0f %12.0f %12.0f %12.0f\n", name, text.size(),
                    instructions(times, [&] { must(json_parse(text, nullptr, false)); }),
                    instructions(times, [&] { Counts c; must(json_parse(text, &c, true)); sink += c.n; }),
                    instructions(times, [&] { sink += must(jsonb_in(text)).size(); }),
                    instructions(times, [&] { sink += must(jsonb_out(image)).size(); }),
                    instructions(times, [&] { sink += jsonb_hash(image); }));
        if (!sink) std::puts("!");
    }

    std::printf("\n%-28s %12s %12s %12s %12s %12s %12s %12s\n", "", "@>", "pretty", "strip_nulls", "$.**", "gin", "gin paths", "a key's size");
    for (const auto& [name, text]: all) {
        const int times = text.size() > 5000 ? 5 : text.size() > 500 ? 50 : 5000;
        const auto image = must(jsonb_in(text));
        const Value v = Value::of_text(TypeId::jsonb, image);
        std::string key;
        dense::key_append(v, key);
        size_t sink = 0;
        const auto call = [&](JsonFn fn, std::vector<Value> args, TypeId to) {
            return instructions(times, [&] {
                TextPool pool;
                sink += must(json_call(fn, args, SqlType{to}, pool)).s.size() + 1;
            });
        };
        const auto path = must(jsonpath_in("$.**"));
        const auto entries = [&](GinOpclass c) { return instructions(times, [&] { sink += must(gin_entries(c, v)).size(); }); };
        std::printf("%-28s %12.0f %12.0f %12.0f %12.0f %12.0f %12.0f %12.0f\n", name, call(JsonFn::contains, {v, v}, TypeId::boolean),
                    call(JsonFn::pretty, {v}, TypeId::text), call(JsonFn::strip_nulls, {v}, TypeId::jsonb),
                    call(JsonFn::path_query_array, {v, Value::of_text(TypeId::jsonpath, path)}, TypeId::jsonb),
                    entries(GinOpclass::jsonb_ops), entries(GinOpclass::jsonb_path_ops),
                    instructions(times, [&] { sink += dense::key_column_size(key, 0); }));
        if (!sink) std::puts("!");
    }
    return 0;
}
