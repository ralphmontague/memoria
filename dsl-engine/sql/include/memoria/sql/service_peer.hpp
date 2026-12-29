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

// What is behind a call of a service (docs/reeve-services-design.md, "SV2 in detail"): it takes a
// command and gives the answer, documents of Writ as bytes. msqld's go over HRPC; a program that has
// the database in itself gives its own (Database::set_service_peers).

#include <memoria/core/error.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

class Interrupt;

// Documents and arrays in one another in what goes to a service and comes from it: a rule of HRPC's (docs/hrpc-transport.md).
inline constexpr int MostServiceDepth = 4096;

struct ServiceAddress {
    enum class Kind: uint8_t { tcp, h2c, h2, h3, quic };
    Kind kind{};
    std::string host;   // without an IPv6 address's brackets
    uint16_t port{};
    // The peer proves by a certificate who it is.
    bool secure() const noexcept { return kind >= Kind::h2; }
};

// Where a service is and who calls it: the options of the foreign server and of the user mapping, and what
// those say that a peer over the network needs.
struct ServiceTarget {
    std::string server;
    std::vector<std::pair<std::string, std::string>> options, mapping;
    ServiceAddress address;
    std::chrono::milliseconds timeout{};           // of a call, its connection with it
    std::string ca, certificate;                   // names in the directory of the keys; empty: none
    std::string user;                              // who the service is told that it is; empty: it is not told
};

// Whose call it is, and how long that one waits.
struct ServiceCaller {
    const Interrupt* interrupt{};                  // asked for looks alone: who calls takes it; null: none
    std::chrono::steady_clock::time_point until{std::chrono::steady_clock::time_point::max()};
    std::string action;                            // its `action.id`; empty: no action calls
};

// The messages of an `In<T>`: images, one after another.
class ServiceMessages {
public:
    size_t size() const noexcept { return ends_.size(); }
    size_t bytes() const noexcept { return all_.size(); }
    // 8-aligned, as the length of an image is a multiple of 8.
    std::span<const uint8_t> operator[](size_t i) const noexcept
    {
        const size_t from = i ? ends_[i - 1] : 0;
        return std::span<const uint8_t>(all_).subspan(from, ends_[i] - from);
    }
    void add(std::span<const uint8_t> image)
    {
        all_.insert(all_.end(), image.begin(), image.end());
        ends_.push_back(all_.size());
    }

private:
    std::vector<uint8_t> all_;
    std::vector<size_t> ends_;
};

Unexpected service_unavailable(std::string message);
Unexpected service_failed(std::string message);
Unexpected service_no_answer(std::string message);

// An object that a service gave, a `Ref` (docs/reeve-services-design.md, "SV6 in detail").
using ServiceObjectId = std::array<uint8_t, 32>;

// The session that objects came by, while somebody has one of them: it is not closed for want of calls, and the
// service has them no longer than it. One for all objects of a session.
class ServiceHold {
public:
    virtual ~ServiceHold() = default;
    // One `Ref` that was received less. Nobody waits for that; what the service does not hear, the session's end says.
    virtual void release(const ServiceObjectId& object) noexcept = 0;
    // It gave objects that nobody has read: the session takes no more calls, and ends when nobody has anything of it.
    virtual void lost() noexcept = 0;
};

// Whom a call is for.
struct ServiceTo {
    std::string_view interface;                    // the service's, which the description is of
    std::optional<ServiceObjectId> object;         // none: the service itself
    std::shared_ptr<ServiceHold> by;               // the session of the object, or of one in the command; null: any
    bool gives{};                                  // there may be objects in what it answers
};
struct ServiceReply {
    std::vector<uint8_t> document;
    std::shared_ptr<ServiceHold> by;               // if it `gives`, and its objects end with the session
};

// A call with streams that goes on (docs/reeve-services-design.md, "SV4 in detail"). Its errors are a ServicePeer's.
class ServiceStream {
public:
    using Bytes = std::vector<uint8_t>;
    // Before the end, the service is told that nobody wants the rest; it does not wait for that.
    virtual ~ServiceStream() = default;
    // The next message of the `Out<T>`. None: the service has sent all, and its answer is there. After none, and
    // after an error, it is not called again.
    virtual Expected<std::optional<Bytes>> next(const ServiceCaller& by) = 0;
    // After none for the first message: the service has another description by now, and was asked for nothing.
    virtual bool changed() const { return false; }
    // next() will not wait.
    virtual bool ready() const = 0;
    // The answer, after the end; once.
    virtual Bytes reply() = 0;
    // As ServiceReply's, once a message or the answer is there.
    virtual std::shared_ptr<ServiceHold> by() const { return {}; }
};

// Its errors: those that service_unavailable() makes say that the service has not begun to work,
// service_failed() that it answered with an error and did nothing; after any other error nobody knows. The
// messages may be what the service says, any bytes: they are made UTF-8 and cut to 2000 bytes.
class ServicePeer {
public:
    using Bytes = std::vector<uint8_t>;
    using Digest = std::array<uint8_t, 32>;
    virtual ~ServicePeer() = default;
    // The image that `logos-idl` makes of the interface.
    virtual Expected<Bytes> describe(std::string_view interface, const ServiceCaller& by) = 0;
    // The calling fiber waits, to its end or to `by`'s. `command` is 8-aligned, made by the description of
    // this SHA-256. None: the service has another one by now, and was asked for nothing.
    virtual Expected<std::optional<ServiceReply>> call(const ServiceTo& to, const Digest& digest, std::span<const uint8_t> command,
                                                       const ServiceCaller& by) = 0;
    // A method with streams: `inputs` for its `In<T>`s, `outputs` the number of its `Out<T>`s, one at most. It is
    // back when the request has gone; an error says that it has not. None: as call()'s.
    virtual Expected<std::shared_ptr<ServiceStream>> open(const ServiceTo& to, const Digest& digest, std::span<const uint8_t> command,
                                                          std::vector<ServiceMessages> inputs, size_t outputs, const ServiceCaller& by)
    {
        (void)to, (void)digest, (void)command, (void)inputs, (void)outputs, (void)by;
        return service_unavailable("this program's services have no streams");
    }
};
using ServicePeers = std::function<Expected<std::shared_ptr<ServicePeer>>(const ServiceTarget& to)>;

}
