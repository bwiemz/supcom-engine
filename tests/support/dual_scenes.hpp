#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <set>
#include <utility>
#include <sstream>
#include <string>
#include <vector>

namespace osc::test::dual {

namespace fs = std::filesystem;

inline std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    std::string s = text.str();
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}

inline std::string strip_lua_text(const std::string& src) {
    std::string out = src;
    size_t i = 0;
    const auto blank = [&](size_t from, size_t to) {
        for (size_t k = from; k < to && k < out.size(); ++k) {
            if (out[k] != '\n') {
                out[k] = ' ';
            }
        }
    };
    while (i < out.size()) {
        if (out.compare(i, 4, "--[[") == 0) {
            const size_t end = out.find("]]", i + 4);
            const size_t stop = end == std::string::npos ? out.size() : end + 2;
            blank(i, stop);
            i = stop;
        } else if (out.compare(i, 2, "--") == 0) {
            const size_t end = out.find('\n', i);
            const size_t stop = end == std::string::npos ? out.size() : end;
            blank(i, stop);
            i = stop;
        } else if (out.compare(i, 2, "[[") == 0) {
            const size_t end = out.find("]]", i + 2);
            const size_t stop = end == std::string::npos ? out.size() : end + 2;
            blank(i, stop);
            i = stop;
        } else if (out[i] == '\'' || out[i] == '"') {
            const char quote = out[i];
            size_t k = i + 1;
            while (k < out.size() && out[k] != quote && out[k] != '\n') {
                k += out[k] == '\\' ? 2 : 1;
            }
            blank(i, k + 1);
            i = k + 1;
        } else {
            ++i;
        }
    }
    return out;
}

struct Token {
    std::string text;
    int line = 0;
};

inline std::vector<Token> lua_tokens(const std::string& src) {
    std::vector<Token> tokens;
    int line = 1;
    size_t i = 0;
    while (i < src.size()) {
        const char c = src[i];
        if (c == '\n') {
            ++line;
            ++i;
        } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            size_t k = i;
            while (k < src.size() &&
                   (std::isalnum(static_cast<unsigned char>(src[k])) || src[k] == '_')) {
                ++k;
            }
            tokens.push_back({src.substr(i, k - i), line});
            i = k;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
        } else if (src.compare(i, 2, "==") == 0 || src.compare(i, 2, "~=") == 0 ||
                   src.compare(i, 2, "!=") == 0 || src.compare(i, 2, "<=") == 0 ||
                   src.compare(i, 2, ">=") == 0 || src.compare(i, 2, "..") == 0) {
            tokens.push_back({src.substr(i, 2), line});
            i += 2;
        } else {
            tokens.push_back({std::string(1, c), line});
            ++i;
        }
    }
    return tokens;
}

inline std::vector<std::string> lint_source(const std::string& name, const std::string& source) {
    struct Block {
        enum Kind { Loop, Function, Other } kind;
        std::set<std::string> vars;
    };
    std::vector<std::string> problems;
    const auto tokens = lua_tokens(strip_lua_text(source));
    std::vector<Block> blocks;
    std::set<std::string> loop_head;
    bool in_for_head = false;
    bool for_do = false;
    std::set<std::pair<int, std::string>> told;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const std::string& t = tokens[i].text;
        const std::string prev = i > 0 ? tokens[i - 1].text : "";
        const std::string next = i + 1 < tokens.size() ? tokens[i + 1].text : "";
        if (t == "for") {
            in_for_head = true;
            loop_head.clear();
            continue;
        }
        if (in_for_head) {
            if (t == "in" || t == "=") {
                in_for_head = false;
                for_do = true;
            } else if (t != ",") {
                loop_head.insert(t);
            }
            continue;
        }
        if (t == "do") {
            if (for_do) {
                blocks.push_back({Block::Loop, loop_head});
                for_do = false;
            } else {
                blocks.push_back({Block::Other, {}});
            }
            continue;
        }
        if (t == "function") {
            blocks.push_back({Block::Function, {}});
            continue;
        }
        if (t == "if" || t == "repeat") {
            blocks.push_back({Block::Other, {}});
            continue;
        }
        if (t == "end" || t == "until") {
            if (!blocks.empty()) {
                blocks.pop_back();
            }
            continue;
        }
        if (!(std::isalpha(static_cast<unsigned char>(t[0])) || t[0] == '_') || prev == "." ||
            prev == ":" || (next == "=" && (prev == "{" || prev == ","))) {
            continue;
        }
        for (size_t b = blocks.size(); b-- > 0;) {
            if (blocks[b].kind != Block::Loop || !blocks[b].vars.contains(t)) {
                continue;
            }
            const bool closure =
                std::any_of(blocks.begin() + static_cast<std::ptrdiff_t>(b) + 1, blocks.end(),
                            [](const Block& inner) { return inner.kind == Block::Function; });
            if (closure && told.insert({tokens[i].line, t}).second) {
                std::string problem = name;
                problem += ":";
                problem += std::to_string(tokens[i].line);
                problem += ": a function uses the loop variable '";
                problem += t;
                problem += "', which Lua 5.0 shares across the loop and leaves nil after it: copy "
                           "it to a local in the loop body";
                problems.push_back(std::move(problem));
            }
            break;
        }
    }
    return problems;
}

struct ExpectedError {
    std::string scene;
    std::string text;
};

inline std::vector<ExpectedError> unseen_errors(const std::vector<ExpectedError>& expected,
                                                const std::vector<std::string>& lines) {
    std::vector<ExpectedError> unseen;
    for (const auto& e : expected) {
        if (std::none_of(lines.begin(), lines.end(), [&](const std::string& line) {
                return line.find(e.text) != std::string::npos;
            })) {
            unseen.push_back(e);
        }
    }
    return unseen;
}

inline std::vector<std::string> lint_dir(const std::string& dir) {
    std::vector<std::string> problems;
    std::vector<fs::path> files;
    for (const auto& sub : {"lua/dualtest", "schook/lua"}) {
        const fs::path d = fs::path(dir) / sub;
        if (!fs::is_directory(d)) {
            continue;
        }
        for (const auto& entry : fs::recursive_directory_iterator(d)) {
            if (entry.path().extension() == ".lua") {
                files.push_back(entry.path());
            }
        }
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
        const auto found = lint_source(fs::relative(file, dir).generic_string(), read_file(file));
        problems.insert(problems.end(), found.begin(), found.end());
    }
    return problems;
}

} // namespace osc::test::dual
