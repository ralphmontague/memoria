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

#include <cstddef>
#include <stdexcept>
#include <string>

namespace memoria::test {

// Servers that answer each other for ever fill the memory of the machine long before a test's time is over. Asked for each message that is sent, so
// it holds for all loops that a test has.
class MessageLimit {
    size_t most_, sent_{};

public:
    explicit MessageLimit(size_t most): most_(most) {}
    void sent()
    {
        if (++sent_ > most_) throw std::runtime_error("more than " + std::to_string(most_) + " messages: the servers answer each other for ever");
    }
    size_t count() const noexcept { return sent_; }
};

}
