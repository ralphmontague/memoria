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

#include <memoria/mcp/server.hpp>

#include <memoria/core/tools/assert.hpp>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>

#include <signal.h>
#include <unistd.h>

namespace memoria::mcp {

using logos::writ::MaybeObject;
using logos::writ::Object;

namespace {

using namespace error;

// Newest first. The modern revisions are stateless (per-request _meta); the
// legacy ones negotiate a version with initialize.
constexpr std::array<std::string_view, 5> all_versions = {"2026-07-28", "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
constexpr std::span<const std::string_view> modern = std::span(all_versions).first(1);
constexpr std::span<const std::string_view> versions = std::span(all_versions).subspan(1);

// The one legacy revision with JSON-RPC batches.
constexpr std::string_view batch_version = "2025-03-26";

constexpr std::string_view meta_version_key = "io.modelcontextprotocol/protocolVersion";
constexpr std::string_view meta_capabilities_key = "io.modelcontextprotocol/clientCapabilities";

// How long a modern client may cache server/discover and tools/list: the tool
// set is fixed for the life of the process.
constexpr std::int64_t cache_ttl_ms = 3'600'000;

std::string response(std::string_view id_json, std::string_view result_json) {
    JsonWriter w;
    w.begin_object().key("jsonrpc").value("2.0").key("id").raw(id_json).key("result").raw(result_json).end_object();
    return w.take();
}

std::string error_response(std::string_view id_json, int code, std::string_view message, std::string_view data_json = {}) {
    JsonWriter w;
    w.begin_object().key("jsonrpc").value("2.0").key("id").raw(id_json);
    w.key("error").begin_object().key("code").value(code).key("message").value(message);
    if (!data_json.empty()) w.key("data").raw(data_json);
    w.end_object();
    w.end_object();
    return w.take();
}

void write_versions(JsonWriter& w) {
    w.begin_array();
    for (auto v: all_versions) w.value(v);
    w.end_array();
}

// A result object as a modern request gets it: `resultType` first, the server's
// identity in `_meta` last. `result_json` is an object this file wrote.
std::string modern_result(const About& about, std::string_view result_json) {
    std::string out = "{\"resultType\":\"complete\"";
    std::string_view inner = result_json.substr(1, result_json.size() - 2);
    if (!inner.empty()) {
        out += ',';
        out += inner;
    }
    JsonWriter w;
    w.begin_object().key("io.modelcontextprotocol/serverInfo").begin_object()
        .key("name").value(about.name)
        .key("title").value(about.title)
        .key("version").value(about.version)
        .end_object().end_object();
    out += ",\"_meta\":";
    out += w.str();
    out += '}';
    return out;
}

std::string result_for(Era era, const About& about, std::string_view id_json, std::string_view result_json) {
    return response(id_json, era == Era::modern ? modern_result(about, result_json) : std::string(result_json));
}

// The last gasp: what the terminate and fatal signal handlers write when the
// process dies in the middle of a request. handle() publishes the request's id
// (as JSON) here while it runs; the handlers read it. Ids longer than the buffer
// are given as null.
constexpr std::size_t inflight_id_capacity = 256;
char inflight_id[inflight_id_capacity];
std::atomic<std::size_t> inflight_id_len{0};   // 0: no request in flight
std::atomic<bool> last_gasp_written{false};
std::atomic<bool> last_gasp_on_stdout{true};
std::terminate_handler previous_terminate = nullptr;
std::string_view gasps_as;   // the server's name, for the handlers

class InFlight {
public:
    explicit InFlight(const std::string& id_json) noexcept {
        std::string_view id = id_json.size() < inflight_id_capacity ? std::string_view(id_json) : "null";
        std::memcpy(inflight_id, id.data(), id.size());
        inflight_id_len.store(id.size(), std::memory_order_release);
    }
    ~InFlight() noexcept { inflight_id_len.store(0, std::memory_order_release); }
    InFlight(const InFlight&) = delete;
    InFlight& operator=(const InFlight&) = delete;
};

void write_fd(int fd, std::string_view s) noexcept {
    while (!s.empty()) {
        auto n = ::write(fd, s.data(), s.size());
        if (n <= 0) return;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

// Writes the error response to the request in flight, if there is one and no
// handler wrote it yet. `escaped_reason` must be valid inside a JSON string.
// Async-signal-safe: write(2) and atomics only.
void last_gasp(std::string_view escaped_reason) noexcept {
    if (last_gasp_written.exchange(true)) return;
    auto len = inflight_id_len.load(std::memory_order_acquire);
    if (len == 0) return;
    if (!last_gasp_on_stdout.load(std::memory_order_relaxed)) {
        write_fd(2, gasps_as);
        write_fd(2, ": the request in flight had id ");
        write_fd(2, std::string_view(inflight_id, len));
        write_fd(2, "\n");
        return;
    }
    write_fd(1, "{\"jsonrpc\":\"2.0\",\"id\":");
    write_fd(1, std::string_view(inflight_id, len));
    write_fd(1, ",\"error\":{\"code\":-32603,\"message\":\"");
    write_fd(1, gasps_as);
    write_fd(1, " is terminating while handling this request: ");
    write_fd(1, escaped_reason);
    write_fd(1, "\"}}\n");
}

void fatal_signal_handler(int sig) {
    const char* name = sigabbrev_np(sig);
    write_fd(2, gasps_as);
    write_fd(2, ": fatal signal SIG");
    write_fd(2, name ? name : "?");
    write_fd(2, "\n");
    if (name) {
        char reason[32] = "signal SIG";
        std::strncat(reason, name, sizeof(reason) - std::strlen(reason) - 1);
        last_gasp(reason);
    }
    else last_gasp("fatal signal");
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

[[noreturn]] void terminate_handler() {
    std::string reason = "std::terminate()";
    if (auto ep = std::current_exception()) {
        try { std::rethrow_exception(ep); }
        catch (const std::exception& e) { reason += ", exception: "; reason += e.what(); }
        catch (...) { reason += ", unknown exception"; }
    }
    write_fd(2, std::string(gasps_as) + ": " + reason + "\n");
    JsonWriter w;
    w.value(reason);
    std::string quoted = w.take();   // "..." with the escapes
    last_gasp(std::string_view(quoted).substr(1, quoted.size() - 2));
    if (previous_terminate) previous_terminate();
    std::abort();
}

std::string tool_result(std::string_view text, bool is_error) {
    JsonWriter w;
    w.begin_object();
    w.key("content").begin_array().begin_object().key("type").value("text").key("text").value(text).end_object().end_array();
    w.key("isError").value(is_error);
    w.end_object();
    return w.take();
}

std::string tools_list_json(Era era, std::span<const Tool> tools) {
    JsonWriter w;
    w.begin_object();
    if (era == Era::modern) w.key("ttlMs").value(cache_ttl_ms).key("cacheScope").value("private");
    w.key("tools").begin_array();
    for (auto& t: tools) {
        w.begin_object();
        w.key("name").value(t.name);
        w.key("title").value(t.title);
        w.key("description").value(t.description);
        w.key("inputSchema").raw(t.input_schema);
        w.key("annotations").begin_object().key("readOnlyHint").value(t.read_only).end_object();
        w.end_object();
    }
    w.end_array().end_object();
    return w.take();
}

std::optional<std::string_view> str_field(const Object& o, std::string_view key) {
    if (auto v = o.get(key)) return v->as_str();
    return std::nullopt;
}

Message invalid(std::string error_json) {
    Message m;
    m.kind = Message::Kind::invalid;
    m.error_json = std::move(error_json);
    return m;
}

// One element of a body: an object that should be a JSON-RPC message.
Message parse_message(const Object& root) {
    if (!root.is_map()) return invalid(error_response("null", invalid_request, "Invalid Request: not an object"));

    Message m;
    MaybeObject id = root.get("id");
    if (id) {
        if (!id->as_str() && !id->as_i64())
            return invalid(error_response("null", invalid_request, "Invalid Request: id must be a string or an integer"));
        JsonWriter w;
        w.value(*id);
        m.id_json = w.take();
    }

    auto method = root.get("method");
    if (!method) {
        // A response from the client (to a request this server never sends).
        if (root.get("result") || root.get("error")) {
            m.kind = Message::Kind::response;
            return m;
        }
        return invalid(error_response(m.id_json, invalid_request, "Invalid Request: no method"));
    }
    auto jsonrpc = str_field(root, "jsonrpc");
    if (!jsonrpc || *jsonrpc != "2.0") return invalid(error_response(m.id_json, invalid_request, "Invalid Request: jsonrpc must be \"2.0\""));
    auto name = method->as_str();
    if (!name) return invalid(error_response(m.id_json, invalid_request, "Invalid Request: method must be a string"));
    m.method = std::string(*name);

    if (auto p = root.get("params"); p && !p->is_null()) {
        if (!p->is_map()) return invalid(error_response(m.id_json, invalid_params, "Invalid params: params must be an object"));
        m.params = *p;
        if (auto meta = p->get("_meta"); meta && meta->is_map()) {
            if (auto v = meta->get(meta_version_key)) {
                m.meta_version_present = true;
                if (auto s = v->as_str()) m.meta_version = std::string(*s);
            }
        }
        if (auto n = str_field(*p, "name")) m.name = std::string(*n);
        if (auto rid = p->get("requestId"); rid && (rid->as_str() || rid->as_i64())) {
            JsonWriter w;
            w.value(*rid);
            m.cancel_id_json = w.take();
        }
    }
    m.kind = id ? Message::Kind::request : Message::Kind::notification;
    return m;
}

std::string_view negotiate(const Object& params) {
    if (auto v = str_field(params, "protocolVersion"))
        for (auto known: versions)
            if (*v == known) return known;
    return versions[0];
}

std::string initialize_result(const About& about, std::string_view version) {
    JsonWriter w;
    w.begin_object();
    w.key("protocolVersion").value(version);
    w.key("capabilities").begin_object().key("tools").begin_object().key("listChanged").value(false).end_object().end_object();
    w.key("serverInfo").begin_object()
        .key("name").value(about.name)
        .key("title").value(about.title)
        .key("version").value(about.version)
        .end_object();
    w.key("instructions").value(about.instructions);
    w.end_object();
    return w.take();
}

std::string discover_result(const About& about) {
    JsonWriter w;
    w.begin_object();
    w.key("supportedVersions");
    write_versions(w);
    w.key("capabilities").begin_object().key("tools").begin_object().key("listChanged").value(false).end_object().end_object();
    w.key("instructions").value(about.instructions);
    w.key("ttlMs").value(cache_ttl_ms);
    w.key("cacheScope").value("private");
    w.end_object();
    return w.take();
}

std::string unsupported_version(std::string_view id_json, std::string_view requested) {
    JsonWriter w;
    w.begin_object().key("supported");
    write_versions(w);
    w.key("requested").value(requested);
    w.end_object();
    return error_response(id_json, unsupported_protocol_version, "Unsupported protocol version", w.str());
}

Reply reply(std::string body, int status = 200) {
    Reply r;
    r.body = std::move(body);
    r.http_status = status;
    return r;
}

Reply no_reply() {
    Reply r;
    r.http_status = 202;
    return r;
}

// A modern request's _meta, checked: the version (a modern one) and the client's
// capabilities (an object) are required. nullopt when it passes.
std::optional<Reply> check_modern_meta(const Message& m) {
    if (!m.meta_version_present)
        return reply(error_response(m.id_json, invalid_params, "Invalid params: _meta must have io.modelcontextprotocol/protocolVersion"), 400);
    if (!m.meta_version)
        return reply(error_response(m.id_json, invalid_params, "Invalid params: io.modelcontextprotocol/protocolVersion must be a string"), 400);
    if (!Server::is_modern_version(*m.meta_version))
        return reply(unsupported_version(m.id_json, *m.meta_version), 400);
    auto meta = m.params.get("_meta");
    auto caps = meta ? meta->get(meta_capabilities_key) : MaybeObject{};
    if (!caps || !caps->is_map())
        return reply(error_response(m.id_json, invalid_params, "Invalid params: _meta must have io.modelcontextprotocol/clientCapabilities (an object)"), 400);
    return std::nullopt;
}

// An argument that the tool does not have: what to say of it. It was passed over, and who misspelt one was told that all
// is done.
std::optional<std::string> strange_argument(const Tool& tool, const Object& args) {
    const auto schema = parse_json(tool.input_schema);
    if (!schema || args.is_null()) return std::nullopt;
    const auto open = schema->root().get("additionalProperties");
    const auto known = schema->root().get("properties");
    if (!open || !known || !known->is_map() || open->as_bool().value_or(true)) return std::nullopt;
    std::string strange, has;
    args.as_map().for_each([&](std::string_view k, logos::writ::AnyVal) {
        if (strange.empty() && !known->get(k)) strange = k;
    });
    if (strange.empty()) return std::nullopt;
    known->as_map().for_each([&](std::string_view k, logos::writ::AnyVal) { has += (has.empty() ? "" : ", ") + std::string(k); });
    return "'" + std::string(tool.name) + "' has no argument '" + strange + "'" + (has.empty() ? ": it has none" : "; it has: " + has) + ". Nothing was done";
}

Reply call_tool(const Message& m, Era era, Service& service) {
    const auto& id_json = m.id_json;
    if (!m.name) return reply(error_response(id_json, invalid_params, "Invalid params: name (a string) is required"));
    Object args;
    if (auto a = m.params.get("arguments"); a && !a->is_null()) {
        if (!a->is_map()) return reply(error_response(id_json, invalid_params, "Invalid params: arguments must be an object"));
        args = *a;
    }
    const Tool* def = nullptr;
    for (auto& t: service.tools())
        if (t.name == *m.name) def = &t;
    if (!def) return reply(error_response(id_json, invalid_params, "Unknown tool: " + *m.name));
    if (auto strange = strange_argument(*def, args)) return reply(result_for(era, service.about(), id_json, tool_result(*strange, true)));
    const auto done = service.call(def->name, args);
    return reply(result_for(era, service.about(), id_json, tool_result(done ? *done : done.error().message, !done)));
}

Reply dispatch_request(const Message& m, Era era, Service& service, Peer& peer) {
    const auto& id_json = m.id_json;
    const auto& name = m.method;
    if (era == Era::modern) {
        if (auto bad = check_modern_meta(m)) return std::move(*bad);
        if (name == "server/discover") return reply(result_for(era, service.about(), id_json, discover_result(service.about())));
        if (name == "tools/list") return reply(result_for(era, service.about(), id_json, tools_list_json(era, service.tools())));
        if (name == "tools/call") return call_tool(m, era, service);
        if (name == "initialize")
            return reply(error_response(id_json, method_not_found,
                                        "Method not found: initialize (a request with io.modelcontextprotocol/protocolVersion "
                                        "in _meta is stateless; send initialize without it for protocol 2025-11-25 or earlier)"),
                         404);
        return reply(error_response(id_json, method_not_found, "Method not found: " + name), 404);
    }
    if (name == "initialize") {
        auto version = negotiate(m.params);
        auto r = reply(response(id_json, initialize_result(service.about(), version)));
        r.initialized = true;
        peer.legacy_version = std::string(version);
        return r;
    }
    if (name == "ping") return reply(response(id_json, "{}"));
    if (name == "tools/list") return reply(response(id_json, tools_list_json(era, service.tools())));
    if (name == "tools/call") return call_tool(m, era, service);
    return reply(error_response(id_json, method_not_found, "Method not found: " + name));
}

}

Body parse_body(std::string_view text) {
    Body body;
    std::string perr;
    auto doc = parse_json(text, &perr);
    if (!doc) {
        body.error_json = error_response("null", parse_error, "Parse error: " + perr);
        return body;
    }
    body.doc = std::make_unique<JsonDoc>(std::move(*doc));
    Object root = body.doc->root();
    if (root.is_array()) {
        body.batch = true;
        if (root.size() == 0) {
            body.error_json = error_response("null", invalid_request, "Invalid Request: an empty batch");
            return body;
        }
        for (std::uint64_t i = 0; i < root.size(); i++) body.messages.push_back(parse_message(*root.at(i)));
        return body;
    }
    body.messages.push_back(parse_message(root));
    return body;
}

Era era_of(const Message& m) noexcept {
    if (!m.meta_version_present) return Era::legacy;
    if (m.meta_version && Server::is_legacy_version(*m.meta_version)) return Era::legacy;
    return Era::modern;
}

std::string Server::error_response(std::string_view id_json, int code, std::string_view message, std::string_view data_json) {
    return mcp::error_response(id_json, code, message, data_json);
}

std::span<const std::string_view> Server::protocol_versions() noexcept { return all_versions; }
std::span<const std::string_view> Server::modern_versions() noexcept { return modern; }
std::span<const std::string_view> Server::legacy_versions() noexcept { return versions; }

bool Server::is_modern_version(std::string_view v) noexcept {
    for (auto known: modern)
        if (v == known) return true;
    return false;
}

bool Server::is_legacy_version(std::string_view v) noexcept {
    for (auto known: versions)
        if (v == known) return true;
    return false;
}

void Server::install_last_gasp_handlers(std::string_view name, LastGasp mode) {
    gasps_as = name;
    last_gasp_on_stdout.store(mode == LastGasp::response_on_stdout, std::memory_order_relaxed);
    previous_terminate = std::set_terminate(terminate_handler);
    struct sigaction sa{};
    sa.sa_handler = fatal_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    for (int sig: {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) ::sigaction(sig, &sa, nullptr);
}

Server::Server(Service& service): service_(service) {}

Reply Server::dispatch(const Message& m, Era era, Service& service, Peer& peer) {
    switch (m.kind) {
    case Message::Kind::invalid: return reply(m.error_json, 400);
    case Message::Kind::response: return no_reply();
    case Message::Kind::notification:
        // notifications/cancelled and the rest: nothing to do here. Over stdio a
        // request runs to its end before the next message is read (its budget
        // bounds it); the HTTP transport takes notifications/cancelled itself.
        if (era == Era::legacy && m.method == "notifications/initialized") peer.initialized = true;
        return no_reply();
    case Message::Kind::request: break;
    }

    InFlight inflight(m.id_json);
    service.begin();
    // A container assertion throws AssertionFailure here (the catch below makes it
    // an error response) instead of terminating the server.
    AssertionScope assertions;
    try {
        return dispatch_request(m, era, service, peer);
    }
    catch (const std::exception& e) {
        return reply(mcp::error_response(m.id_json, internal_error, std::string("Internal error: ") + e.what()));
    }
}

Reply Server::dispatch_batch(const Body& body, Service& service, Peer& peer) {
    std::string out = "[";
    bool any = false;
    for (auto& m: body.messages) {
        Reply r;
        if (m.kind == Message::Kind::request && m.method == "initialize")
            r = reply(mcp::error_response(m.id_json, invalid_request, "Invalid Request: initialize must not be part of a batch"));
        else
            r = dispatch(m, Era::legacy, service, peer);
        if (!r.body) continue;
        if (any) out += ',';
        out += *r.body;
        any = true;
    }
    if (!any) return no_reply();
    out += ']';
    return reply(std::move(out));
}

std::optional<std::string> Server::handle(std::string_view message) {
    auto body = parse_body(message);
    if (body.error_json) return body.error_json;
    if (body.batch) {
        if (peer_.legacy_version != batch_version)
            return mcp::error_response("null", invalid_request, "Invalid Request: JSON-RPC batches are not supported");
        return dispatch_batch(body, service_, peer_).body;
    }
    const auto& m = body.messages.front();
    return dispatch(m, era_of(m), service_, peer_).body;
}

void Server::serve(std::istream& in, std::ostream& out) {
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        if (auto r = handle(line)) {
            out << *r << '\n';
            out.flush();
        }
    }
}

}

