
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
#include <memoria/hrpc/interface.hpp>

#include "idl/describe_client.hpp"

#include <memoria/core/tools/sha256.hpp>

#include <algorithm>

namespace memoria::hrpc {

namespace {

using detail::writ_must;
namespace idl = logos::idl;

InterfaceImage bytes_of(const Doc& packed)
{
    return InterfaceImage(packed.blob_data(), packed.blob_data() + packed.blob_size());
}

// An image to be added to: in chunks that never move, as records of it are held meanwhile (from_bytes()'s own
// way is one chunk, which moves when it grows).
Expected<Doc> grown(std::span<const uint8_t> image, const char* what)
{
    if (image.size() >= 8 && image.size() % 8 == 0) {
        if (auto doc = Doc::from_bytes(image.data(), image.size(), logos::writ::ArenaMode::MultiChunk)) {
            return std::move(*doc);
        }
    }
    return make_error(ErrorCode::PARSE_ERROR, "HRPC: {} is no document", what);
}

template <typename Command>
InterfaceImage command_for(std::string_view interface)
{
    auto doc = writ_must(Doc::make(), "make document");
    auto command = writ_must(Command::make(doc), "make command");
    writ_must(command.set_name(interface), "set name");
    doc.set_root(command.idl_map_.to_anyval());
    return bytes_of(writ_must(logos::writ::compactify(doc), "compactify"));
}

template <typename T>
Expected<InterfaceImage> reply_with(const T& value)
{
    auto doc = writ_must(Doc::make(), "make document");
    doc.set_root(writ_must(idl::Wire<T>::make(doc.holder(), value), "make reply"));
    return bytes_of(writ_must(logos::writ::compactify(doc), "compactify"));
}

Expected<InterfaceImage> describe_all(const std::vector<ServedInterface>& all, std::span<const uint8_t> command)
{
    using Bytes = std::span<const uint8_t>;
    LOGOS_TRY(const auto asked, describe_question(command));
    if (asked.of == DescribeQuestion::Of::interfaces) {
        std::vector<std::string> names;
        for (const auto& i: all) {
            names.push_back(i.name);
        }
        return interfaces_are(names);
    }
    const auto it = std::ranges::find(all, asked.name, &ServedInterface::name);
    if (it == all.end()) {
        return described_as(std::nullopt);
    }
    if (asked.of == DescribeQuestion::Of::description) {
        return described_as(Bytes(it->description));
    }
    const auto digest = Sha256::hash(Bytes(it->description));
    return described_as(Bytes(digest));
}

}

Expected<DescribeQuestion> describe_question(std::span<const uint8_t> command)
{
    using Of = DescribeQuestion::Of;
    auto doc = idl::document_of(command);
    if (!doc) {
        return make_error(ErrorCode::PARSE_ERROR, "a command is no document");
    }
    const auto root = doc->root_object();
    if (const auto c = idl::Describe__describe::view(root)) {
        return DescribeQuestion{Of::description, std::string(c->name())};
    }
    if (const auto c = idl::Describe__digest::view(root)) {
        return DescribeQuestion{Of::digest, std::string(c->name())};
    }
    if (idl::Describe__interfaces::view(root)) {
        return DescribeQuestion{Of::interfaces, {}};
    }
    return make_error(ErrorCode::UNSUPPORTED, "{} has no such method", DESCRIBE_INTERFACE);
}

Expected<InterfaceImage> described_as(const std::optional<std::span<const uint8_t>>& bytes)
{
    return reply_with(bytes);
}

Expected<InterfaceImage> interfaces_are(std::span<const std::string> all)
{
    auto reply = writ_must(Doc::make(), "make document");
    auto names = writ_must(idl::Seq<std::string_view>::make(reply), "make names");
    for (const auto& n: all) {
        writ_must(names.push_back(n), "put a name");
    }
    reply.set_root(names.array().to_anyval());
    return bytes_of(writ_must(logos::writ::compactify(reply), "compactify"));
}

InterfaceImage release_command(uint64_t count)
{
    auto doc = writ_must(Doc::make(256), "make document");
    auto map = writ_must(doc.make_root_tiny_map(1), "make a command");
    map.set_schema_type_code(idl::release_code);
    if (count != 1) {
        writ_must(map.put(0, writ_must(idl::Wire<uint64_t>::make(doc.holder(), count), "make a count")), "put a count");
    }
    return bytes_of(writ_must(logos::writ::compactify(doc), "compactify"));
}

std::optional<uint64_t> released(std::span<const uint8_t> command)
{
    const auto doc = idl::document_of(command);
    if (!doc) {
        return std::nullopt;
    }
    const auto map = doc->root_object().as_tiny_map();
    if (map.is_null() || map.schema_type_code() != idl::release_code) {
        return std::nullopt;
    }
    return logos::writ::Object(map.get(0), nullptr).as_u64().value_or(1);
}

EndpointID endpoint_id_of_name(std::string_view name) noexcept
{
    constexpr std::array<uint64_t, 4> SEEDS{0xcbf29ce484222325ull, 0x9e3779b97f4a7c15ull, 0x6c62272e07bb0142ull, 0x517cc1b727220a95ull};
    EndpointID id;
    for (size_t s = 0; s < SEEDS.size(); s++) {
        uint64_t h = SEEDS[s];
        for (const char c: name) {
            h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;
        }
        id.atoms()[s] = h;
    }
    return id;
}

CallerInfo CallerInfo::of(const Request& rq)
{
    CallerInfo r;
    const auto data = rq.metadata();
    if (!data || !data->is_tiny_map()) {
        return r;
    }
    const Record map(data->as_tiny_map());
    if (const auto v = map.get(ACTION)) {
        if (const auto s = v->as_str()) r.action = std::string(*s);
    }
    if (const auto v = map.get(TIMEOUT_MS)) {
        if (const auto ms = v->as_i64(); ms && *ms >= 0) r.left = std::chrono::milliseconds(*ms);
    }
    if (const auto v = map.get(USER)) {
        if (const auto s = v->as_str()) r.user = std::string(*s);
    }
    if (const auto v = map.get(DIGEST); v && v->tagged().is_ref() && logos::writ::kind_code(v->tagged()) == logos::writ::tc::ARRAY_U8) {
        const auto bytes = idl::Wire<std::span<const uint8_t>>::read(v->tagged(), v->holder());
        if (bytes.size() == 32) std::ranges::copy(bytes, r.digest.emplace().begin());
    }
    return r;
}

Expected<Request> interface_request(std::span<const uint8_t> command, const CallerInfo& from, InterfaceStreams streams)
{
    // The command's own document gets the request around it.
    LOGOS_TRY(auto doc, grown(command, "a command"));
    if (!doc.root_object().is_tiny_map()) {
        // The peer would end the session, and with it the calls of others.
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: a command is no record");
    }
    auto map = writ_must(doc.make_tiny_map_view(Request::FIELDS), "make request");
    Request rq(map);
    rq.put(Request::PARAMETERS, doc.root_object());
    if (!from.action.empty() || from.left || !from.user.empty() || from.digest) {
        auto data = writ_must(doc.make_tiny_map_view(CallerInfo::FIELDS), "make metadata");
        if (!from.action.empty()) {
            detail::put_value(data, detail::key(CallerInfo::ACTION), from.action);
        }
        if (from.left) {
            detail::put_value(data, detail::key(CallerInfo::TIMEOUT_MS), int64_t(from.left->count()));
        }
        if (!from.user.empty()) {
            detail::put_value(data, detail::key(CallerInfo::USER), from.user);
        }
        if (from.digest) {
            detail::put_value(data, detail::key(CallerInfo::DIGEST), writ_must(idl::Wire<std::span<const uint8_t>>::make(doc.holder(), *from.digest), "make digest"));
        }
        rq.put(Request::METADATA, data.to_anyval());
    }
    if (streams.out) {
        rq.set_input_channels(streams.out);      // the caller's side of them
    }
    if (streams.in) {
        rq.set_output_channels(streams.in);
    }
    doc.set_root(map.to_anyval());
    return rq;
}

Expected<Message> interface_message(std::span<const uint8_t> image)
{
    LOGOS_TRY(auto doc, grown(image, "a message"));
    auto map = writ_must(doc.make_tiny_map_view(Message::FIELDS), "make message");
    Message m(map);
    m.put(Message::DATA, doc.root_object());
    doc.set_root(map.to_anyval());
    return m;
}

Expected<InterfaceImage> interface_image(const Message& message)
{
    const auto data = message.data();
    auto packed = logos::writ::compactify_root(data ? data->tagged() : logos::writ::AnyVal{});
    if (!packed) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: a message cannot be read");
    }
    return bytes_of(*packed);
}

Expected<void> put_out(st::Context& ctx, size_t k, std::span<const uint8_t> image)
{
    if (k >= ctx.output_channels()) {
        return make_error(ErrorCode::UNSUPPORTED, "the caller takes no stream {}", k);
    }
    LOGOS_TRY(const auto m, interface_message(image));
    return ctx.output_channel(k)->push(m);
}

Expected<std::optional<InterfaceImage>> take_in(st::Context& ctx, size_t k)
{
    if (k >= ctx.input_channels()) {
        return make_error(ErrorCode::UNSUPPORTED, "the caller gives no stream {}", k);
    }
    Message m;
    LOGOS_TRY(const bool more, ctx.input_channel(k)->pop(m));
    if (!more) {
        return std::optional<InterfaceImage>();
    }
    LOGOS_TRY(auto image, interface_image(m));
    return std::optional(std::move(image));
}

Expected<InterfaceImage> interface_reply(const Response& response)
{
    const auto result = response.result();
    auto packed = logos::writ::compactify_root(result ? result->tagged() : logos::writ::AnyVal{});
    if (!packed) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: a reply cannot be read");
    }
    return bytes_of(*packed);
}

Expected<InterfaceImage> interface_command(const Request& rq)
{
    const auto given = rq.get(Request::PARAMETERS);
    if (!given) {
        return make_error(ErrorCode::PARSE_ERROR, "a call without a command");
    }
    auto command = logos::writ::compactify_root(given->tagged());
    if (!command) {
        return make_error(ErrorCode::PARSE_ERROR, "a command cannot be read");
    }
    return bytes_of(*command);
}

Expected<Response> interface_response(std::span<const uint8_t> reply)
{
    LOGOS_TRY(auto doc, grown(reply, "a reply"));
    auto map = writ_must(doc.make_tiny_map_view(Response::FIELDS), "make response");
    Response rs(map);
    rs.set_status_code(StatusCode::OK);
    rs.set_result(doc.root_object());
    doc.set_root(map.to_anyval());
    return rs;
}

Response interface_refusal(HrpcErrors code, std::string_view why)
{
    Response rs = Response::error0();
    rs.set_hrpc_error(code).set_description(U8StringView(why));
    return rs;
}

void serve_interfaces(st::EndpointRepository& at, std::vector<ServedInterface> all)
{
    const auto handler = [](auto answer) -> st::RequestHandlerFn {
        return [answer = std::move(answer)](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
            LOGOS_TRY(const auto command, interface_command(ctx->request()));
            LOGOS_TRY(const auto reply, answer(std::span<const uint8_t>(command), ctx));
            return interface_response(reply);
        };
    };
    for (const auto& i: all) {
        at.add_handler(endpoint_id_of_name(i.name), handler(i.answer));
    }
    auto kept = std::make_shared<const std::vector<ServedInterface>>(std::move(all));
    at.add_handler(endpoint_id_of_name(DESCRIBE_INTERFACE), handler([kept](std::span<const uint8_t> command, const PoolSharedPtr<st::Context>&) {
        return describe_all(*kept, command);
    }));
}

InterfaceImage describe_command(std::string_view interface) { return command_for<idl::Describe__describe>(interface); }
InterfaceImage digest_command(std::string_view interface) { return command_for<idl::Describe__digest>(interface); }

Expected<std::optional<InterfaceImage>> described(std::span<const uint8_t> reply)
{
    auto doc = idl::document_of(reply);
    if (!doc) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: a reply is no document");
    }
    const auto root = doc->root_object();
    if (root.is_null()) {
        return std::optional<InterfaceImage>();
    }
    if (!root.tagged().is_ref() || logos::writ::kind_code(root.tagged()) != logos::writ::tc::ARRAY_U8) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: {} answered with something else than bytes", DESCRIBE_INTERFACE);
    }
    const auto bytes = idl::Wire<std::span<const uint8_t>>::read(root.tagged(), doc->holder());
    return std::optional(InterfaceImage(bytes.begin(), bytes.end()));
}

}
