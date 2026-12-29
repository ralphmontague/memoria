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

// The places of a database's actions, and of the calls of its modules, on its home thread.

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/sql/statement_types.hpp>

#include <chrono>
#include <functional>
#include <mutex>

namespace memoria::msqld {

// `most` run at once. One that waits for a service or for an actor gives its place to another
// (docs/reeve-services-design.md, "Places for actions"); past `waiting` that do, it keeps it.
class Places {
public:
    Places(int most, int waiting): most_(most), most_waiting_(waiting) {}
    // For one that has not begun: after those that come back.
    void room()
    {
        std::unique_lock lk(mutex_);
        cv_.wait(lk, [&] { return free(); });
    }
    void begin()
    {
        room();
        took();
    }
    // The same for one that may be given up meanwhile: false.
    bool begin(const std::function<bool()>& given_up)
    {
        std::unique_lock lk(mutex_);
        while (!free()) {
            if (given_up()) return false;
            cv_.wait_for(lk, Look);
        }
        took();
        return true;
    }
    void end()
    {
        run_--;
        all_--;
        cv_.notify_all();
    }
    bool leave()
    {
        if (waiting_ >= most_waiting_) return false;
        waiting_++;
        run_--;
        cv_.notify_all();
        return true;
    }
    // A cancelled one goes on without a place: to its end.
    void come_back(const sql::Interrupt& interrupt)
    {
        waiting_--;
        returning_++;
        {
            std::unique_lock lk(mutex_);
            while (run_ >= most_ && !interrupt.requested()) cv_.wait_for(lk, Look);
        }
        returning_--;
        run_++;
        cv_.notify_all();
    }
    void wait_for_all()
    {
        std::unique_lock lk(mutex_);
        cv_.wait(lk, [&] { return all_ == 0; });
    }

private:
    static constexpr std::chrono::milliseconds Look{20};
    bool free() const noexcept { return run_ < most_ && returning_ == 0; }
    void took() noexcept
    {
        run_++;
        all_++;
    }

    const int most_, most_waiting_;
    int run_{}, waiting_{}, returning_{}, all_{};
    fibers::mutex mutex_;
    fibers::condition_variable cv_;
};

}
