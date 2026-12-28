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

// A SWMR store over a block device it owns, of either profile: what the raw
// store is over a RAM buffer, and what the crash gate runs over a CrashDevice
// (docs/swmr-aio-design.md A10).

#pragma once

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/device/block_device.hpp>

namespace memoria {

// OLTP: CowLite with QUEUE reclamation (docs/oltp-store-design.md).
enum class SWMRProfileKind { COW, COW_LITE, OLTP };

SharedPtr<ISWMRStore<CoreApiProfile>> create_device_swmr_store(store::BlockDevicePtr device, SWMRProfileKind kind);

// With `inspect`, read-only (SWMRParams::inspect()): nothing is written.
SharedPtr<ISWMRStore<CoreApiProfile>> open_device_swmr_store(
    store::BlockDevicePtr device, SWMRProfileKind kind, bool inspect = false
);

// With the open's options of `params`: inspect(), rollback_last_consistency_point(),
// resolve_in_doubt() (CL2, docs/msqld-cluster-design.md).
SharedPtr<ISWMRStore<CoreApiProfile>> open_device_swmr_store(
    store::BlockDevicePtr device, SWMRProfileKind kind, const SWMRParams& params
);

// An OLTP store over a device it owns, a part of a shared one
// (docs/shared-device-design.md): as create_oltp_store() and open_oltp_store()
// of a path. Of `params`, a creation takes cache_size(), max_file_size() and
// trim() (its size is the device's), an open these and its own options. It has
// no read contexts, which open a store by its path: reader_hub() is refused.
SharedPtr<IOLTPStore<CoreApiProfile>> create_oltp_store(store::BlockDevicePtr device, const SWMRParams& params);
SharedPtr<IOLTPStore<CoreApiProfile>> open_oltp_store(store::BlockDevicePtr device, const SWMRParams& params);

}
