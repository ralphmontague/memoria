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

// SV1 (docs/reeve-services-design.md, 2): services in the catalog, PostgreSQL's
// foreign servers of the wrapper hrpc and the user mappings on them; what their
// options say.

#pragma once

#include "interface.hpp"

#include <memoria/core/error.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

using ServiceOptions = std::vector<std::pair<std::string, std::string>>;   // in the order given

// SV2: what the service said of its interface: the bytes, as they came, and what they say.
struct ServiceDescription {
    std::string image;
    std::array<uint8_t, 32> digest{};     // SHA-256 of them
    service::DescriptionP read;
};
using ServiceDescriptionP = std::shared_ptr<const ServiceDescription>;
// HV000: it is no description, or not of this interface.
Expected<ServiceDescriptionP> service_description(std::string image, std::string_view interface);

struct ForeignServer {
    std::string name;
    std::optional<std::string> type;      // CREATE SERVER's TYPE and VERSION: for people
    std::optional<std::string> version;
    ServiceOptions options;
    uint64_t oid{};   // the object's RID
    ServiceDescriptionP described;        // null: not asked for yet

    // The interface that calls go to; null: it is not known.
    const service::Interface* interface() const noexcept;
    const std::string* option(std::string_view name) const noexcept;
};

struct UserMapping {
    uint64_t server{};   // its RID
    uint64_t role{};     // the role's RID (0 the bootstrap superuser); AclPublic: everyone's
    ServiceOptions options;
    uint64_t oid{};
};

// The one wrapper there is.
inline constexpr std::string_view HrpcWrapper = "hrpc";
inline constexpr uint32_t HrpcWrapperOid = 13619;   // its PostgreSQL OID, among the system's

struct ServiceAddress {
    enum class Kind: uint8_t { tcp, h2c, h2, h3, quic };
    Kind kind{};
    std::string host;   // without an IPv6 address's brackets
    uint16_t port{};
    // The peer proves by a certificate who it is.
    bool secure() const noexcept { return kind >= Kind::h2; }
};

// The options' values (HV024 when not one).
Expected<ServiceAddress> service_address(std::string_view text);
Expected<int64_t> service_timeout_ms(std::string_view text);
inline constexpr int64_t ServiceTimeoutMs = 60'000;   // without the option

// The names a server's and a mapping's options may have, those a server must have.
std::span<const std::string_view> server_option_names() noexcept;
std::span<const std::string_view> mapping_option_names() noexcept;

// The options checked, as CREATE and ALTER leave them: their names (HV00D), their
// values (HV024), those that must be there (HV002).
Expected<void> check_server_options(const ServiceOptions& options);
Expected<void> check_mapping_options(const ServiceOptions& options);

// Options as an object's document has them.
std::string service_options_text(const ServiceOptions& options);
Expected<ServiceOptions> service_options_of_text(std::string_view text);

}
