#include "warpdb/warp_regex.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <mutex>
#if defined(__GNUC__) && !defined(__clang__) && !defined(__FTLC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#include <regex>
#if defined(__GNUC__) && !defined(__clang__) && !defined(__FTLC__)
#pragma GCC diagnostic pop
#endif
#include <string>
#include <unordered_map>
#include <vector>

namespace warpdb {

namespace {

constexpr uint32_t kMaxGroups = 16;
constexpr uint32_t kMaxSlots = (kMaxGroups + 1) * 2;
constexpr uint32_t kMaxNfaStates = 2048;

inline uint8_t ascii_lower(uint8_t c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c + ('a' - 'A')) : c;
}

inline uint8_t ascii_upper(uint8_t c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<uint8_t>(c - ('a' - 'A')) : c;
}

inline size_t utf8_char_len(const char* s, size_t pos, size_t len) noexcept {
    if (pos >= len) return 0;
    uint8_t c = static_cast<uint8_t>(s[pos]);
    if (c < 0x80u) return 1;
    size_t n = 1;
    if ((c & 0xE0u) == 0xC0u) n = 2;
    else if ((c & 0xF0u) == 0xE0u) n = 3;
    else if ((c & 0xF8u) == 0xF0u) n = 4;
    if (pos + n > len) return 1;
    for (size_t k = 1; k < n; ++k) {
        if ((static_cast<uint8_t>(s[pos + k]) & 0xC0u) != 0x80u) return 1;
    }
    return n;
}

struct CharClass {
    uint64_t bits[4] = {0, 0, 0, 0}; // 256-bit ASCII/byte bitmap
    bool negated = false;
    bool match_non_ascii = false; // true for negated ASCII classes (e.g. [^/]) and \D/\W/\S

    void set(uint8_t c) noexcept { bits[c >> 6] |= (1ULL << (c & 63u)); }
    void set_icase(uint8_t c, bool icase) noexcept {
        set(c);
        if (icase) {
            set(ascii_lower(c));
            set(ascii_upper(c));
        }
    }
    void set_range(uint8_t lo, uint8_t hi, bool icase) noexcept {
        for (uint32_t c = lo; c <= hi; ++c) set_icase(static_cast<uint8_t>(c), icase);
    }
    void add_digit() noexcept { set_range('0', '9', false); }
    void add_word() noexcept {
        set_range('0', '9', false);
        set_range('A', 'Z', false);
        set_range('a', 'z', false);
        set('_');
    }
    void add_space() noexcept {
        set(' '); set('\t'); set('\n'); set('\r'); set('\f'); set('\v');
    }
    void add_negated_digit() noexcept {
        for (uint32_t c = 0; c < 128; ++c) {
            if (c < '0' || c > '9') set(static_cast<uint8_t>(c));
        }
        match_non_ascii = true;
    }
    void add_negated_word() noexcept {
        for (uint32_t c = 0; c < 128; ++c) {
            bool w = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
            if (!w) set(static_cast<uint8_t>(c));
        }
        match_non_ascii = true;
    }
    void add_negated_space() noexcept {
        for (uint32_t c = 0; c < 128; ++c) {
            bool sp = (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v');
            if (!sp) set(static_cast<uint8_t>(c));
        }
        match_non_ascii = true;
    }
    void finalize_negation() noexcept {
        if (!negated) return;
        for (int i = 0; i < 2; ++i) bits[i] = ~bits[i];
        bits[2] = ~bits[2];
        bits[3] = ~bits[3];
        match_non_ascii = true;
    }
    inline bool matches_ascii(uint8_t c) const noexcept {
        return ((bits[c >> 6] >> (c & 63u)) & 1ULL) != 0ULL;
    }
};

enum class InstOp : uint8_t {
    Char,       // single byte c (or icase c_lo/c_hi)
    Any,        // '.' (any UTF-8 codepoint except '\n')
    Class,      // CharClass index in classes[]
    AnchorStart,// '^'
    AnchorEnd,  // '$'
    Split,      // epsilon branch: out1 (preferred), out2
    Jmp,        // unconditional epsilon jump to out1
    Save,       // record slot[arg] = pos, jump to out1
    Match       // accept
};

struct Inst {
    InstOp op = InstOp::Match;
    uint8_t ch = 0;
    uint8_t ch_alt = 0; // uppercase/lowercase twin when icase
    uint8_t pad = 0;
    int32_t arg = 0;    // class index or save slot
    int32_t out1 = -1;
    int32_t out2 = -1;
};

// AST for clean parsing + anchor/prefix analysis + bounded NFA emission
enum class NodeKind : uint8_t {
    Empty, Lit, Any, Class, AnchorStart, AnchorEnd, Concat, Alt, Repeat, Group
};

struct AstNode {
    CharClass cc;
    std::vector<std::unique_ptr<AstNode>> kids;
    uint32_t min_rep = 0;
    uint32_t max_rep = 0; // UINT32_MAX = unbounded
    int32_t group_id = -1; // -1 = non-capturing
    NodeKind kind = NodeKind::Empty;
    uint8_t ch = 0;
    bool greedy = true;
};

enum class ParseStatus : uint8_t { Ok, SyntaxError, FallbackStd };

struct Parser {
    std::string_view pat;
    size_t pos = 0;
    uint32_t next_group = 1;
    bool icase = false;
    ParseStatus status = ParseStatus::Ok;

    bool eof() const noexcept { return pos >= pat.size(); }
    char peek() const noexcept { return pos < pat.size() ? pat[pos] : '\0'; }

    std::unique_ptr<AstNode> parse_alt() {
        auto first = parse_concat();
        if (status != ParseStatus::Ok) return nullptr;
        if (eof() || peek() != '|') return first;
        auto node = std::make_unique<AstNode>();
        node->kind = NodeKind::Alt;
        node->kids.push_back(std::move(first));
        while (!eof() && peek() == '|') {
            ++pos;
            auto rhs = parse_concat();
            if (status != ParseStatus::Ok) return nullptr;
            node->kids.push_back(std::move(rhs));
        }
        return node;
    }

    std::unique_ptr<AstNode> parse_concat() {
        std::vector<std::unique_ptr<AstNode>> items;
        while (!eof() && peek() != '|' && peek() != ')') {
            auto atom = parse_quantified();
            if (status != ParseStatus::Ok) return nullptr;
            if (atom) items.push_back(std::move(atom));
        }
        if (items.empty()) {
            auto n = std::make_unique<AstNode>();
            n->kind = NodeKind::Empty;
            return n;
        }
        if (items.size() == 1) return std::move(items[0]);
        auto n = std::make_unique<AstNode>();
        n->kind = NodeKind::Concat;
        n->kids = std::move(items);
        return n;
    }

    std::unique_ptr<AstNode> parse_quantified() {
        auto atom = parse_atom();
        if (status != ParseStatus::Ok || !atom) return nullptr;
        while (!eof()) {
            char c = peek();
            uint32_t lo = 0, hi = 0;
            bool is_rep = false;
            if (c == '*') { lo = 0; hi = UINT32_MAX; ++pos; is_rep = true; }
            else if (c == '+') { lo = 1; hi = UINT32_MAX; ++pos; is_rep = true; }
            else if (c == '?') { lo = 0; hi = 1; ++pos; is_rep = true; }
            else if (c == '{') {
                size_t save = pos++;
                uint64_t a = 0, b = 0;
                bool has_a = false, has_comma = false, has_b = false;
                while (!eof() && pat[pos] >= '0' && pat[pos] <= '9') {
                    has_a = true;
                    a = std::min<uint64_t>(a * 10 + static_cast<uint64_t>(pat[pos] - '0'), 100000);
                    ++pos;
                }
                if (!eof() && pat[pos] == ',') {
                    has_comma = true;
                    ++pos;
                    while (!eof() && pat[pos] >= '0' && pat[pos] <= '9') {
                        has_b = true;
                        b = std::min<uint64_t>(b * 10 + static_cast<uint64_t>(pat[pos] - '0'), 100000);
                        ++pos;
                    }
                }
                if (has_a && !eof() && pat[pos] == '}') {
                    ++pos;
                    if (has_comma && has_b && b < a) {
                        status = ParseStatus::SyntaxError;
                        return nullptr;
                    }
                    if (a > 200 || (has_b && b > 200)) {
                        status = ParseStatus::FallbackStd;
                        return nullptr;
                    }
                    lo = static_cast<uint32_t>(a);
                    hi = has_comma ? (has_b ? static_cast<uint32_t>(b) : UINT32_MAX) : lo;
                    is_rep = true;
                } else {
                    pos = save;
                }
            }
            if (!is_rep) break;
            if (atom->kind == NodeKind::AnchorStart || atom->kind == NodeKind::AnchorEnd || atom->kind == NodeKind::Empty) {
                status = ParseStatus::FallbackStd;
                return nullptr;
            }
            bool greedy = true;
            if (!eof() && peek() == '?') {
                greedy = false;
                ++pos;
            } else if (!eof() && (peek() == '+' || peek() == '*')) {
                status = ParseStatus::FallbackStd;
                return nullptr;
            }
            auto r = std::make_unique<AstNode>();
            r->kind = NodeKind::Repeat;
            r->min_rep = lo;
            r->max_rep = hi;
            r->greedy = greedy;
            r->kids.push_back(std::move(atom));
            atom = std::move(r);
        }
        return atom;
    }

    std::unique_ptr<AstNode> parse_char_class() {
        ++pos; // consume '['
        if (eof()) { status = ParseStatus::SyntaxError; return nullptr; }
        CharClass cc;
        if (peek() == '^') { cc.negated = true; ++pos; }
        bool first = true;
        bool has_prev = false;
        uint8_t prev_ch = 0;

        auto read_cc_char = [&](uint8_t& out_c, bool& is_shorthand, char& sh_code) -> bool {
            if (eof()) { status = ParseStatus::SyntaxError; return false; }
            is_shorthand = false;
            char c = pat[pos++];
            if (c == '\\') {
                if (eof()) { status = ParseStatus::SyntaxError; return false; }
                char e = pat[pos++];
                switch (e) {
                    case 'd': case 'D': case 'w': case 'W': case 's': case 'S':
                        is_shorthand = true; sh_code = e; return true;
                    case 't': out_c = '\t'; return true;
                    case 'n': out_c = '\n'; return true;
                    case 'r': out_c = '\r'; return true;
                    case 'f': out_c = '\f'; return true;
                    case 'v': out_c = '\v'; return true;
                    case 'x': case 'u': case 'c':
                        status = ParseStatus::FallbackStd; return false;
                    default:
                        out_c = static_cast<uint8_t>(e); return true;
                }
            }
            if (c == '[' && !eof() && (pat[pos] == ':' || pat[pos] == '.' || pat[pos] == '=')) {
                status = ParseStatus::FallbackStd;
                return false;
            }
            if (static_cast<uint8_t>(c) >= 0x80u) {
                status = ParseStatus::FallbackStd;
                return false;
            }
            out_c = static_cast<uint8_t>(c);
            return true;
        };

        auto apply_shorthand = [&](char code) {
            if (code == 'd') cc.add_digit();
            else if (code == 'D') cc.add_negated_digit();
            else if (code == 'w') cc.add_word();
            else if (code == 'W') cc.add_negated_word();
            else if (code == 's') cc.add_space();
            else if (code == 'S') cc.add_negated_space();
        };

        while (!eof()) {
            if (!first && peek() == ']') {
                ++pos;
                cc.finalize_negation();
                auto n = std::make_unique<AstNode>();
                n->kind = NodeKind::Class;
                n->cc = cc;
                return n;
            }
            first = false;
            if (has_prev && peek() == '-' && pos + 1 < pat.size() && pat[pos + 1] != ']') {
                ++pos; // consume '-'
                uint8_t hi = 0;
                bool sh = false;
                char sc = 0;
                if (!read_cc_char(hi, sh, sc)) return nullptr;
                if (sh || hi < prev_ch) { status = ParseStatus::FallbackStd; return nullptr; }
                cc.set_range(prev_ch, hi, icase);
                has_prev = false;
                continue;
            }
            uint8_t ch = 0;
            bool sh = false;
            char sc = 0;
            if (!read_cc_char(ch, sh, sc)) return nullptr;
            if (sh) {
                apply_shorthand(sc);
                has_prev = false;
            } else {
                cc.set_icase(ch, icase);
                prev_ch = ch;
                has_prev = true;
            }
        }
        status = ParseStatus::SyntaxError;
        return nullptr;
    }

    std::unique_ptr<AstNode> parse_atom() {
        if (eof()) return nullptr;
        char c = peek();
        if (c == '*' || c == '+' || c == '?') {
            status = ParseStatus::SyntaxError;
            return nullptr;
        }
        if (c == '^') {
            ++pos;
            auto n = std::make_unique<AstNode>();
            n->kind = NodeKind::AnchorStart;
            return n;
        }
        if (c == '$') {
            ++pos;
            auto n = std::make_unique<AstNode>();
            n->kind = NodeKind::AnchorEnd;
            return n;
        }
        if (c == '.') {
            ++pos;
            auto n = std::make_unique<AstNode>();
            n->kind = NodeKind::Any;
            return n;
        }
        if (c == '[') return parse_char_class();
        if (c == '(') {
            ++pos;
            int32_t gid = -1;
            if (!eof() && peek() == '?') {
                if (pos + 1 < pat.size() && pat[pos + 1] == ':') {
                    pos += 2;
                    gid = -1;
                } else {
                    status = ParseStatus::FallbackStd;
                    return nullptr;
                }
            } else {
                if (next_group > kMaxGroups) {
                    status = ParseStatus::FallbackStd;
                    return nullptr;
                }
                gid = static_cast<int32_t>(next_group++);
            }
            auto body = parse_alt();
            if (status != ParseStatus::Ok) return nullptr;
            if (eof() || peek() != ')') {
                status = ParseStatus::SyntaxError;
                return nullptr;
            }
            ++pos;
            if (gid < 0) return body;
            auto g = std::make_unique<AstNode>();
            g->kind = NodeKind::Group;
            g->group_id = gid;
            g->kids.push_back(std::move(body));
            return g;
        }
        if (c == '\\') {
            ++pos;
            if (eof()) { status = ParseStatus::SyntaxError; return nullptr; }
            char e = pat[pos++];
            if (e >= '1' && e <= '9') { status = ParseStatus::FallbackStd; return nullptr; }
            if (e == 'b' || e == 'B' || e == 'x' || e == 'u' || e == 'c') {
                status = ParseStatus::FallbackStd;
                return nullptr;
            }
            if (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S') {
                auto n = std::make_unique<AstNode>();
                n->kind = NodeKind::Class;
                if (e == 'd') n->cc.add_digit();
                else if (e == 'D') n->cc.add_negated_digit();
                else if (e == 'w') n->cc.add_word();
                else if (e == 'W') n->cc.add_negated_word();
                else if (e == 's') n->cc.add_space();
                else if (e == 'S') n->cc.add_negated_space();
                return n;
            }
            uint8_t lit = static_cast<uint8_t>(e);
            if (e == 't') lit = '\t';
            else if (e == 'n') lit = '\n';
            else if (e == 'r') lit = '\r';
            else if (e == 'f') lit = '\f';
            else if (e == 'v') lit = '\v';
            auto n = std::make_unique<AstNode>();
            n->kind = NodeKind::Lit;
            n->ch = lit;
            return n;
        }
        if (static_cast<uint8_t>(c) >= 0x80u && icase) {
            status = ParseStatus::FallbackStd;
            return nullptr;
        }
        ++pos;
        auto n = std::make_unique<AstNode>();
        n->kind = NodeKind::Lit;
        n->ch = static_cast<uint8_t>(c);
        return n;
    }
};

struct Compiler {
    std::vector<Inst> insts;
    std::vector<CharClass> classes;
    bool icase = false;
    bool overflow = false;

    int32_t emit(Inst ins) {
        if (insts.size() >= kMaxNfaStates) {
            overflow = true;
            return -1;
        }
        int32_t idx = static_cast<int32_t>(insts.size());
        insts.push_back(ins);
        return idx;
    }

    // Compiles node sequentially; returns entry pc (with dangling out patched to next emitted pc).
    void compile_node(const AstNode& n) {
        if (overflow) return;
        switch (n.kind) {
            case NodeKind::Empty:
                return;
            case NodeKind::Lit: {
                Inst ins{};
                ins.op = InstOp::Char;
                ins.ch = icase ? ascii_lower(n.ch) : n.ch;
                ins.ch_alt = icase ? ascii_upper(n.ch) : n.ch;
                ins.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(ins);
                return;
            }
            case NodeKind::Any: {
                Inst ins{};
                ins.op = InstOp::Any;
                ins.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(ins);
                return;
            }
            case NodeKind::Class: {
                int32_t cid = static_cast<int32_t>(classes.size());
                classes.push_back(n.cc);
                Inst ins{};
                ins.op = InstOp::Class;
                ins.arg = cid;
                ins.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(ins);
                return;
            }
            case NodeKind::AnchorStart: {
                Inst ins{};
                ins.op = InstOp::AnchorStart;
                ins.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(ins);
                return;
            }
            case NodeKind::AnchorEnd: {
                Inst ins{};
                ins.op = InstOp::AnchorEnd;
                ins.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(ins);
                return;
            }
            case NodeKind::Concat: {
                for (const auto& k : n.kids) {
                    compile_node(*k);
                    if (overflow) return;
                }
                return;
            }
            case NodeKind::Group: {
                Inst s0{};
                s0.op = InstOp::Save;
                s0.arg = n.group_id * 2;
                s0.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(s0);
                if (overflow) return;
                compile_node(*n.kids[0]);
                if (overflow) return;
                Inst s1{};
                s1.op = InstOp::Save;
                s1.arg = n.group_id * 2 + 1;
                s1.out1 = static_cast<int32_t>(insts.size() + 1);
                emit(s1);
                return;
            }
            case NodeKind::Alt: {
                std::vector<int32_t> end_jmps;
                end_jmps.reserve(n.kids.size());
                for (size_t i = 0; i < n.kids.size(); ++i) {
                    bool last = (i + 1 == n.kids.size());
                    int32_t sp = -1;
                    if (!last) {
                        Inst s{};
                        s.op = InstOp::Split;
                        s.out1 = static_cast<int32_t>(insts.size() + 1);
                        sp = emit(s);
                        if (overflow) return;
                    }
                    compile_node(*n.kids[i]);
                    if (overflow) return;
                    if (!last) {
                        Inst j{};
                        j.op = InstOp::Jmp;
                        int32_t jpc = emit(j);
                        if (overflow) return;
                        end_jmps.push_back(jpc);
                        insts[static_cast<size_t>(sp)].out2 = static_cast<int32_t>(insts.size());
                    }
                }
                int32_t target = static_cast<int32_t>(insts.size());
                for (int32_t jpc : end_jmps) {
                    insts[static_cast<size_t>(jpc)].out1 = target;
                }
                return;
            }
            case NodeKind::Repeat: {
                const AstNode& body = *n.kids[0];
                // Emit min_rep mandatory copies
                for (uint32_t i = 0; i < n.min_rep; ++i) {
                    compile_node(body);
                    if (overflow) return;
                }
                if (n.max_rep == UINT32_MAX) {
                    // Emit body* (greedy or lazy)
                    int32_t sp = emit(Inst{InstOp::Split, 0, 0, 0, 0, -1, -1});
                    if (overflow) return;
                    int32_t body_pc = static_cast<int32_t>(insts.size());
                    compile_node(body);
                    if (overflow) return;
                    Inst j{};
                    j.op = InstOp::Jmp;
                    j.out1 = sp;
                    emit(j);
                    if (overflow) return;
                    int32_t after_pc = static_cast<int32_t>(insts.size());
                    if (n.greedy) {
                        insts[static_cast<size_t>(sp)].out1 = body_pc;
                        insts[static_cast<size_t>(sp)].out2 = after_pc;
                    } else {
                        insts[static_cast<size_t>(sp)].out1 = after_pc;
                        insts[static_cast<size_t>(sp)].out2 = body_pc;
                    }
                } else {
                    // Emit (max_rep - min_rep) optional copies
                    uint32_t opt = n.max_rep - n.min_rep;
                    for (uint32_t i = 0; i < opt; ++i) {
                        int32_t sp = emit(Inst{InstOp::Split, 0, 0, 0, 0, -1, -1});
                        if (overflow) return;
                        int32_t body_pc = static_cast<int32_t>(insts.size());
                        compile_node(body);
                        if (overflow) return;
                        int32_t after_pc = static_cast<int32_t>(insts.size());
                        if (n.greedy) {
                            insts[static_cast<size_t>(sp)].out1 = body_pc;
                            insts[static_cast<size_t>(sp)].out2 = after_pc;
                        } else {
                            insts[static_cast<size_t>(sp)].out1 = after_pc;
                            insts[static_cast<size_t>(sp)].out2 = body_pc;
                        }
                    }
                }
                return;
            }
        }
    }
};

void extract_anchor_and_prefix(const AstNode& n, bool& anchored_start, std::string& prefix) {
    anchored_start = false;
    prefix.clear();
    std::vector<const AstNode*> seq;
    auto flatten = [&](auto& self, const AstNode& cur) -> void {
        if (cur.kind == NodeKind::Concat) {
            for (const auto& k : cur.kids) self(self, *k);
        } else if (cur.kind == NodeKind::Group) {
            self(self, *cur.kids[0]);
        } else {
            seq.push_back(&cur);
        }
    };
    flatten(flatten, n);
    size_t idx = 0;
    while (idx < seq.size() && seq[idx]->kind == NodeKind::AnchorStart) {
        anchored_start = true;
        ++idx;
    }
    while (idx < seq.size() && seq[idx]->kind == NodeKind::Lit && prefix.size() < 64) {
        prefix.push_back(static_cast<char>(seq[idx]->ch));
        ++idx;
    }
}

struct PikeThread {
    int32_t pc = 0;
    int32_t slots[kMaxSlots];
};

struct PikeScratch {
    std::vector<PikeThread> cur;
    std::vector<PikeThread> nxt;
    std::vector<uint32_t> visited;
    uint32_t gen = 1;
    std::string repl_out;

    void prepare(size_t n_insts) {
        if (visited.size() < n_insts) visited.assign(n_insts, 0);
        if (gen >= 0xFFFFFF00U) {
            std::fill(visited.begin(), visited.end(), 0);
            gen = 1;
        }
    }
    uint32_t next_gen() {
        ++gen;
        if (gen >= 0xFFFFFF00U) {
            std::fill(visited.begin(), visited.end(), 0);
            gen = 1;
        }
        return gen;
    }
};

thread_local PikeScratch g_pike_scratch;

} // namespace

struct WarpRegexImpl {
    std::string req_prefix;
    std::string req_prefix_lo;
    std::vector<Inst> insts;
    std::vector<CharClass> classes;
    uint64_t bitset_start_mask = 0;
    uint64_t bitset_match_mask = 0;
    std::array<uint64_t, 64> eps_closure{};
    std::regex std_rx;
    uint32_t num_groups = 0;
    bool valid = false;
    bool use_std = false;
    bool icase = false;
    bool anchored_start = false;
    bool has_anchors = false;
    bool bitset_ok = false;

    bool prefix_matches_at(const char* s, size_t pos, size_t slen) const noexcept {
        if (req_prefix.empty()) return true;
        if (pos + req_prefix.size() > slen) return false;
        if (!icase) {
            return std::memcmp(s + pos, req_prefix.data(), req_prefix.size()) == 0;
        }
        for (size_t i = 0; i < req_prefix_lo.size(); ++i) {
            if (ascii_lower(static_cast<uint8_t>(s[pos + i])) != static_cast<uint8_t>(req_prefix_lo[i])) {
                return false;
            }
        }
        return true;
    }

    size_t find_prefix(const char* s, size_t start, size_t slen) const noexcept {
        if (req_prefix.empty()) return start;
        const size_t plen = req_prefix.size();
        if (start + plen > slen) return slen + 1;
        if (!icase) {
            uint8_t first = static_cast<uint8_t>(req_prefix[0]);
            const char* p = s + start;
            const char* end = s + slen - plen + 1;
            while (p < end) {
                const void* f = std::memchr(p, first, static_cast<size_t>(end - p));
                if (!f) return slen + 1;
                p = static_cast<const char*>(f);
                if (plen == 1 || std::memcmp(p + 1, req_prefix.data() + 1, plen - 1) == 0) {
                    return static_cast<size_t>(p - s);
                }
                ++p;
            }
            return slen + 1;
        }
        uint8_t f_lo = static_cast<uint8_t>(req_prefix_lo[0]);
        for (size_t i = start; i + plen <= slen; ++i) {
            if (ascii_lower(static_cast<uint8_t>(s[i])) == f_lo && prefix_matches_at(s, i, slen)) {
                return i;
            }
        }
        return slen + 1;
    }

    void build_bitset_tables() {
        if (insts.size() > 64 || has_anchors) return;
        for (const auto& ins : insts) {
            if (ins.op == InstOp::AnchorStart || ins.op == InstOp::AnchorEnd) return;
            // Keep bitset NFA strictly on single-byte safe transitions for pure-ASCII strings;
            // PikeVM handles multi-byte UTF-8 automatically.
        }
        const size_t n = insts.size();
        for (size_t i = 0; i < n; ++i) {
            uint64_t mask = 0;
            uint64_t stack[64];
            size_t sp = 0;
            stack[sp++] = i;
            while (sp > 0) {
                size_t pc = static_cast<size_t>(stack[--sp]);
                if (pc >= n) continue;
                uint64_t bit = 1ULL << pc;
                if (mask & bit) continue;
                mask |= bit;
                const auto& ins = insts[pc];
                if (ins.op == InstOp::Jmp || ins.op == InstOp::Save) {
                    if (ins.out1 >= 0) stack[sp++] = static_cast<size_t>(ins.out1);
                } else if (ins.op == InstOp::Split) {
                    if (ins.out1 >= 0) stack[sp++] = static_cast<size_t>(ins.out1);
                    if (ins.out2 >= 0) stack[sp++] = static_cast<size_t>(ins.out2);
                }
            }
            eps_closure[i] = mask;
        }
        bitset_start_mask = eps_closure[0];
        bitset_match_mask = 0;
        for (size_t i = 0; i < n; ++i) {
            if (insts[i].op == InstOp::Match) bitset_match_mask |= (1ULL << i);
        }
        bitset_ok = true;
    }

    [[maybe_unused]] bool search_bitset_ascii(const char* s, size_t slen) const noexcept {
        size_t start_pos = 0;
        if (anchored_start) {
            if (!prefix_matches_at(s, 0, slen)) return false;
        } else if (!req_prefix.empty()) {
            start_pos = find_prefix(s, 0, slen);
            if (start_pos > slen) return false;
        }
        uint64_t cur = bitset_start_mask;
        if (cur & bitset_match_mask) return true;
        for (size_t pos = start_pos; pos < slen; ++pos) {
            uint8_t c = static_cast<uint8_t>(s[pos]);
            uint64_t nxt = 0;
            uint64_t m = cur;
            while (m) {
                unsigned pc = static_cast<unsigned>(__builtin_ctzll(m));
                m &= (m - 1ULL);
                const Inst& ins = insts[pc];
                bool ok = false;
                if (ins.op == InstOp::Char) ok = (c == ins.ch || c == ins.ch_alt);
                else if (ins.op == InstOp::Any) ok = (c != '\n');
                else if (ins.op == InstOp::Class) ok = classes[static_cast<size_t>(ins.arg)].matches_ascii(c);
                if (ok && ins.out1 >= 0) {
                    nxt |= eps_closure[static_cast<size_t>(ins.out1)];
                }
            }
            if (!anchored_start) nxt |= bitset_start_mask;
            if (nxt & bitset_match_mask) return true;
            cur = nxt;
            if (cur == 0) {
                if (anchored_start) return false;
                if (!req_prefix.empty()) {
                    size_t jump = find_prefix(s, pos + 1, slen);
                    if (jump > slen) return false;
                    pos = jump - 1;
                    cur = bitset_start_mask;
                }
            }
        }
        return false;
    }

    void add_pike_thread(
        std::vector<PikeThread>& dst,
        PikeScratch& sc,
        uint32_t gen,
        int32_t pc,
        const int32_t* slots,
        uint32_t nslots,
        size_t pos,
        size_t slen) const {
        // Small recursive epsilon closure (preserves exact leftmost-first order)
        int32_t work_slots[kMaxSlots];
        std::memcpy(work_slots, slots, nslots * sizeof(int32_t));

        auto recurse = [&](auto& self, int32_t cur_pc) -> void {
            if (cur_pc < 0 || static_cast<size_t>(cur_pc) >= insts.size()) return;
            if (sc.visited[static_cast<size_t>(cur_pc)] == gen) return;
            sc.visited[static_cast<size_t>(cur_pc)] = gen;
            const Inst& ins = insts[static_cast<size_t>(cur_pc)];
            switch (ins.op) {
                case InstOp::Jmp:
                    self(self, ins.out1);
                    return;
                case InstOp::Split:
                    self(self, ins.out1);
                    self(self, ins.out2);
                    return;
                case InstOp::AnchorStart:
                    if (pos == 0) self(self, ins.out1);
                    return;
                case InstOp::AnchorEnd:
                    if (pos == slen) self(self, ins.out1);
                    return;
                case InstOp::Save: {
                    int32_t old_v = -1;
                    bool track = (ins.arg >= 0 && static_cast<uint32_t>(ins.arg) < nslots);
                    if (track) {
                        old_v = work_slots[ins.arg];
                        work_slots[ins.arg] = static_cast<int32_t>(pos);
                    }
                    self(self, ins.out1);
                    if (track) work_slots[ins.arg] = old_v;
                    return;
                }
                default: {
                    PikeThread th{};
                    th.pc = cur_pc;
                    std::memcpy(th.slots, work_slots, nslots * sizeof(int32_t));
                    dst.push_back(th);
                    return;
                }
            }
        };
        recurse(recurse, pc);
    }

    // Leftmost-first search starting at or after `search_from` (anchors still relative to `s[0..slen)`).
    bool pike_search(
        const char* s,
        size_t slen,
        size_t search_from,
        uint32_t nslots,
        int32_t* out_slots) const {
        if (anchored_start) {
            if (search_from > 0) return false;
            if (!prefix_matches_at(s, 0, slen)) return false;
        }
        size_t pos = search_from;
        if (!anchored_start && !req_prefix.empty()) {
            pos = find_prefix(s, search_from, slen);
            if (pos > slen) return false;
        }

        auto& sc = g_pike_scratch;
        sc.prepare(insts.size());
        sc.cur.clear();
        sc.nxt.clear();

        int32_t init_slots[kMaxSlots];
        for (uint32_t i = 0; i < nslots; ++i) init_slots[i] = -1;

        bool matched = false;
        int32_t best_slots[kMaxSlots];
        for (uint32_t i = 0; i < nslots; ++i) best_slots[i] = -1;

        uint32_t g0 = sc.next_gen();
        add_pike_thread(sc.cur, sc, g0, 0, init_slots, nslots, pos, slen);

        while (true) {
            // Scan cur in priority order; stop at first Match (discards lower-priority threads)
            size_t live_limit = sc.cur.size();
            for (size_t ti = 0; ti < sc.cur.size(); ++ti) {
                if (insts[static_cast<size_t>(sc.cur[ti].pc)].op == InstOp::Match) {
                    matched = true;
                    std::memcpy(best_slots, sc.cur[ti].slots, nslots * sizeof(int32_t));
                    live_limit = ti;
                    break;
                }
            }
            if (pos >= slen) break;
            if (matched && live_limit == 0) break;

            uint8_t c = static_cast<uint8_t>(s[pos]);
            size_t clen = (c < 0x80u) ? 1 : utf8_char_len(s, pos, slen);
            size_t next_pos = pos + clen;

            sc.nxt.clear();
            uint32_t gn = sc.next_gen();
            for (size_t ti = 0; ti < live_limit; ++ti) {
                const PikeThread& th = sc.cur[ti];
                const Inst& ins = insts[static_cast<size_t>(th.pc)];
                bool ok = false;
                if (ins.op == InstOp::Char) {
                    ok = (clen == 1 && (c == ins.ch || c == ins.ch_alt));
                } else if (ins.op == InstOp::Any) {
                    ok = !(clen == 1 && c == '\n');
                } else if (ins.op == InstOp::Class) {
                    const CharClass& cc = classes[static_cast<size_t>(ins.arg)];
                    ok = (clen == 1) ? cc.matches_ascii(c) : cc.match_non_ascii;
                }
                if (ok && ins.out1 >= 0) {
                    add_pike_thread(sc.nxt, sc, gn, ins.out1, th.slots, nslots, next_pos, slen);
                }
            }

            if (!matched && !anchored_start) {
                if (sc.nxt.empty() && !req_prefix.empty()) {
                    size_t jump = find_prefix(s, next_pos, slen);
                    if (jump > slen) break;
                    next_pos = jump;
                }
                add_pike_thread(sc.nxt, sc, gn, 0, init_slots, nslots, next_pos, slen);
            }

            sc.cur.swap(sc.nxt);
            pos = next_pos;
            if (sc.cur.empty()) break;
        }

        if (matched && out_slots) {
            std::memcpy(out_slots, best_slots, nslots * sizeof(int32_t));
        }
        return matched;
    }
};

WarpRegex::WarpRegex() : impl_(std::make_unique<WarpRegexImpl>()) {}
WarpRegex::~WarpRegex() = default;
WarpRegex::WarpRegex(WarpRegex&&) noexcept = default;
WarpRegex& WarpRegex::operator=(WarpRegex&&) noexcept = default;

std::shared_ptr<WarpRegex> WarpRegex::compile(std::string_view pattern, bool icase) {
    auto rx = std::make_shared<WarpRegex>();
    auto& d = *rx->impl_;

    std::string_view eff = pattern;
    if (eff.size() >= 4 && std::memcmp(eff.data(), "(?i)", 4) == 0) {
        icase = true;
        eff.remove_prefix(4);
    }
    d.icase = icase;

    Parser p{};
    p.pat = eff;
    p.pos = 0;
    p.next_group = 1;
    p.icase = icase;
    p.status = ParseStatus::Ok;
    auto root = p.parse_alt();
    if (p.status == ParseStatus::Ok && !p.eof()) {
        p.status = ParseStatus::SyntaxError;
    }

    if (p.status == ParseStatus::Ok && root) {
        Compiler c{};
        c.icase = icase;
        // Wrap in implicit group 0 save(0) ... save(1) -> Match
        c.emit(Inst{InstOp::Save, 0, 0, 0, 0, 1, -1});
        c.compile_node(*root);
        if (!c.overflow) {
            c.emit(Inst{InstOp::Save, 0, 0, 0, 1, static_cast<int32_t>(c.insts.size() + 1), -1});
            c.emit(Inst{InstOp::Match, 0, 0, 0, 0, -1, -1});
        }
        if (!c.overflow) {
            d.insts = std::move(c.insts);
            d.classes = std::move(c.classes);
            d.num_groups = p.next_group - 1;
            extract_anchor_and_prefix(*root, d.anchored_start, d.req_prefix);
            d.req_prefix_lo = d.req_prefix;
            for (char& ch : d.req_prefix_lo) ch = static_cast<char>(ascii_lower(static_cast<uint8_t>(ch)));
            for (const auto& ins : d.insts) {
                if (ins.op == InstOp::AnchorStart || ins.op == InstOp::AnchorEnd) {
                    d.has_anchors = true;
                    break;
                }
            }
            d.build_bitset_tables();
            d.valid = true;
            d.use_std = false;
            return rx;
        }
    }

    if (p.status == ParseStatus::SyntaxError) {
        // Still confirm with std::regex in case ECMAScript accepts an edge-case token
    }

#if defined(__GNUC__) && !defined(__clang__) && !defined(__FTLC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
    try {
        auto flags = std::regex::ECMAScript;
        if (icase) flags |= std::regex::icase;
        d.std_rx.assign(eff.data(), eff.size(), flags);
        d.valid = true;
        d.use_std = true;
    } catch (const std::regex_error&) {
        d.valid = false;
        d.use_std = false;
    }
#if defined(__GNUC__) && !defined(__clang__) && !defined(__FTLC__)
#pragma GCC diagnostic pop
#endif
    return rx;
}

bool WarpRegex::valid() const noexcept { return impl_ && impl_->valid; }
bool WarpRegex::using_std_fallback() const noexcept { return impl_ && impl_->use_std; }
uint32_t WarpRegex::num_groups() const noexcept { return impl_ ? impl_->num_groups : 0; }

bool WarpRegex::search(const char* s, size_t slen) const {
    if (!impl_ || !impl_->valid) return false;
    if (impl_->use_std) {
        return std::regex_search(s, s + slen, impl_->std_rx);
    }
    if (impl_->bitset_ok) {
        bool ascii = true;
        for (size_t i = 0; i < slen; ++i) {
            if (static_cast<uint8_t>(s[i]) >= 0x80u) { ascii = false; break; }
        }
        if (ascii) return impl_->search_bitset_ascii(s, slen);
    }
    return impl_->pike_search(s, slen, 0, 2, nullptr);
}

int64_t WarpRegex::count(const char* s, size_t slen) const {
    if (!impl_ || !impl_->valid) return 0;
    if (impl_->use_std) {
        int64_t cnt = 0;
        std::cmatch m;
        const char* cur = s;
        const char* se = s + slen;
        while (cur <= se && std::regex_search(cur, se, m, impl_->std_rx)) {
            ++cnt;
            const char* nxt = m[0].second;
            if (nxt == cur) {
                if (cur == se) break;
                ++cur;
            } else {
                cur = nxt;
            }
        }
        return cnt;
    }
    int64_t cnt = 0;
    size_t cur = 0;
    int32_t slots[2];
    while (cur <= slen && impl_->pike_search(s, slen, cur, 2, slots)) {
        ++cnt;
        size_t m1 = static_cast<size_t>(slots[1]);
        if (m1 <= cur) {
            if (cur >= slen) break;
            cur += utf8_char_len(s, cur, slen);
        } else {
            cur = m1;
        }
        if (impl_->anchored_start) break;
    }
    return cnt;
}

bool WarpRegex::extract(
    const char* s,
    size_t slen,
    int32_t group_idx,
    const char*& out_ptr,
    size_t& out_len) const {
    out_ptr = nullptr;
    out_len = 0;
    if (!impl_ || !impl_->valid || group_idx < 0) return false;
    if (impl_->use_std) {
        std::cmatch m;
        if (!std::regex_search(s, s + slen, m, impl_->std_rx)) return false;
        if (static_cast<size_t>(group_idx) >= m.size() || !m[static_cast<size_t>(group_idx)].matched) return false;
        auto sub = m[static_cast<size_t>(group_idx)];
        out_ptr = sub.first;
        out_len = static_cast<size_t>(sub.second - sub.first);
        return true;
    }
    if (static_cast<uint32_t>(group_idx) > impl_->num_groups) return false;
    uint32_t nslots = (impl_->num_groups + 1) * 2;
    int32_t slots[kMaxSlots];
    if (!impl_->pike_search(s, slen, 0, nslots, slots)) return false;
    uint32_t si = static_cast<uint32_t>(group_idx) * 2;
    if (slots[si] < 0 || slots[si + 1] < slots[si]) return false;
    out_ptr = s + slots[si];
    out_len = static_cast<size_t>(slots[si + 1] - slots[si]);
    return true;
}

int32_t WarpRegex::replace(
    const char* s,
    size_t slen,
    const char* repl,
    size_t rlen,
    bool global_flag,
    const char*& out_ptr,
    size_t& out_len) const {
    if (!impl_ || !impl_->valid) return -1;
    auto& out = g_pike_scratch.repl_out;
    if (impl_->use_std) {
        std::string ss(s, slen);
        std::string rep(repl, rlen);
        auto flags = global_flag ? std::regex_constants::match_default : std::regex_constants::format_first_only;
        out = std::regex_replace(ss, impl_->std_rx, rep, flags);
        out_ptr = out.data();
        out_len = out.size();
        return 1;
    }
    const bool has_backref = (std::memchr(repl, '$', rlen) != nullptr);
    const uint32_t nslots = has_backref ? ((impl_->num_groups + 1) * 2) : 2u;
    int32_t slots[kMaxSlots];
    if (!impl_->pike_search(s, slen, 0, nslots, slots)) {
        out_ptr = s;
        out_len = slen;
        return 0;
    }
    out.clear();
    out.reserve(slen + rlen + 16);

    auto append_repl = [&]() {
        const char* p = repl;
        const char* end = repl + rlen;
        while (p < end) {
            const void* dol = std::memchr(p, '$', static_cast<size_t>(end - p));
            if (!dol) {
                out.append(p, static_cast<size_t>(end - p));
                break;
            }
            const char* dp = static_cast<const char*>(dol);
            if (dp > p) out.append(p, static_cast<size_t>(dp - p));
            if (dp + 1 >= end) {
                out.push_back('$');
                break;
            }
            char nx = dp[1];
            if (nx == '$') {
                out.push_back('$');
                p = dp + 2;
            } else if (nx == '&' || nx == '0') {
                if (nslots >= 2 && slots[0] >= 0 && slots[1] >= slots[0]) {
                    out.append(s + slots[0], static_cast<size_t>(slots[1] - slots[0]));
                }
                p = dp + 2;
            } else if (nx >= '1' && nx <= '9') {
                uint32_t g = static_cast<uint32_t>(nx - '0');
                uint32_t si = g * 2;
                if (si + 1 < nslots && slots[si] >= 0 && slots[si + 1] >= slots[si]) {
                    out.append(s + slots[si], static_cast<size_t>(slots[si + 1] - slots[si]));
                }
                p = dp + 2;
            } else {
                out.push_back('$');
                p = dp + 1;
            }
        }
    };

    size_t m0 = static_cast<size_t>(slots[0]);
    size_t m1 = static_cast<size_t>(slots[1]);
    if (m0 > 0) out.append(s, m0);
    if (has_backref) append_repl();
    else if (rlen > 0) out.append(repl, rlen);

    if (!global_flag || impl_->anchored_start) {
        if (m1 < slen) out.append(s + m1, slen - m1);
        out_ptr = out.data();
        out_len = out.size();
        return 1;
    }

    size_t last_end = m1;
    size_t cur = m1;
    if (m1 == m0) {
        if (cur < slen) {
            size_t step = utf8_char_len(s, cur, slen);
            out.append(s + cur, step);
            cur += step;
            last_end = cur;
        } else {
            out_ptr = out.data();
            out_len = out.size();
            return 1;
        }
    }
    while (cur <= slen && impl_->pike_search(s, slen, cur, nslots, slots)) {
        size_t nm0 = static_cast<size_t>(slots[0]);
        size_t nm1 = static_cast<size_t>(slots[1]);
        if (nm0 > last_end) out.append(s + last_end, nm0 - last_end);
        if (has_backref) append_repl();
        else if (rlen > 0) out.append(repl, rlen);
        last_end = nm1;
        if (nm1 == nm0) {
            if (nm1 >= slen) break;
            size_t step = utf8_char_len(s, nm1, slen);
            out.append(s + nm1, step);
            cur = nm1 + step;
            last_end = cur;
        } else {
            cur = nm1;
        }
    }
    if (last_end < slen) out.append(s + last_end, slen - last_end);
    out_ptr = out.data();
    out_len = out.size();
    return 1;
}

namespace {
std::mutex g_rx_cache_mu;
// Process-wide immutable regex store (never invalidated while alive so raw pointers
// cached in per-kernel statics stay valid across the process lifetime).
std::unordered_map<std::string, std::shared_ptr<WarpRegex>> g_rx_cache;
} // namespace

const WarpRegex* warpdb_regex_get_or_compile(const char* pat, size_t plen, bool icase) {
    std::string key;
    key.reserve(plen + 2);
    key.push_back(icase ? 'I' : 'S');
    key.push_back(':');
    if (pat && plen > 0) key.append(pat, plen);
    {
        std::lock_guard<std::mutex> lk(g_rx_cache_mu);
        auto it = g_rx_cache.find(key);
        if (it != g_rx_cache.end()) return it->second.get();
    }
    auto compiled = WarpRegex::compile(std::string_view(pat ? pat : "", plen), icase);
    std::lock_guard<std::mutex> lk(g_rx_cache_mu);
    auto [it, inserted] = g_rx_cache.emplace(std::move(key), std::move(compiled));
    return it->second.get();
}

} // namespace warpdb

#if defined(__GNUC__) || defined(__clang__)
#define WARPDB_RX_CB_VIS __attribute__((visibility("default")))
#else
#define WARPDB_RX_CB_VIS
#endif

extern "C" void warpdb_jit_set_error_cb(void* out_handle, const char* msg);

extern "C" WARPDB_RX_CB_VIS const void* warpdb_jit_regex_acquire_cb(const char* pat, size_t plen, int32_t icase, void* out_handle) {
    const warpdb::WarpRegex* rx = warpdb::warpdb_regex_get_or_compile(pat, plen, icase != 0);
    if (!rx || !rx->valid()) {
        if (out_handle) warpdb_jit_set_error_cb(out_handle, "warpdb: invalid regular expression");
        return nullptr;
    }
    return static_cast<const void*>(rx);
}

extern "C" WARPDB_RX_CB_VIS const void* warpdb_jit_regex_acquire_dyn_cb(const char* pat, size_t plen, void* out_handle) {
    thread_local std::unordered_map<std::string, std::shared_ptr<warpdb::WarpRegex>> tl_cache;
    std::string key(pat ? pat : "", plen);
    auto it = tl_cache.find(key);
    if (it != tl_cache.end()) {
        if (!it->second || !it->second->valid()) {
            if (out_handle) warpdb_jit_set_error_cb(out_handle, "warpdb: invalid regular expression");
            return nullptr;
        }
        return static_cast<const void*>(it->second.get());
    }
    if (tl_cache.size() >= 64) tl_cache.clear();
    auto compiled = warpdb::WarpRegex::compile(key, false);
    auto [ins, _] = tl_cache.emplace(std::move(key), std::move(compiled));
    if (!ins->second || !ins->second->valid()) {
        if (out_handle) warpdb_jit_set_error_cb(out_handle, "warpdb: invalid regular expression");
        return nullptr;
    }
    return static_cast<const void*>(ins->second.get());
}

extern "C" WARPDB_RX_CB_VIS uint8_t warpdb_jit_regex_match_cb(const void* rx, const char* s, size_t slen) {
    if (!rx) return 0u;
    return static_cast<const warpdb::WarpRegex*>(rx)->search(s ? s : "", slen) ? 1u : 0u;
}

extern "C" WARPDB_RX_CB_VIS int64_t warpdb_jit_regex_count_cb(const void* rx, const char* s, size_t slen) {
    if (!rx) return 0;
    return static_cast<const warpdb::WarpRegex*>(rx)->count(s ? s : "", slen);
}

extern "C" WARPDB_RX_CB_VIS int32_t warpdb_jit_regex_extract_cb(
    const void* rx,
    const char* s,
    size_t slen,
    int32_t group_idx,
    const char** out_ptr,
    size_t* out_len) {
    if (!rx || !out_ptr || !out_len) return 0;
    const char* p = nullptr;
    size_t n = 0;
    if (!static_cast<const warpdb::WarpRegex*>(rx)->extract(s ? s : "", slen, group_idx, p, n)) {
        *out_ptr = nullptr;
        *out_len = 0;
        return 0;
    }
    *out_ptr = p;
    *out_len = n;
    return 1;
}

extern "C" WARPDB_RX_CB_VIS int32_t warpdb_jit_regex_replace_cb(
    const void* rx,
    const char* s,
    size_t slen,
    const char* repl,
    size_t rlen,
    int32_t global_flag,
    const char** out_ptr,
    size_t* out_len) {
    if (!rx || !out_ptr || !out_len) return -1;
    const char* p = nullptr;
    size_t n = 0;
    int32_t rc = static_cast<const warpdb::WarpRegex*>(rx)->replace(
        s ? s : "", slen, repl ? repl : "", rlen, global_flag != 0, p, n);
    *out_ptr = p;
    *out_len = n;
    return rc;
}
