#pragma once

#include "ebi/source.hpp"

#include <algorithm>
#include <compare>
#include <set>
#include <utility>
#include <vector>

namespace ebi::syntax {
inline int delimiter(const Token& t) {
    if (t.kind != TokenKind::Symbol)
        return 0;
    if (t.text == "(" || t.text == "[" || t.text == "{" || t.text == "<<")
        return 1;
    if (t.text == ")" || t.text == "]" || t.text == "}" || t.text == ">>")
        return -1;
    return 0;
}

// One definition can mix calls to maybe/1, ordinary atoms and blocks whose
// first item is parenthesized. Prefer the old grammar at the first position
// where two complete parses differ. Retrying a prefix invalidates all later
// choices, including the distinction between an argument list and one value.
class MaybeChoices {
public:
    enum class Kind { Value, Arguments, Maybe, Begin, Case, If, Receive, Try, Lambda, Arena };

private:
    struct Frame {
        Kind kind;
        size_t start;
        auto operator<=>(const Frame&) const = default;
        bool block() const { return kind != Kind::Value && kind != Kind::Arguments; }
    };
    using Path = std::vector<Frame>;
    struct Candidate {
        size_t at, earlier;
        Path path;
    };

    Path path;
    size_t open{}, fixed{}, blocks{};
    std::vector<Candidate> calls;
    std::set<size_t> forced;
    std::set<std::pair<size_t, Path>> tried;
    size_t ends{};
    std::vector<std::pair<size_t, size_t>> markers;

    // Compute a conservative upper bound, once and only after a failed parse.
    // Quoted atoms are not delimiters. Record projections use an internal dot.
    void countEnds(const std::vector<Token>& tokens, size_t start) {
        for (size_t i = start; i < tokens.size(); ++i) {
            const auto& t = tokens[i];
            if (t.kind == TokenKind::Symbol && t.text == "." &&
                !(i >= 2 && tokens[i - 2].kind == TokenKind::Symbol && tokens[i - 2].text == "#"))
                break;
            if (t.kind == TokenKind::Atom && t.text == "end")
                ++ends;
            if ((t.kind == TokenKind::Symbol &&
                 (t.text == "?=" || t.text == ":=" || t.text == "<-")) ||
                (t.kind == TokenKind::Atom && t.text == "else"))
                markers.emplace_back(i, ends);
        }
    }

    bool untried(Candidate& c) {
        // The fixed openers encountered in this parse and all earlier maybe
        // blocks need their own ends, even when they have already closed.
        if (fixed + c.earlier >= ends)
            return false;
        auto m = std::ranges::upper_bound(markers, c.at, {}, &std::pair<size_t, size_t>::first);
        size_t limit = m == markers.end() ? 0 : ends - m->second;
        // Beyond this nesting level both begin and maybe must close before
        // the next conditional or version binding. They accept the same
        // continuations up to that point. Do not explore every permutation.
        size_t level = 0;
        for (auto& f : c.path)
            if (f.block() && ++level > limit && f.kind == Kind::Begin)
                f.kind = Kind::Maybe;
        return tried.emplace(c.at, std::move(c.path)).second;
    }

public:
    // Keep the start of each non-sequence expression. A Map key and value
    // can reach the same token at the same depth with different continuations.
    class Scope {
        MaybeChoices& parser;

    public:
        Scope(MaybeChoices& p, Kind kind, const Loc& loc, size_t start = 0) : parser(p) {
            Frame f{kind, start};
            if (f.block()) {
                if (p.open >= 512)
                    fail(loc, "syntax nesting limit exceeded");
                ++p.open;
                if (kind == Kind::Maybe)
                    ++p.blocks;
                else
                    ++p.fixed;
            }
            p.path.push_back(f);
        }
        Scope(const Scope&) = delete;
        ~Scope() {
            if (parser.path.back().block())
                --parser.open;
            parser.path.pop_back();
        }
    };

    size_t openBlocks() const { return open; }
    bool selected(size_t pos) const { return forced.contains(pos); }
    void noteCall(size_t pos) { calls.push_back({pos, blocks, path}); }

    bool retry(const std::vector<Token>& tokens, size_t start, size_t pos) {
        if (calls.empty())
            return false;
        if (forced.empty())
            countEnds(tokens, start);
        // A call in a completed group cannot claim an end outside that group.
        int closed = 0;
        while (!calls.empty() && pos > start) {
            --pos;
            closed = std::max(0, closed - delimiter(tokens[pos]));
            auto& c = calls.back();
            if (pos != c.at)
                continue;
            if (!closed && untried(c)) {
                forced.erase(forced.lower_bound(pos), forced.end());
                forced.insert(pos);
                calls.clear();
                fixed = blocks = 0;
                return true;
            }
            calls.pop_back();
        }
        return false;
    }
};
} // namespace ebi::syntax
