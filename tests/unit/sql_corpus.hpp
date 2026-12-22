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

// The SQL corpus of the laws (tests/pgdiff/inputs): a psql script's statements, roughly
// (a psql meta-command ends the statement before it, which is dropped; what does not
// parse is the reader's to skip).

#pragma once

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace sql_corpus {

inline std::vector<std::string> statements(std::string_view s)
{
    std::vector<std::string> r;
    std::string cur;
    size_t i = 0;
    auto flush = [&](bool keep) {
        if (keep && cur.find_first_not_of(" \t\r\n") != std::string::npos) r.push_back(cur);
        cur.clear();
    };
    while (i < s.size()) {
        const char c = s[i];
        if (s.substr(i, 2) == "--") {
            while (i < s.size() && s[i] != '\n') i++;
            cur += ' ';
        }
        else if (s.substr(i, 2) == "/*") {
            int depth = 0;
            do {
                if (s.substr(i, 2) == "/*") depth++, i += 2;
                else if (s.substr(i, 2) == "*/") depth--, i += 2;
                else i++;
            } while (i < s.size() && depth > 0);
            cur += ' ';
        }
        else if (c == '\'' || c == '"') {
            const bool esc = c == '\'' && i > 0 && (s[i - 1] == 'E' || s[i - 1] == 'e');
            size_t j = i + 1;
            while (j < s.size()) {
                if (esc && s[j] == '\\') j += 2;
                else if (s[j] == c && j + 1 < s.size() && s[j + 1] == c) j += 2;
                else if (s[j] == c) break;
                else j++;
            }
            cur.append(s.substr(i, j + 1 - i));
            i = j + 1;
        }
        else if (c == '$' && (i == 0 || !(std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '_'))) {
            size_t j = i + 1;
            while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) j++;
            if (j < s.size() && s[j] == '$' && !(j > i + 1 && std::isdigit(static_cast<unsigned char>(s[i + 1])))) {
                const std::string_view tag = s.substr(i, j + 1 - i);
                const size_t end = s.find(tag, j + 1);
                const size_t stop = end == std::string_view::npos ? s.size() : end + tag.size();
                cur.append(s.substr(i, stop - i));
                i = stop;
            }
            else {
                cur += c;
                i++;
            }
        }
        else if (c == ';') {
            flush(true);
            i++;
        }
        else if (c == '\\') {   // a psql meta-command: the statement before it is psql's
            while (i < s.size() && s[i] != '\n') i++;
            flush(false);
        }
        else {
            cur += c;
            i++;
        }
    }
    flush(true);
    return r;
}

}   // namespace sql_corpus
