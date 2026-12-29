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
// A client of modules_test.py: over HRPC, it knows of a service what the service says of itself, and has the
// bytes of an actor's `Ref` alone. Requests are lines of stdin, their words apart by tabs; each has a line of
// JSON as its answer, or none that comes.
//
//   names                                  {"names": [..]}
//   describe INTERFACE                     {"digest": HEX, "methods": [..], "interfaces": [..]}
//   call INTERFACE METHOD [NAME=VALUE ..]  by the description of the module's interface asked for before
//   at REF INTERFACE METHOD [..]           the same of an actor, REF 64 hex digits
//   start ..                               as `call`; the answer is of `wait`, or of `cancel`, which asks for it first
//   raw INTERFACE                          a command that is none
//   deep INTERFACE N                       and one with N arrays in one another
//
//   A VALUE: i:NUMBER, t:TEXT, r:REF, null. An answer: {"ok": TEXT, "rows": [TEXT ..], "ref": HEX} (what Reeve
//   shows of the value, and its bytes, if it is some), {"err": TEXT, "data": TEXT}, {"refused": CODE, "why": TEXT},
//   {"failed": TEXT}: the service has run it and says no more, or {"gone": TEXT}: no answer.
//
//   msqld_test_client tcp|quic PORT USER|- [--ca FILE] [--certificate FILE KEY] [--timeout MS] [--other-digest] [--no-rows]

#include "../../dsl-engine/sql/lib/reeve/actor_message.hpp"
#include "../../dsl-engine/sql/lib/reeve/wire.hpp"

#include <memoria/core/tools/sha256.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/hrpc/interface.hpp>
#include <memoria/memoria_core.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>
#ifdef MSQLD_HRPC_QUIC
#include <memoria/reactor/hrpc/quic.hpp>
#endif
#include <memoria/reactor/reactor.hpp>
#include <memoria/sql/errors.hpp>

#include "idl/describe_client.hpp"

#include <logos/writ/typed_array.hpp>

#include <charconv>
#include <cstring>
#include <iostream>

using namespace memoria;
namespace st = memoria::hrpc::st;
namespace rh = memoria::reactor::hrpc;
namespace reeve = memoria::sql::reeve;
namespace service = memoria::sql::service;
using Bytes = std::vector<uint8_t>;

namespace {

struct Options {
    bool quic{};
    uint16_t port{};
    std::string user, ca, certificate, key;
    std::optional<std::chrono::milliseconds> timeout;
    bool other_digest{}, no_rows{};
} options;

std::string in_json(std::string_view s)
{
    std::string r = "\"";
    for (const char c: s) {
        if (c == '"' || c == '\\') (r += '\\') += c;
        else if (uint8_t(c) < 0x20) r += std::format("\\u{:04x}", int(c));
        else r += c;
    }
    return r + '"';
}
std::string listed(const std::vector<std::string>& all)
{
    std::string r = "[";
    for (const auto& x: all) r += (r.size() > 1 ? ", " : "") + in_json(x);
    return r + "]";
}
std::string hex(std::span<const uint8_t> bytes)
{
    std::string r;
    for (const uint8_t b: bytes) r += std::format("{:02x}", b);
    return r;
}
Bytes bytes_of(std::string_view text)
{
    Bytes r;
    for (size_t i = 0; i + 1 < text.size(); i += 2) {
        uint8_t b = 0;
        (void)std::from_chars(text.data() + i, text.data() + i + 2, b, 16);
        r.push_back(b);
    }
    return r;
}
std::vector<std::string> words(const std::string& line)
{
    std::vector<std::string> r;
    for (size_t at = 0;;) {
        const size_t end = line.find('\t', at);
        r.push_back(line.substr(at, end - at));
        if (end == line.npos) return r;
        at = end + 1;
    }
}

// The bytes that a reply is, if it is some.
std::string octets_of(const Bytes& reply)
{
    namespace lw = logos::writ;
    std::vector<uint64_t> cells(reply.size() / 8);
    std::memcpy(cells.data(), reply.data(), reply.size());
    const auto root = writ_image_root(cells);
    if (!root || !lw::is_ref_of(*root, lw::tc::TINYMAP)) return {};
    const auto v = lw::as_tinymap_ref(*root, nullptr).get(0);
    if (!lw::is_ref_of(v, lw::tc::ARRAY_U8)) return {};
    auto* a = const_cast<lw::ArrayU8*>(reinterpret_cast<const lw::ArrayU8*>(v.resolve()));
    return a->size() ? hex({a->slot(0), a->slot(0) + a->size()}) : "";
}

class Asker {
public:
    explicit Asker(PoolSharedPtr<st::Session> s): session_(std::move(s)) {}

    std::string line(const std::vector<std::string>& w)
    {
        if (w[0] == "names") return names();
        if (w[0] == "describe" && w.size() == 2) return describe(w[1]);
        if (w[0] == "wait" || w[0] == "cancel") {
            if (!call_) return R"({"failed": "nothing was started"})";
            if (w[0] == "cancel") (void)call_->cancel();
            return ended();
        }
        if (w[0] == "raw" && w.size() == 2) {
            const auto rq = hrpc::interface_request(hrpc::describe_command("x"), from());
            return sent(hrpc::endpoint_id_of_name(w[1]), *rq) ? ended() : gone_;
        }
        if (w[0] == "deep" && w.size() == 3) {
            const int n = std::stoi(w[2]);
            auto doc = *logos::writ::WritCtr::make(size_t(n) * 64 + 4096);
            auto command = *doc.make_tiny_map_view(4);
            auto inner = *doc.make_array(1);
            for (int i = 1; i < n; i++) {
                auto outer = *doc.make_array(1);
                (void)outer.push_back(inner.to_anyval());
                inner = std::move(outer);
            }
            (void)command.put(0, inner.to_anyval());
            doc.set_root(command.to_anyval());
            const auto rq = hrpc::interface_request({doc.blob_data(), doc.blob_size()}, from());
            if (!rq) return R"({"failed": )" + in_json(to_string(rq.error())) + "}";
            return sent(hrpc::endpoint_id_of_name(w[1]), *rq) ? ended() : gone_;
        }
        if (w[0] == "release" && w.size() == 2) {
            const auto ref = bytes_of(w[1]);
            hrpc::EndpointID to;
            if (ref.size() != sizeof(to)) return R"({"failed": "no Ref"})";
            std::memcpy(&to, ref.data(), sizeof(to));
            const auto rq = hrpc::interface_request(hrpc::release_command(), from());
            return sent(to, *rq) ? ended() : gone_;
        }
        const size_t at = w[0] == "at" ? 2 : 1;
        if (w.size() < at + 2) return R"({"failed": "what?"})";
        const Bytes ref = at == 2 ? bytes_of(w[1]) : Bytes();
        if (auto no = begin(ref, w[at], w[at + 1], std::span(w).subspan(at + 2))) return *no;
        return w[0] == "start" ? "{}" : ended();
    }

private:
    hrpc::CallerInfo from() const { return {{}, options.timeout, options.user, {}}; }

    bool sent(const hrpc::EndpointID& to, const hrpc::Request& rq)
    {
        auto c = session_->call(to, rq);
        if (c) call_ = *c;
        else gone_ = R"({"gone": )" + in_json(to_string(c.error())) + "}";
        return c.has_value();
    }
    std::string refused(const hrpc::Response& r)
    {
        const auto e = r.error();
        const auto code = e.type() == hrpc::ErrorType::HRPC ? e.get(hrpc::HrpcError::CODE) : hrpc::MaybeObject{};
        static constexpr const char* Codes[]{"INVALID_ENDPOINT", "OTHER", "REFUSED", "LIMIT", "DENIED", "CHANGED"};
        const auto n = code ? code->as_i64().value_or(-1) : -1;
        if (n >= 0 && n < 6) return std::format(R"({{"refused": "{}", "why": {}}})", Codes[n], in_json(e.description()));
        return R"({"failed": )" + in_json(e.description()) + "}";
    }
    // The reply; or what is to be said of there being none.
    std::expected<Bytes, std::string> reply()
    {
        const auto r = std::exchange(call_, {})->wait();
        if (!r) return std::unexpected(R"({"gone": )" + in_json(to_string(r.error())) + "}");
        if (r->status_code() != hrpc::StatusCode::OK) return std::unexpected(refused(*r));
        auto image = hrpc::interface_reply(*r);
        if (!image) return std::unexpected(R"({"failed": )" + in_json(to_string(image.error())) + "}");
        return std::move(*image);
    }

    std::expected<Bytes, std::string> tells(std::span<const uint8_t> command)
    {
        const auto rq = hrpc::interface_request(command, from());
        if (!sent(hrpc::endpoint_id_of_name(hrpc::DESCRIBE_INTERFACE), *rq)) return std::unexpected(gone_);
        return reply();
    }
    std::string names()
    {
        auto doc = *logos::writ::WritCtr::make();
        doc.set_root(logos::idl::Describe__interfaces::make(doc)->idl_map_.to_anyval());
        const auto command = *logos::writ::compactify(doc);
        const auto r = tells({command.blob_data(), command.blob_size()});
        if (!r) return r.error();
        std::vector<std::string> all;
        const auto said = logos::idl::document_of(std::span<const uint8_t>(*r));
        if (!said) return R"({"failed": "a reply is no document"})";
        const auto list = logos::idl::Wire<logos::idl::Seq<std::string_view>>::read(said->root_object().tagged(), said->holder());
        for (uint64_t i = 0; i < list.size(); i++) all.emplace_back(list[i]);
        return R"({"names": )" + listed(all) + "}";
    }
    std::string describe(const std::string& interface)
    {
        const auto r = tells(hrpc::describe_command(interface));
        if (!r) return r.error();
        const auto d = hrpc::described(*r);
        if (!d) return R"({"failed": )" + in_json(to_string(d.error())) + "}";
        if (!*d) return R"({"digest": null})";
        auto read = service::read_description(**d);
        if (!read) return R"({"failed": )" + in_json(to_string(read.error())) + "}";
        description_ = std::move(*read);
        digest_ = Sha256::hash(std::span<const uint8_t>(**d));
        std::vector<std::string> methods, all;
        for (const auto& i: description_->interfaces) {
            all.push_back(i.name);
            if (i.name == interface) for (const auto& m: i.methods) methods.push_back(m.name);
        }
        return std::format(R"({{"digest": "{}", "methods": {}, "interfaces": {}}})", hex(digest_), listed(methods), listed(all));
    }

    std::optional<std::string> begin(const Bytes& ref, const std::string& interface, const std::string& method, std::span<const std::string> args)
    {
        const auto* i = description_ ? description_->interface(interface) : nullptr;
        method_ = i ? i->method(method) : nullptr;
        if (!method_) return R"({"failed": "the description has no such method"})";
        mark_ = 0;
        if (const auto of = reeve::actor_in(ref)) mark_ = of->mark;
        auto* a = new reeve::DocO;
        const auto v = reeve::Val::of(reeve::VT::doc, a);
        auto shape = std::make_shared<reeve::Shape>();
        for (const auto& x: args) {
            const size_t eq = x.find('=');
            shape->names.push_back(x.substr(0, eq));
            const std::string is = x.substr(eq + 1), with = is.size() > 2 ? is.substr(2) : "";
            if (is.starts_with("i:")) a->v.push_back(reeve::Val::of_int(std::stoll(with), sql::TypeId::int8));
            else if (is.starts_with("t:")) a->v.push_back(reeve::Val::of_text(with));
            else if (is.starts_with("r:")) {
                const auto of = reeve::actor_in(bytes_of(with));
                if (!of) return R"({"failed": "it is no actor's"})";
                mark_ = of->mark;
                a->v.push_back(reeve::actor_value(of->id));
            }
            else a->v.push_back({});
        }
        a->shape = std::move(shape);
        interface_ = interface;
        const auto command = wire().command(v);
        if (!command) return R"({"failed": )" + in_json(sql::sql_message(command.error())) + "}";
        auto by = from();
        by.digest = digest_;
        if (options.other_digest) (*by.digest)[0] ^= 1;
        const bool rows = !method_->outputs.empty() && !options.no_rows;
        const auto rq = hrpc::interface_request(*command, by, {hrpc::ChannelCode(rows ? 1 : 0), 0});
        hrpc::EndpointID to = hrpc::endpoint_id_of_name(interface);
        if (!ref.empty()) std::memcpy(&to, ref.data(), std::min<size_t>(ref.size(), 32));
        if (!sent(to, *rq)) return gone_;
        return std::nullopt;
    }
    reeve::Wire wire() const
    {
        return {*description_, interface_, *method_, [m = mark_]() -> Expected<uint64_t> { return m; }};
    }
    std::string ended()
    {
        std::vector<std::string> rows;
        if (call_->input_channels()) {
            reeve::WireShapes shapes;
            const auto from = call_->input_channel(0);
            hrpc::Message m;
            while (true) {
                const auto more = from->pop(m);
                if (!more || !*more) break;
                const auto image = hrpc::interface_image(m);
                size_t took = 0;
                const auto x = image ? wire().message(*image, 0, shapes, took) : Expected<reeve::Val>(std::unexpect, make_error(ErrorCode::PARSE_ERROR, "no document").error());
                rows.push_back(x ? *reeve::show(*x) : to_string(x.error()));
            }
        }
        const auto image = reply();
        if (!image) return image.error();
        if (!method_) return R"({"ok": ""})";
        const auto ref = octets_of(*image);
        if (ref.size() == 64) mark_ = reeve::actor_in(bytes_of(ref)).value_or(reeve::ActorRef{}).mark;
        const auto x = wire().answer(*image);
        if (!x) return std::format(R"({{"err": {}, "data": {}}})", in_json(sql::sql_message(x.error())), in_json(sql::sql_detail(x.error())));
        return std::format(R"({{"ok": {}, "rows": {}, "ref": "{}"}})", in_json(*reeve::show(*x)), listed(rows), ref);
    }

    PoolSharedPtr<st::Session> session_;
    PoolSharedPtr<st::Call> call_;
    std::string gone_, interface_;
    service::DescriptionP description_;
    std::array<uint8_t, 32> digest_{};
    const service::Method* method_{};
    uint64_t mark_{};
};

Expected<PoolSharedPtr<st::Session>> connected()
{
    const auto none = st::EndpointRepository::make();
    if (!options.quic) return rh::open_tcp_session(hrpc::TCPClientSocketConfig::of_host("127.0.0.1", options.port), none);
#ifdef MSQLD_HRPC_QUIC
    quic::TlsClientConfig t;
    t.ca_file = options.ca;
    t.alpn = {std::string(rh::HRPC_QUIC_ALPN)};
    t.min_version = quic::TlsVersion::TLS_1_3;
    t.certificate = {options.certificate, options.key};
    rh::QuicClientOptions c;
    c.port = options.port;
    c.quic.server_name = "localhost";
    c.quic.wait_confirmed = true;
    LOGOS_TRY(c.quic.tls, quic::TlsContext::client(t));
    return rh::open_quic_session(std::move(c), none);
#else
    return make_error(ErrorCode::UNSUPPORTED, "no QUIC");
#endif
}

int run()
{
    auto s = connected();
    if (!s) {
        std::cout << R"({"gone": )" << in_json(to_string(s.error())) << "}" << std::endl;
        return 0;
    }
    const auto session = *s;
    auto reads = fibers::fiber([session] { (void)session->handle_messages(); });
    Asker asker(session);
    std::cout << "{}" << std::endl;
    std::string line;
    while (reactor::engine().run_in_thread_pool([&] { return bool(std::getline(std::cin, line)); })) std::cout << asker.line(words(line)) << std::endl;
    (void)session->close();
    (void)reads.join();
    return 0;
}

}

int main(int argc, char** argv)
{
    if (argc < 4) return 2;
    options.quic = argv[1] == std::string_view("quic");
    options.port = uint16_t(std::stoi(argv[2]));
    if (argv[3] != std::string_view("-")) options.user = argv[3];
    for (int i = 4; i < argc; i++) {
        const std::string_view a = argv[i];
        const auto value = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--ca") options.ca = value();
        else if (a == "--certificate") {
            options.certificate = value();
            options.key = value();
        }
        else if (a == "--timeout") options.timeout = std::chrono::milliseconds(std::stoll(value()));
        else if (a == "--other-digest") options.other_digest = true;
        else if (a == "--no-rows") options.no_rows = true;
        else return 2;
    }
    argc = 1;
    InitMemoriaCoreExplicit();
#ifdef MSQLD_HRPC_QUIC
    if (options.quic) value_or_terminate(quic::init_tls());
#endif
    return reactor::Application::run(argc, argv, [&]() -> int {
        reactor::ShutdownOnScopeExit end;
        int r = 1;
        reactor::in_fiber([&] { r = run(); }).join().get();
        return r;
    });
}
