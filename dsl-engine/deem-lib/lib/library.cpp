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

#include <memoria/deem/library.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace memoria::deem {

namespace {

// Built in, each text of the directory above.
constexpr char CASES[] = {
#embed "../cases.dl"
};
constexpr char CODE[] = {
#embed "../code.dl"
};
constexpr char COMMIT[] = {
#embed "../commit.dl"
};
constexpr char FORECAST[] = {
#embed "../forecast.dl"
};
constexpr char LEARN[] = {
#embed "../learn.dl"
};
constexpr char MEASURE[] = {
#embed "../measure.dl"
};
constexpr char NEED[] = {
#embed "../need.dl"
};
constexpr char OBSERVER[] = {
#embed "../observer.dl"
};
constexpr char PRECEDENT[] = {
#embed "../precedent.dl"
};
constexpr char QUESTION[] = {
#embed "../question.dl"
};
constexpr char TIME[] = {
#embed "../time.dl"
};
constexpr char TREE[] = {
#embed "../tree.dl"
};

struct Text {
    std::string_view name, text;
};
constexpr Text TEXTS[] = {
    {"cases", {CASES, sizeof CASES}},
    {"code", {CODE, sizeof CODE}},
    {"commit", {COMMIT, sizeof COMMIT}},
    {"forecast", {FORECAST, sizeof FORECAST}},
    {"learn", {LEARN, sizeof LEARN}},
    {"measure", {MEASURE, sizeof MEASURE}},
    {"need", {NEED, sizeof NEED}},
    {"observer", {OBSERVER, sizeof OBSERVER}},
    {"precedent", {PRECEDENT, sizeof PRECEDENT}},
    {"question", {QUESTION, sizeof QUESTION}},
    {"time", {TIME, sizeof TIME}},
    {"tree", {TREE, sizeof TREE}},
};

}

sql::DatalogLibrary library(const std::string& directory)
{
    sql::DatalogLibrary l;
    for (const Text& t: TEXTS) {
        l.names.emplace_back(t.name);
    }
    if (!directory.empty()) {
        std::error_code none;
        for (const auto& e: std::filesystem::directory_iterator(directory, none)) {
            if (e.path().extension() == ".dl") {
                l.names.push_back(e.path().stem());
            }
        }
        std::ranges::sort(l.names);
        const auto again = std::ranges::unique(l.names);
        l.names.erase(again.begin(), again.end());
    }
    l.text = [directory](std::string_view name) -> std::optional<std::string> {
        if (!directory.empty() && !name.contains('/')) {
            if (std::ifstream in(std::filesystem::path(directory) / (std::string(name) + ".dl")); in) {
                std::stringstream s;
                s << in.rdbuf();
                return s.str();
            }
        }
        const auto* const t = std::ranges::find(TEXTS, name, &Text::name);
        return t == std::end(TEXTS) ? std::nullopt : std::optional(std::string(t->text));
    };
    return l;
}

std::function<Expected<ee::Program>(std::string_view, const std::string&, const ee::Program&)> reader(sql::DatalogLibrary library)
{
    return [library = std::move(library)](std::string_view text, const std::string& file, const ee::Program& declared) {
        return sql::parse_datalog(text, file, &declared, &library);
    };
}

std::string about(std::string_view text)
{
    const size_t at = text.find("//");
    if (at == text.npos) {
        return {};
    }
    text = text.substr(at + 2, text.find('\n', at) - at - 2);
    while (text.starts_with(' ')) {
        text.remove_prefix(1);
    }
    return std::string(text);
}

}
