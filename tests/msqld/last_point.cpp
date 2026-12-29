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
// The last consistency point of an OLTP store in a file that no process has
// open, for the tests of msqld (flushes_test.py):
//   memoria_last_point FILE[:PART] [damage|header]
// prints `NUMBER KIND BLOCKS`; `damage` changes a byte in each of the blocks,
// `header` one of the point's header. PART: a store of a SharedDevice.

#include "../unit/last_point.hpp"

#include <memoria/store/device/shared_device.hpp>

#include <cstdio>
#include <cstring>
#include <string>

using namespace memoria;

int main(int argc, char** argv)
{
    if (argc < 2) return 2;
    try {
        std::string file = argv[1];
        std::string part;
        if (const size_t at = file.rfind(':'); at != file.npos) {
            part = file.substr(at + 1);
            file.resize(at);
        }
        store::BlockDevicePtr device = value_or_throw(store::FileDevice::open(file, {}));
        std::shared_ptr<store::SharedDevice> all;
        if (!part.empty()) {
            all = value_or_throw(store::SharedDevice::open(std::move(device)));
            if (std::stoull(part) >= all->parts()) {
                std::fprintf(stderr, "%s has %llu parts\n", file.c_str(), static_cast<unsigned long long>(all->parts()));
                return 1;
            }
            device = all->part(std::stoull(part));
        }
        tests::LastPoint point(*device);
        static constexpr const char* KINDS[] = {"none", "flushed", "unflushed"};
        std::printf("%llu %s %zu\n", static_cast<unsigned long long>(point.number), KINDS[size_t(point.kind)], point.size());
        if (argc > 2 && !std::strcmp(argv[2], "damage")) {
            point.damage_all();
        }
        else if (argc > 2 && !std::strcmp(argv[2], "header")) {
            point.damage_header();
        }
    }
    catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
