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

// `datascope mcp`: the tools of a Model Context Protocol server (memoria/mcp/server.hpp has the
// protocol) over a datascope Session. The stdio transport (serve()) and the Streamable HTTP
// transport (mcp_http.hpp) both use it.
//
// Tools: query(sql, limit), schema(relation?), open_store(name, path, lock?),
// close_store(name), list_stores(), check(store, snapshot_id?, ctr_id?) over the checks
// relation, and dump_block(store, block_id, snapshot_id?) over node_dump.

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/session.hpp>
#include <memoria/mcp/server.hpp>

#include <chrono>
#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace memoria::datascope {

struct McpOptions {
    std::size_t default_limit = 200;
    std::size_t max_limit = 10000;
    // Each request's SQL statements stop after this (57014; docs/sql-interrupt.md);
    // 0: no bound.
    std::chrono::milliseconds query_budget{60000};
};

using McpEra = mcp::Era;
using McpMessage = mcp::Message;
using McpBody = mcp::Body;
using McpPeer = mcp::Peer;
using McpReply = mcp::Reply;
namespace mcp_error = mcp::error;
using mcp::era_of;

inline McpBody parse_mcp_body(std::string_view text) { return mcp::parse_body(text); }

class McpService: public mcp::Service {
public:
    McpService(Session& s, McpOptions opts): session_(s), opts_(opts) {}

    const mcp::About& about() const noexcept override;
    std::span<const mcp::Tool> tools() const noexcept override;
    void begin() override;
    std::expected<std::string, mcp::ToolError> call(std::string_view tool, const logos::writ::Object& args) override;

private:
    Session& session_;
    McpOptions opts_;
};

namespace detail {
struct McpServiceHolder {
    McpService service;
};
}

class McpServer: private detail::McpServiceHolder, public mcp::Server {
public:
    explicit McpServer(Session& s, McpOptions opts = {}): detail::McpServiceHolder{McpService(s, opts)}, mcp::Server(service) {}

    // mcp::Server's, against `session`.
    static McpReply dispatch(const McpMessage& m, McpEra era, Session& session, McpPeer& peer, const McpOptions& opts) {
        McpService s(session, opts);
        return mcp::Server::dispatch(m, era, s, peer);
    }
    static McpReply dispatch_batch(const McpBody& body, Session& session, McpPeer& peer, const McpOptions& opts) {
        McpService s(session, opts);
        return mcp::Server::dispatch_batch(body, s, peer);
    }

    static void install_last_gasp_handlers(LastGasp mode = LastGasp::response_on_stdout) {
        mcp::Server::install_last_gasp_handlers("datascope", mode);
    }
};

}
