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

#include <memoria/core/error.hpp>

#include <filesystem>

namespace memoria::store {

// Whether the disk takes a block and has it then (docs/self-healing-design.md, 3): a file beside this one is written as a store writes, flushed, and
// removed. A partition has nothing beside it: nothing is asked. It may wait for the disk.
Expected<void> probe_disk(const std::filesystem::path& beside);

// Whether a store that is opened there reads the disk. Else it may read blocks that the kernel has in its memory after a flush that failed, and that are
// not on the disk.
bool reads_the_disk(const std::filesystem::path& beside);

}
