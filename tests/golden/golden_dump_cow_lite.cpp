// Copyright 2026 Victor Smirnov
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

// One TU per profile, so that the three are compiled in parallel.

#include "golden_dump.hpp"

#include <memoria/containers/entry_log/entry_log_impl.hpp>

namespace memoria::golden {

// The log's list (docs/log-list-design.md) is not a tree and not one of the
// generator's instances.
static void dump_entry_log(ProfileDump& d)
{
    const std::string head = "CowLiteProfile EntryLog";
    d.typehash += std::format("{}\n", head);
    d.typehash += std::format("  container       {}\n", hex(TypeHashV<EntryLog>));
    d.typehash += std::format("  block           {}\n\n", hex(entry_log::BLOCK_TYPE_HASH));
#if MEMORIA_GOLDEN_LAYOUTS
    d.layouts += std::format("{}\n", head);
    LayoutPrinter lp(d.layouts);
    lp.print<entry_log::Block<CowLiteProfile>>("block", 1);
    lp.print<LogTable::Row>("row", 1);
    lp.print<entry_log::Head>("entry head", 1);
    d.layouts += "\n";
#endif
    d.expected.push_back({TypeHashV<EntryLog>, "EntryLog", {entry_log::BLOCK_TYPE_HASH}});
}

ProfileDump dump_cow_lite_profile() {
    ProfileDump d = dump_profile<CowLiteProfile>("CowLiteProfile");
    dump_entry_log(d);
    return d;
}

}
