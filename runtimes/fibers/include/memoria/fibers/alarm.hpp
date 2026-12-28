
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
#pragma once

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <functional>
#include <mutex>

namespace memoria::fibers {

// `fn` is called `after` from now, in a fiber of its own, unless the alarm has gone before: what gives a
// limit to an operation that has none, by ending what it waits for. Without a time (0) it never rings.
// The destructor waits for an `fn` that runs, so what `fn` uses has to outlive the alarm.
class Alarm {
public:
    Alarm(std::chrono::milliseconds after, std::function<void()> fn)
    {
        if (after.count() <= 0) {
            return;
        }
        fiber_ = fiber(attributes{"alarm"}, [this, after, fn = std::move(fn)] {
            {
                std::unique_lock<mutex> lock(mutex_);
                if (gone_cv_.wait_for(lock, after, [&] { return gone_; })) {
                    return;
                }
                rung_ = true;
            }
            fn();
        });
    }

    ~Alarm()
    {
        if (!fiber_.joinable()) {
            return;
        }
        {
            std::unique_lock<mutex> lock(mutex_);
            gone_ = true;
            gone_cv_.notify_all();
        }
        (void)fiber_.join();
    }

    Alarm(const Alarm&) = delete;
    Alarm& operator=(const Alarm&) = delete;

    bool rung() const noexcept { return rung_; }

private:
    mutex mutex_;
    condition_variable gone_cv_;
    bool gone_{false};
    bool rung_{false};
    fiber fiber_;
};

}
