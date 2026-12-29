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

// A stream of values: what a service's method with an `Out<T>` gives, and a stub in its place
// (docs/reeve-services-design.md, "SV4 in detail").

#include "value.hpp"

#include <memory>
#include <optional>
#include <string>

namespace memoria::sql::reeve {

class Run;

// Where the messages come from. Destroyed before its end, it tells the other side that nobody wants the rest.
class StreamSource {
public:
    virtual ~StreamSource() = default;
    // The next message; none: that was all, and the result is there. Not called again after that or after an error.
    virtual Expected<std::optional<Val>> next(Run& by) = 0;
    virtual Val result() = 0;
    // After an error: nobody knows what the call has done.
    virtual bool unsure() const = 0;
    // After an error: a stub did what the service cannot, and the test is to know.
    virtual bool wrong() const { return false; }
    size_t bytes{};                   // of the messages so far, as they came
    size_t memory{};                  // that they took: a small message can say much (wire.cpp)
    virtual void let_go(Gone&) noexcept {}     // Obj's
};

struct StreamO: Obj {
    enum class At : uint8_t { fresh, read, ended, failed, left } at{At::fresh};
    std::string name;                 // "llm.stream"
    std::unique_ptr<StreamSource> from;      // till the end
    size_t messages{};
    Val result;
    std::optional<Error> error;       // At::failed's
    Run* run{};                       // it ends with this one
    bool acts{};                      // counted in an action's `open`
    int64_t began{};                  // the call, of a watched run

    ~StreamO() override { leave(); }
    void let_go(Gone& to) noexcept override
    {
        to.take(result);
        if (from) from->let_go(to);
    }
    // Nobody reads on; the call is given up, if it goes on.
    void leave();
};

// `stream(messages, result)` of a test.
std::unique_ptr<StreamSource> made_stream(Val messages, Val result);

}
