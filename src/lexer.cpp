#include "ebi/source.hpp"

#include <cctype>
#include <cmath>
#include <fstream>
#include <gmpxx.h>
#include <sstream>

namespace ebi {

std::string readFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw Error("cannot open " + path.string());
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad())
        throw Error("cannot read " + path.string());
    return buffer.str();
}

std::string join(const std::vector<std::string>& items, std::string_view separator) {
    std::string result;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i)
            result += separator;
        result += items[i];
    }
    return result;
}

namespace {
unsigned decode(std::string_view text, size_t& pos, const Loc& loc) {
    auto next = [&]() -> unsigned char {
        if (pos >= text.size())
            fail(loc, "truncated UTF-8");
        return text[pos++];
    };
    unsigned x = next();
    if (x < 0x80)
        return x;
    int count = (x < 0xc2 || x > 0xf4) ? 0 : x < 0xe0 ? 1 : x < 0xf0 ? 2 : 3;
    if (count == 0)
        fail(loc, "invalid UTF-8");
    x &= 0x7f >> (count + 1);
    for (int i = 0; i < count; ++i) {
        unsigned y = next();
        if ((y & 0xc0) != 0x80)
            fail(loc, "invalid UTF-8 continuation");
        x = (x << 6) | (y & 63);
    }
    if ((count == 2 && x < 0x800) || (count == 3 && x < 0x10000) ||
        (x >= 0xd800 && x <= 0xdfff) || x > 0x10ffff)
        fail(loc, "invalid Unicode code point");
    return x;
}
void encode(std::string& out, unsigned value, const Loc& loc) {
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        fail(loc, "invalid Unicode escape");
    if (value < 128) {
        out += static_cast<char>(value);
        return;
    }
    int n = value < 0x800 ? 1 : value < 0x10000 ? 2 : 3;
    out += static_cast<char>((0xff << (7 - n)) | (value >> (6 * n)));
    while (n--)
        out += static_cast<char>(128 | ((value >> (6 * n)) & 63));
}
int digit(unsigned char c) {
    if (std::isdigit(c))
        return c - '0';
    if (std::isalpha(c))
        return std::tolower(c) - 'a' + 10;
    return 99;
}

class Lexer {
    std::string_view text;
    size_t pos{};
    Loc loc;
    unsigned char peek(size_t n = 0) const {
        return pos + n >= text.size() ? 0 : text[pos+n];
    }
    unsigned char take() {
        if (pos == text.size())
            fail(loc, "unexpected end of file");
        unsigned char c = text[pos++];
        if (c == '\n') {
            loc.col = 1;
            ++loc.line;
        } else if ((c & 0xc0) != 0x80)
            ++loc.col;
        return c;
    }
    unsigned character() {
        if (peek() != '\\') {
            if (peek() < 128)
                return take();
            ++loc.col;
            return decode(text, pos, loc);
        }
        take();
        auto c = take();
        switch (c) {
        case 'n': return '\n';
        case 't': return '\t';
        case 'b': return '\b';
        case 'v': return '\v';
        case 'r': return '\r';
        case 'f': return '\f';
        case 'e': return 27;
        case 's': return ' ';
        case 'd': return 127;
        case '^': return take() & 31;
        case 'x': {
            unsigned value = 0;
            bool brace = peek() == '{';
            if (brace)
                take();
            int n = 0;
            while (digit(peek()) < 16 && (brace || n < 2)) {
                if (++n > 6)
                    fail(loc, "Unicode escape is too long");
                value = 16 * value + digit(take());
            }
            if (brace ? (!n || take() != '}') : n != 2)
                fail(loc, "invalid hexadecimal escape");
            return value;
        }
        default:
            if (digit(c) < 8) {
                unsigned value = digit(c);
                for (int i = 0; i < 2 && digit(peek()) < 8; ++i)
                    value = 8 * value + digit(take());
                return value;
            }
            if (c > 127)
                fail(loc, "expected an ASCII escape character");
            return c;
        }
    }
    Token number() {
        auto start = loc;
        std::string s;
        auto digits = [&](int base) {
            if (digit(peek()) >= base)
                fail(loc, "expected a digit");
            while (digit(peek()) < base) {
                s += take();
                if (peek() == '_') {
                    take();
                    if (digit(peek()) >= base)
                        fail(loc, "invalid numeric separator");
                }
            }
        };
        digits(10);
        if (peek() == '#') {
            if (s.size() > 2 || std::stoi(s) < 2 || std::stoi(s) > 36)
                fail(start, "integer base must be 2 through 36");
            int base = std::stoi(s);
            s.clear();
            take();
            digits(base);
            if (std::isalnum(peek()))
                fail(loc, "invalid digit for this base");
            return {TokenKind::Integer, mpz_class(s, base).get_str(), start};
        }
        if (peek() == '.' && std::isdigit(peek(1))) {
            s += take();
            digits(10);
            if (peek() == 'e' || peek() == 'E') {
                s += take();
                if (peek() == '+' || peek() == '-')
                    s += take();
                digits(10);
            }
            if (!std::isfinite(std::strtod(s.c_str(), nullptr)))
                fail(start, "float is out of range");
            return {TokenKind::Float, s, start};
        }
        return {TokenKind::Integer, mpz_class(s, 10).get_str(), start};
    }
    Token next() {
        while (pos != text.size()) {
            if (std::isspace(peek()))
                take();
            else if (peek() == '%') {
                while (pos != text.size() && peek() != '\n')
                    take();
            } else
                break;
        }
        if (pos == text.size())
            return {TokenKind::End, "<eof>", loc};
        Loc start = loc;
        auto c = peek();
        if (std::isdigit(c))
            return number();
        if (std::isalpha(c) || c == '_') {
            std::string s;
            while (std::isalnum(peek()) || peek() == '_' || peek() == '@')
                s += take();
            if (s.size() > 255)
                fail(start, "identifier is longer than 255 characters");
            return {std::islower(c) ? TokenKind::Atom : TokenKind::Var, s, start};
        }
        if (c == '$') {
            take();
            auto cp = character();
            if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
                fail(start, "invalid character literal");
            return {TokenKind::Integer, std::to_string(cp), start};
        }
        if (c == '\'' || c == '"') {
            take();
            std::string s;
            size_t count = 0;
            while (peek() != c) {
                if (pos == text.size())
                    fail(start, "unterminated quoted literal");
                encode(s, character(), start);
                ++count;
            }
            take();
            if (c == '\'' && count > 255)
                fail(start, "atom is longer than 255 characters");
            return {c == '"' ? TokenKind::String : TokenKind::Quoted, s, start};
        }
        for (std::string_view op : {"=:=", "=/=", "...", "->", "<-", "=>", ":=", "?=", "::", "==",
                                    "/=", "=<", ">=", "++", "--", "||", "<<", ">>", ".."}) {
            if (text.substr(pos).starts_with(op)) {
                for (size_t i = 0; i < op.size(); ++i)
                    take();
                return {TokenKind::Symbol, std::string(op), start};
            }
        }
        if (std::string_view("+-*/=<>!:|,.;()[]{}#?").find(c) == std::string_view::npos)
            fail(start, "unexpected character");
        return {TokenKind::Symbol, std::string(1, take()), start};
    }

public:
    Lexer(const std::string& path, std::string_view source) : text(source), loc{path} {
        if (text.starts_with("\xef\xbb\xbf"))
            pos = 3;
    }
    std::vector<Token> run() {
        std::vector<Token> tokens;
        do {
            tokens.push_back(next());
        } while (tokens.back().kind != TokenKind::End);
        return tokens;
    }
};
} // namespace

std::vector<Token> lex(const std::string& path, std::string_view source) {
    return Lexer(path, source).run();
}
std::vector<unsigned> codepoints(std::string_view text, const Loc& loc) {
    std::vector<unsigned> out;
    for (size_t i = 0; i < text.size();)
        out.push_back(decode(text, i, loc));
    return out;
}
} // namespace ebi
