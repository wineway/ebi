#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ebi {
namespace fs = std::filesystem;

struct Loc {
    std::string file;
    int line{1}, col{1};
    bool operator==(const Loc&) const = default;
    std::string str() const {
        return file + ":" + std::to_string(line) + ":" + std::to_string(col);
    }
};
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] inline void fail(const Loc& loc, const std::string& message) {
    throw Error(loc.str() + ": error: " + message);
}

enum class TokenKind { Atom, Quoted, Var, Integer, Float, String, Symbol, End };
struct Token {
    TokenKind kind;
    std::string text;
    Loc loc;
};
std::vector<Token> lex(const std::string& path, std::string_view source);
std::string readFile(const fs::path& path);
std::string join(const std::vector<std::string>& items, std::string_view separator);
std::vector<unsigned> codepoints(std::string_view text, const Loc& loc);
}
