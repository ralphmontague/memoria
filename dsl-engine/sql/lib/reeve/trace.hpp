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

// What a watched run writes down (docs/reeve-design.md, 11.3, 11.4): its steps, and the frames of
// an error that nobody has caught, with the values of their variables.

#include "value.hpp"

#include <chrono>
#include <string>
#include <vector>

namespace memoria::sql::reeve {

struct Trace {
    struct Step {
        int depth{}, line{};
        const char* kind{};           // call, return, set, sql, service, log, error
        std::string function, name, value;
        int64_t rows{-1}, us{-1};     // -1: none
    };
    struct At {
        std::string function;
        int line{};
        std::string text;             // the line
        std::string vars;             // a JSON object
    };
    static constexpr size_t MostSteps = 10000, MostFrames = 20;

    bool writes_steps{};
    std::vector<Step> steps;
    size_t made{};                    // of them, with those past the limit
    std::vector<At> frames;           // the place of the error first
    size_t more_frames{};
    std::vector<std::string> log;
    int depth{};                      // of the call that SQL's statement stands in

    void step(Step s)
    {
        if (writes_steps && made++ < MostSteps) steps.push_back(std::move(s));
    }
    // An error that somebody caught.
    void caught()
    {
        frames.clear();
        more_frames = 0;
    }
};

inline int64_t microseconds() noexcept
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A value as JSON of about `most` bytes: what is longer is cut, and says so.
std::string brief(const Val& v, size_t most = 400);
std::string json_text(std::string_view s);

}
