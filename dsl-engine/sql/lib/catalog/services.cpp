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

#include "services.hpp"

#include "catalog.hpp"

#include <memoria/core/tools/sha256.hpp>

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>

namespace memoria::sql {

namespace {

constexpr std::array<std::string_view, 4> ServerOptions{"interface", "address", "timeout", "ca"};
constexpr std::array<std::string_view, 2> MappingOptions{"certificate", "user"};

constexpr std::array<std::pair<std::string_view, ServiceAddress::Kind>, 5> Schemes{{
    {"tcp", ServiceAddress::Kind::tcp}, {"h2c", ServiceAddress::Kind::h2c}, {"h2", ServiceAddress::Kind::h2},
    {"h3", ServiceAddress::Kind::h3}, {"quic", ServiceAddress::Kind::quic}}};
constexpr std::string_view AddressHint =
    "An address is SCHEME://HOST:PORT, the scheme one of tcp, h2c (without encryption), h2, h3 and quic.";

std::string listed(std::span<const std::string_view> xs)
{
    std::string r;
    for (size_t i = 0; i < xs.size(); i++) r += (i == 0 ? "" : i + 1 == xs.size() ? " and " : ", ") + std::string(xs[i]);
    return r;
}

Unexpected bad_address(std::string_view text, std::string_view why)
{
    return sql_error_detail_hint("HV024", std::format("the address \"{}\" {}", text, why), "", AddressHint);
}

// A file's name in the directory of the keys: a name, no path.
Expected<void> file_name(std::string_view option, std::string_view v)
{
    const bool good = !v.empty() && v.size() <= 200 && v.front() != '.'
                   && std::ranges::all_of(v, [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'; });
    if (good) return {};
    return sql_error_detail_hint("HV024", std::format("\"{}\" cannot be the name of a file with a {}", v, option == "ca" ? "certificate" : "certificate and its key"), "",
                                 std::format("The option {} is a name of letters, digits, \"_\", \"-\" and \".\", without a directory: the files are in the directory of msqld's --service-keys.", option));
}

Expected<void> known(const ServiceOptions& options, std::span<const std::string_view> names, std::string_view of)
{
    for (const auto& [n, v]: options) {
        if (std::ranges::find(names, std::string_view(n)) != names.end()) continue;
        return sql_error_detail_hint("HV00D", std::format("invalid option \"{}\"", n), "",
                                     std::format("{} the option{} {}.", of, names.size() == 1 ? "" : "s", listed(names)));
    }
    return {};
}

const std::string* find(const ServiceOptions& options, std::string_view name) noexcept
{
    auto it = std::ranges::find(options, name, [](const auto& o) { return std::string_view(o.first); });
    return it == options.end() ? nullptr : &it->second;
}

}

const std::string* ForeignServer::option(std::string_view n) const noexcept { return find(options, n); }

std::span<const std::string_view> server_option_names() noexcept { return ServerOptions; }
std::span<const std::string_view> mapping_option_names() noexcept { return MappingOptions; }

Expected<ServiceAddress> service_address(std::string_view text)
{
    const auto sep = text.find("://");
    if (sep == std::string_view::npos) return bad_address(text, "has no scheme");
    const auto* scheme = std::ranges::find(Schemes, text.substr(0, sep), [](const auto& s) { return s.first; });
    if (scheme == Schemes.end()) return bad_address(text, std::format("has an unknown scheme \"{}\"", text.substr(0, sep)));
    ServiceAddress r;
    r.kind = scheme->second;
    std::string_view rest = text.substr(sep + 3);
    std::string_view host, port;
    if (rest.starts_with('[')) {
        const auto close = rest.find(']');
        if (close == std::string_view::npos) return bad_address(text, "has a \"[\" without its \"]\"");
        host = rest.substr(1, close - 1);
        rest.remove_prefix(close + 1);
        if (!rest.starts_with(':')) return bad_address(text, "has no port");
        port = rest.substr(1);
        const bool v6 = host.find(':') != std::string_view::npos
                     && std::ranges::all_of(host, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == ':' || c == '.'; });
        if (!v6) return bad_address(text, "has something else than an IPv6 address in its brackets");
    }
    else {
        const auto colon = rest.find(':');
        host = rest.substr(0, colon);
        if (host.empty()) return bad_address(text, "has no host");
        // A path, a user, a query: nothing of a service's address. Its name's letters are ASCII's.
        for (char c: host) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') continue;
            return bad_address(text, std::format("has a host \"{}\" that is none", host));
        }
        if (colon == std::string_view::npos) return bad_address(text, "has no port");
        port = rest.substr(colon + 1);
    }
    unsigned n = 0;
    const auto [end, err] = std::from_chars(port.data(), port.data() + port.size(), n);
    if (port.empty()) return bad_address(text, "has no port");
    if (err != std::errc{} || end != port.data() + port.size() || n == 0 || n > 65535) {
        return bad_address(text, std::format("has \"{}\" where its port is to be, a number from 1 to 65535", port));
    }
    r.host = std::string(host);
    r.port = uint16_t(n);
    return r;
}

Expected<int64_t> service_timeout_ms(std::string_view text)
{
    constexpr std::string_view hint = "A time is a number and its unit: ms, s, min, h or d, as in '30 s'.";
    constexpr std::array<std::pair<std::string_view, double>, 5> units{{{"ms", 1}, {"s", 1000}, {"min", 60'000}, {"h", 3'600'000}, {"d", 86'400'000}}};
    auto bad = [&](std::string_view why) {
        return sql_error_detail_hint("HV024", std::format("the timeout \"{}\" {}", text, why), "", hint);
    };
    std::string_view t = text;
    auto trim = [&] {
        while (!t.empty() && t.front() == ' ') t.remove_prefix(1);
        while (!t.empty() && t.back() == ' ') t.remove_suffix(1);
    };
    trim();
    double n = 0;
    const auto [end, err] = std::from_chars(t.data(), t.data() + t.size(), n, std::chars_format::fixed);
    if (err != std::errc{} || !std::isfinite(n)) return bad("is no time");
    t.remove_prefix(size_t(end - t.data()));
    trim();
    if (t.empty()) return bad("has no unit");
    const auto* unit = std::ranges::find(units, t, [](const auto& u) { return u.first; });
    if (unit == units.end()) return bad(std::format("has an unknown unit \"{}\"", t));
    const double ms = std::round(n * unit->second);
    if (ms < 1) return bad("is not above zero");
    if (ms > 2147483647) return bad("is longer than 24 days");
    return int64_t(ms);
}

Expected<void> check_server_options(const ServiceOptions& options)
{
    LOGOS_TRY_VOID(known(options, ServerOptions, "A server of the wrapper hrpc has"));
    for (std::string_view n: {"interface", "address"}) {
        if (find(options, n)) continue;
        return sql_error_detail_hint("HV002", std::format("a service needs the option \"{}\"", n), "",
                                     n == "address" ? AddressHint : "The interface's name is as the service's description has it: OPTIONS (interface 'acme.Mailer', ..).");
    }
    for (const auto& [n, v]: options) {
        if (n == "interface") {
            if (!v.empty() && std::ranges::none_of(v, [](char c) { return uint8_t(c) <= ' ' || c == 0x7f; })) continue;
            return sql_error_detail_hint("HV024", std::format("\"{}\" is no name of an interface", v), "", "It has no spaces: 'acme.Mailer'.");
        }
        if (n == "address") {
            LOGOS_TRY(auto a, service_address(v));
            (void)a;
        }
        else if (n == "timeout") {
            LOGOS_TRY(auto ms, service_timeout_ms(v));
            (void)ms;
        }
        else {
            LOGOS_TRY_VOID(file_name(n, v));
        }
    }
    return {};
}

Expected<void> check_mapping_options(const ServiceOptions& options)
{
    LOGOS_TRY_VOID(known(options, MappingOptions, "A user mapping on a server of the wrapper hrpc has"));
    for (const auto& [n, v]: options) {
        if (n != "user") { LOGOS_TRY_VOID(file_name(n, v)); }
        else if (v.empty() || v.size() > 200) return sql_error_detail_hint("HV024", std::format("\"{}\" cannot be the name of a user", v.substr(0, 80)), "", "The option user is the role that the service is to know the caller by.");
    }
    return {};
}

std::string service_options_text(const ServiceOptions& options)
{
    std::string r;
    for (const auto& [n, v]: options) r += std::format("{}:{}{}:{}", n.size(), n, v.size(), v);
    return r;
}

Expected<ServiceOptions> service_options_of_text(std::string_view text)
{
    ServiceOptions r;
    auto next = [&](std::string& out) {
        size_t n = 0;
        const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), n);
        if (err != std::errc{} || end == text.data() + text.size() || *end != ':') return false;
        text.remove_prefix(size_t(end - text.data()) + 1);
        if (n > text.size()) return false;
        out = std::string(text.substr(0, n));
        text.remove_prefix(n);
        return true;
    };
    while (!text.empty()) {
        auto& [n, v] = r.emplace_back();
        if (!next(n) || !next(v)) return make_error(ErrorCode::CORRUPT_DATA, "a foreign server's options cannot be read");
    }
    return r;
}

// ---- the session's reads

std::shared_ptr<const ForeignServer> SessionCatalog::server(std::string_view name) const
{
    const auto& xs = cat().servers;
    auto it = xs.find(name);
    return it == xs.end() ? nullptr : it->second;
}

std::shared_ptr<const ForeignServer> SessionCatalog::server_by_rid(uint64_t rid) const
{
    for (const auto& [n, s]: cat().servers) {
        if (s->oid == rid) return s;
    }
    return nullptr;
}

std::vector<std::shared_ptr<const ForeignServer>> SessionCatalog::servers() const
{
    std::vector<std::shared_ptr<const ForeignServer>> r;
    for (const auto& [n, s]: cat().servers) r.push_back(s);
    std::ranges::sort(r, {}, &ForeignServer::oid);
    return r;
}

std::shared_ptr<const UserMapping> SessionCatalog::user_mapping(uint64_t server, uint64_t role) const
{
    const auto& xs = cat().user_mappings;
    auto it = xs.find({server, role});
    return it == xs.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<const UserMapping>> SessionCatalog::user_mappings(uint64_t server) const
{
    std::vector<std::shared_ptr<const UserMapping>> r;
    for (auto it = cat().user_mappings.lower_bound({server, 0}); it != cat().user_mappings.end() && it->first.first == server; ++it) r.push_back(it->second);
    return r;
}

uint64_t SessionCatalog::wrapper() const noexcept { return cat().wrapper; }

Expected<ServiceDescriptionP> service_description(std::string image, std::string_view interface)
{
    auto r = std::make_shared<ServiceDescription>();
    const std::span bytes(reinterpret_cast<const uint8_t*>(image.data()), image.size());
    LOGOS_TRY(r->read, service::read_description(bytes));
    if (!r->read->interface(interface)) {
        std::string has;
        for (const auto& i: r->read->interfaces) has += (has.empty() ? "" : ", ") + i.name;
        return sql_error_detail_hint("HV000", std::format("the service's description has no interface \"{}\"", interface), std::format("It has {}.", has),
                                     "The interface is the option of the foreign server: ALTER SERVER .. OPTIONS (SET interface '..').");
    }
    r->digest = Sha256::hash(bytes);
    r->image = std::move(image);
    return ServiceDescriptionP(std::move(r));
}

const service::Interface* ForeignServer::interface() const noexcept
{
    const auto* name = option("interface");
    return described && name ? described->read->interface(*name) : nullptr;
}

}
