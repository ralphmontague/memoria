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

#include "scanner.hpp"

#include <cctype>
#include <cstdint>

namespace memoria::msql {

namespace {

bool ident_char(char c) noexcept
{
    return std::isalnum(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80;
}

}

// psqlscan.l's {identifier} rule: within CREATE [OR REPLACE] {FUNCTION |
// PROCEDURE}, outside parentheses, BEGIN opens a block, CASE one inside a
// block, END closes one; a ';' in a block ends no statement.
void Scanner::word(std::string_view w) noexcept
{
    auto is = [&](std::string_view k) {
        if (w.size() != k.size()) return false;
        for (size_t i = 0; i < w.size(); i++) {
            if (std::tolower(uint8_t(w[i])) != k[i]) return false;
        }
        return true;
    };
    if (word_count_ < 4 && (is("create") || is("function") || is("procedure") || is("or") || is("replace"))) {
        words_[word_count_] = char(std::tolower(uint8_t(w[0])));
    }
    word_count_++;
    const bool routine = words_[0] == 'c' &&
                         (words_[1] == 'f' || words_[1] == 'p' ||
                          (words_[1] == 'o' && words_[2] == 'r' && (words_[3] == 'f' || words_[3] == 'p')));
    if (!routine || parens_ != 0) return;
    if (is("begin")) begin_depth_++;
    else if (is("case")) {
        if (begin_depth_ >= 1) begin_depth_++;
    }
    else if (is("end")) {
        if (begin_depth_ > 0) begin_depth_--;
    }
}

void Scanner::end_statement() noexcept
{
    content_ = false;
    word_count_ = 0;
    begin_depth_ = 0;
    for (auto& c: words_) c = 0;
}

bool Scanner::empty() const noexcept
{
    return !content_ && in_ != In::block_comment;
}

void Scanner::reset()
{
    buf_.clear();
    scanned_ = 0;
    in_ = In::none;
    depth_ = 0;
    parens_ = 0;
    tag_.clear();
    end_statement();
}

char Scanner::state() const noexcept
{
    switch (in_) {
        case In::quote: case In::equote: return '\'';
        case In::ident: return '"';
        case In::dollar: return '$';
        case In::block_comment: return '*';
        default: break;
    }
    if (parens_ > 0) return '(';
    return empty() ? '=' : '-';
}

std::vector<std::string> Scanner::feed(std::string_view text)
{
    std::vector<std::string> out;
    buf_ += text;
    size_t i = scanned_;
    size_t start = 0;
    while (i < buf_.size()) {
        const char c = buf_[i];
        const char n = i + 1 < buf_.size() ? buf_[i + 1] : '\0';
        switch (in_) {
            case In::none:
                if (!std::isspace(uint8_t(c)) && !(c == '-' && n == '-') && !(c == '/' && n == '*')) content_ = true;
                if (c == '\'') {
                    // E'...' (backslash escapes): the E just before, not in a word.
                    const bool e = i > 0 && (buf_[i - 1] == 'e' || buf_[i - 1] == 'E') && (i < 2 || !ident_char(buf_[i - 2]));
                    in_ = e ? In::equote : In::quote;
                }
                else if (c == '"') in_ = In::ident;
                else if (c == '-' && n == '-') { in_ = In::line_comment; i++; }
                else if (c == '/' && n == '*') { in_ = In::block_comment; depth_ = 1; i++; }
                else if (c == '(') parens_++;
                else if (c == ')') { if (parens_ > 0) parens_--; }
                else if (c == '$' && (i == 0 || !ident_char(buf_[i - 1]))) {
                    // $tag$: letters, digits, underscores (not a parameter $1).
                    size_t j = i + 1;
                    while (j < buf_.size() && (std::isalpha(uint8_t(buf_[j])) || buf_[j] == '_' || (j > i + 1 && std::isdigit(uint8_t(buf_[j]))))) j++;
                    if (j < buf_.size() && buf_[j] == '$') {
                        tag_ = buf_.substr(i, j - i + 1);
                        in_ = In::dollar;
                        i = j;
                    }
                    else if (j >= buf_.size()) {
                        // The tag may go on in the next text: scan from here then.
                        scanned_ = i;
                        if (start) buf_.erase(0, start), scanned_ -= start;
                        return out;
                    }
                }
                else if (c == ';' && parens_ == 0 && begin_depth_ == 0) {
                    out.push_back(buf_.substr(start, i + 1 - start));
                    start = i + 1;
                    end_statement();
                }
                else if ((std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80) && (i == 0 || !ident_char(buf_[i - 1]))) {
                    size_t j = i + 1;
                    while (j < buf_.size() && (ident_char(buf_[j]) || buf_[j] == '$')) j++;
                    if (j >= buf_.size()) {
                        // The word may go on in the next text: scan from here then.
                        scanned_ = i;
                        if (start) buf_.erase(0, start), scanned_ -= start;
                        return out;
                    }
                    word(std::string_view(buf_).substr(i, j - i));
                    i = j - 1;
                }
                break;
            case In::quote:
                if (c == '\'') {
                    if (n == '\'') i++;
                    else in_ = In::none;
                }
                break;
            case In::equote:
                if (c == '\\') i++;
                else if (c == '\'') {
                    if (n == '\'') i++;
                    else in_ = In::none;
                }
                break;
            case In::ident:
                if (c == '"') {
                    if (n == '"') i++;
                    else in_ = In::none;
                }
                break;
            case In::dollar:
                if (c == '$' && buf_.compare(i, tag_.size(), tag_) == 0) {
                    i += tag_.size() - 1;
                    in_ = In::none;
                }
                break;
            case In::line_comment:
                if (c == '\n') in_ = In::none;
                break;
            case In::block_comment:
                if (c == '/' && n == '*') { depth_++; i++; }
                else if (c == '*' && n == '/') {
                    i++;
                    if (--depth_ == 0) in_ = In::none;
                }
                break;
        }
        i++;
    }
    buf_.erase(0, start);
    scanned_ = buf_.size();
    // A text left that is only spaces and comments is no statement's start.
    if (!content_ && in_ == In::none) {
        buf_.clear();
        scanned_ = 0;
    }
    return out;
}

}
