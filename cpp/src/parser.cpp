#include "warpdb/parser.hpp"

#include <cctype>
#include <cstdlib>
#include <stdexcept>
#include <vector>

#include "warpdb/types.hpp"

namespace warpdb {

namespace {

enum class TokKind {
    Eof,
    Ident,
    QuotedIdent,
    IntLit,
    FloatLit,
    StrLit,
    DollarBody, // $$ ... $$
    Param,      // $1, $2
    LParen,
    RParen,
    Comma,
    Dot,
    Semicolon,
    Star,
    Plus,
    Minus,
    Slash,
    Percent,
    Eq,
    Neq,
    Lt,
    Le,
    Gt,
    Ge,
    Concat,     // ||
    DoubleColon,// ::
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;
    std::string upper;
    int line = 1;
    int col = 1;
};

class Lexer {
public:
    explicit Lexer(std::string_view src) : s_(src) {}

    std::vector<Token> tokenize() {
        std::vector<Token> toks;
        while (pos_ < s_.size()) {
            skip_ws_and_comments();
            if (pos_ >= s_.size()) break;
            int ln = line_, cl = col_;
            char c = s_[pos_];

            if (c == '(') { adv(); toks.push_back({TokKind::LParen, "(", "(", ln, cl}); continue; }
            if (c == ')') { adv(); toks.push_back({TokKind::RParen, ")", ")", ln, cl}); continue; }
            if (c == ',') { adv(); toks.push_back({TokKind::Comma, ",", ",", ln, cl}); continue; }
            if (c == '.') { adv(); toks.push_back({TokKind::Dot, ".", ".", ln, cl}); continue; }
            if (c == ';') { adv(); toks.push_back({TokKind::Semicolon, ";", ";", ln, cl}); continue; }
            if (c == '*') { adv(); toks.push_back({TokKind::Star, "*", "*", ln, cl}); continue; }
            if (c == '+') { adv(); toks.push_back({TokKind::Plus, "+", "+", ln, cl}); continue; }
            if (c == '-') { adv(); toks.push_back({TokKind::Minus, "-", "-", ln, cl}); continue; }
            if (c == '/') { adv(); toks.push_back({TokKind::Slash, "/", "/", ln, cl}); continue; }
            if (c == '%') { adv(); toks.push_back({TokKind::Percent, "%", "%", ln, cl}); continue; }
            if (c == '=') { adv(); toks.push_back({TokKind::Eq, "=", "=", ln, cl}); continue; }
            if (c == '!' && peek(1) == '=') { adv(); adv(); toks.push_back({TokKind::Neq, "!=", "!=", ln, cl}); continue; }
            if (c == '<') {
                if (peek(1) == '=') { adv(); adv(); toks.push_back({TokKind::Le, "<=", "<=", ln, cl}); continue; }
                if (peek(1) == '>') { adv(); adv(); toks.push_back({TokKind::Neq, "<>", "<>", ln, cl}); continue; }
                adv(); toks.push_back({TokKind::Lt, "<", "<", ln, cl}); continue;
            }
            if (c == '>') {
                if (peek(1) == '=') { adv(); adv(); toks.push_back({TokKind::Ge, ">=", ">=", ln, cl}); continue; }
                adv(); toks.push_back({TokKind::Gt, ">", ">", ln, cl}); continue;
            }
            if (c == '|' && peek(1) == '|') { adv(); adv(); toks.push_back({TokKind::Concat, "||", "||", ln, cl}); continue; }
            if (c == ':' && peek(1) == ':') { adv(); adv(); toks.push_back({TokKind::DoubleColon, "::", "::", ln, cl}); continue; }

            if (c == '$') {
                if (peek(1) == '$') {
                    adv(); adv();
                    size_t start = pos_;
                    while (pos_ + 1 < s_.size() && !(s_[pos_] == '$' && s_[pos_ + 1] == '$')) adv();
                    if (pos_ + 1 >= s_.size()) err(ln, cl, "Unterminated $$ ... $$ body");
                    std::string body(s_.substr(start, pos_ - start));
                    adv(); adv();
                    toks.push_back({TokKind::DollarBody, body, body, ln, cl});
                    continue;
                }
                if (std::isdigit(static_cast<unsigned char>(peek(1)))) {
                    adv();
                    std::string num;
                    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) num.push_back(adv());
                    toks.push_back({TokKind::Param, num, num, ln, cl});
                    continue;
                }
            }

            if (c == '\'') {
                adv();
                std::string str;
                while (pos_ < s_.size()) {
                    char ch = adv();
                    if (ch == '\'') {
                        if (pos_ < s_.size() && s_[pos_] == '\'') { str.push_back(adv()); continue; }
                        break;
                    }
                    str.push_back(ch);
                }
                toks.push_back({TokKind::StrLit, str, str, ln, cl});
                continue;
            }

            if (c == '"') {
                adv();
                std::string id;
                while (pos_ < s_.size()) {
                    char ch = adv();
                    if (ch == '"') {
                        if (pos_ < s_.size() && s_[pos_] == '"') { id.push_back(adv()); continue; }
                        break;
                    }
                    id.push_back(ch);
                }
                toks.push_back({TokKind::QuotedIdent, id, to_upper(id), ln, cl});
                continue;
            }

            if (std::isdigit(static_cast<unsigned char>(c))) {
                std::string num;
                bool is_flt = false;
                while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) num.push_back(adv());
                if (pos_ < s_.size() && s_[pos_] == '.' && std::isdigit(static_cast<unsigned char>(peek(1)))) {
                    is_flt = true;
                    num.push_back(adv());
                    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) num.push_back(adv());
                }
                if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
                    is_flt = true;
                    num.push_back(adv());
                    if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) num.push_back(adv());
                    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) num.push_back(adv());
                }
                toks.push_back({is_flt ? TokKind::FloatLit : TokKind::IntLit, num, num, ln, cl});
                continue;
            }

            if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                std::string id;
                while (pos_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '_')) {
                    id.push_back(adv());
                }
                toks.push_back({TokKind::Ident, id, to_upper(id), ln, cl});
                continue;
            }

            err(ln, cl, std::string("Unexpected character in SQL: '") + c + "'");
        }
        toks.push_back({TokKind::Eof, "", "", line_, col_});
        return toks;
    }

private:
    std::string_view s_;
    size_t pos_ = 0;
    int line_ = 1;
    int col_ = 1;

    char peek(size_t off = 0) const { return (pos_ + off < s_.size()) ? s_[pos_ + off] : '\0'; }
    char adv() {
        char c = s_[pos_++];
        if (c == '\n') { ++line_; col_ = 1; } else { ++col_; }
        return c;
    }
    void skip_ws_and_comments() {
        for (;;) {
            while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) adv();
            if (peek(0) == '-' && peek(1) == '-') {
                while (pos_ < s_.size() && s_[pos_] != '\n') adv();
                continue;
            }
            if (peek(0) == '/' && peek(1) == '*') {
                adv(); adv();
                while (pos_ + 1 < s_.size() && !(s_[pos_] == '*' && s_[pos_ + 1] == '/')) adv();
                if (pos_ + 1 < s_.size()) { adv(); adv(); }
                continue;
            }
            break;
        }
    }
    [[noreturn]] static void err(int ln, int cl, const std::string& msg) {
        throw std::runtime_error("SQL syntax error at " + std::to_string(ln) + ":" + std::to_string(cl) + ": " + msg);
    }
};

class Parser {
public:
    explicit Parser(std::vector<Token> toks, std::string_view raw_sql = "") : toks_(std::move(toks)), raw_sql_(raw_sql) {}

    ParsedStmt parse_stmt() {
        ParsedStmt out;
        if (match_kw("EXPLAIN")) {
            if (match_kw("ANALYZE")) out.kind = ParsedStmt::Kind::ExplainAnalyze;
            else out.kind = ParsedStmt::Kind::Explain;
            out.query = parse_query();
            match(TokKind::Semicolon);
            expect(TokKind::Eof);
            return out;
        }
        if (check_kw("SHOW")) {
            next();
            expect_kw("TABLES");
            out.kind = ParsedStmt::Kind::ShowTables;
            match(TokKind::Semicolon);
            expect(TokKind::Eof);
            return out;
        }
        if (check_kw("DESCRIBE") || check_kw("DESC")) {
            next();
            out.kind = ParsedStmt::Kind::DescribeTable;
            out.target_name = parse_ident_name();
            match(TokKind::Semicolon);
            expect(TokKind::Eof);
            return out;
        }
        if (check_kw("DROP")) {
            next();
            if (match_kw("TABLE")) out.kind = ParsedStmt::Kind::DropTable;
            else if (match_kw("VIEW")) out.kind = ParsedStmt::Kind::DropView;
            else err("Expected TABLE or VIEW after DROP");
            if (match_kw("IF")) { expect_kw("EXISTS"); out.if_exists_or_not_exists = true; }
            out.target_name = parse_ident_name();
            match(TokKind::Semicolon);
            expect(TokKind::Eof);
            return out;
        }
        if (check_kw("COPY")) {
            out.kind = ParsedStmt::Kind::CopyTo;
            out.copy_to = parse_copy_to();
            match(TokKind::Semicolon);
            expect(TokKind::Eof);
            return out;
        }
        if (check_kw("CREATE")) {
            size_t save = i_;
            next();
            bool repl = false;
            bool temp = false;
            if (match_kw("OR")) { expect_kw("REPLACE"); repl = true; }
            if (match_kw("TEMP") || match_kw("TEMPORARY")) temp = true;
            if (check_kw("FUNCTION")) {
                i_ = save;
                out.kind = ParsedStmt::Kind::CreateUdf;
                out.udf = parse_create_udf();
                match(TokKind::Semicolon);
                expect(TokKind::Eof);
                return out;
            }
            if (match_kw("TABLE")) {
                out.kind = ParsedStmt::Kind::CreateTableAs;
                out.replace = repl;
                out.temporary = temp;
                if (match_kw("IF")) { expect_kw("NOT"); expect_kw("EXISTS"); out.if_exists_or_not_exists = true; }
                out.target_name = parse_ident_name();
                expect_kw("AS");
                out.query = parse_query();
                match(TokKind::Semicolon);
                expect(TokKind::Eof);
                return out;
            }
            if (match_kw("VIEW")) {
                out.kind = ParsedStmt::Kind::CreateView;
                out.replace = repl;
                out.temporary = temp;
                if (match_kw("IF")) { expect_kw("NOT"); expect_kw("EXISTS"); out.if_exists_or_not_exists = true; }
                out.target_name = parse_ident_name();
                expect_kw("AS");
                // Capture query AST and raw SQL slice after AS for persistent views
                size_t as_pos = raw_sql_.find(" AS ");
                if (as_pos == std::string_view::npos) as_pos = raw_sql_.find(" as ");
                if (as_pos == std::string_view::npos) as_pos = raw_sql_.find("\nAS ");
                if (as_pos != std::string_view::npos) {
                    std::string vs(raw_sql_.substr(as_pos + 4));
                    while (!vs.empty() && (vs.back() == ';' || std::isspace(static_cast<unsigned char>(vs.back())))) vs.pop_back();
                    out.view_sql = vs;
                }
                out.query = parse_query();
                match(TokKind::Semicolon);
                expect(TokKind::Eof);
                return out;
            }
            err("Expected FUNCTION, TABLE, or VIEW after CREATE");
        }
        out.kind = ParsedStmt::Kind::Query;
        out.query = parse_query();
        match(TokKind::Semicolon);
        expect(TokKind::Eof);
        return out;
    }

private:
    std::vector<Token> toks_;
    std::string_view raw_sql_;
    size_t i_ = 0;

    const Token& cur(size_t off = 0) const {
        return (i_ + off < toks_.size()) ? toks_[i_ + off] : toks_.back();
    }
    const Token& next() { return toks_[i_ < toks_.size() - 1 ? i_++ : i_]; }
    bool check(TokKind k) const { return cur().kind == k; }
    bool match(TokKind k) { if (check(k)) { next(); return true; } return false; }
    bool check_kw(const char* kw, size_t off = 0) const {
        const auto& t = cur(off);
        return t.kind == TokKind::Ident && t.upper == kw;
    }
    bool match_kw(const char* kw) {
        if (check_kw(kw)) { next(); return true; }
        return false;
    }
    void expect(TokKind k, const char* what = nullptr) {
        if (!match(k)) {
            err(what ? std::string("Expected ") + what : "Unexpected token '" + cur().text + "'");
        }
    }
    void expect_kw(const char* kw) {
        if (!match_kw(kw)) err(std::string("Expected keyword ") + kw + ", got '" + cur().text + "'");
    }
    [[noreturn]] void err(const std::string& msg) const {
        throw std::runtime_error("SQL syntax error at " + std::to_string(cur().line) + ":" + std::to_string(cur().col) + ": " + msg);
    }

    static bool is_clause_keyword(const std::string& u) {
        return u == "FROM" || u == "WHERE" || u == "GROUP" || u == "HAVING" || u == "ORDER" ||
               u == "LIMIT" || u == "OFFSET" || u == "JOIN" || u == "INNER" || u == "LEFT" ||
               u == "RIGHT" || u == "FULL" || u == "SEMI" || u == "ANTI" || u == "CROSS" ||
               u == "ASOF" || u == "ON" || u == "UNION" || u == "INTERSECT" || u == "EXCEPT" ||
               u == "SET" || u == "VALUES" || u == "INTO" || u == "WHEN" || u == "THEN" ||
               u == "ELSE" || u == "END" || u == "OVER" || u == "PARTITION" || u == "ROWS" ||
               u == "RANGE" || u == "BETWEEN" || u == "AND" || u == "OR" || u == "ASC" || u == "DESC" ||
               u == "NULLS";
    }

    std::string parse_ident_name() {
        if (check(TokKind::Ident) || check(TokKind::QuotedIdent)) return next().text;
        err("Expected identifier, got '" + cur().text + "'");
    }

    std::string parse_optional_alias() {
        if (match_kw("AS")) return parse_ident_name();
        if (check(TokKind::QuotedIdent)) return next().text;
        if (check(TokKind::Ident) && !is_clause_keyword(cur().upper)) return next().text;
        return "";
    }

    std::string parse_type_name(int32_t* out_prec = nullptr, int32_t* out_scale = nullptr) {
        std::string t = parse_ident_name();
        std::string u = to_upper(t);
        if (u == "DOUBLE" && match_kw("PRECISION")) return "DOUBLE";
        if (u == "TIMESTAMP") {
            if (check_kw("WITH") && check_kw("TIME", 1) && check_kw("ZONE", 2)) {
                next(); next(); next();
                return "TIMESTAMPTZ";
            }
            if (check_kw("WITHOUT") && check_kw("TIME", 1) && check_kw("ZONE", 2)) {
                next(); next(); next();
                return "TIMESTAMP";
            }
        }
        if (match(TokKind::LParen)) {
            if ((u == "DECIMAL" || u == "NUMERIC") && check(TokKind::IntLit)) {
                int32_t p = static_cast<int32_t>(std::strtol(next().text.c_str(), nullptr, 10));
                int32_t s = 0;
                if (match(TokKind::Comma) && check(TokKind::IntLit)) {
                    s = static_cast<int32_t>(std::strtol(next().text.c_str(), nullptr, 10));
                }
                if (out_prec) *out_prec = p;
                if (out_scale) *out_scale = s;
            }
            while (!check(TokKind::RParen) && !check(TokKind::Eof)) next();
            expect(TokKind::RParen, "')'");
        } else if (u == "DECIMAL" || u == "NUMERIC") {
            if (out_prec) *out_prec = 18;
            if (out_scale) *out_scale = 3;
        }
        return t;
    }

    CreateUdfStmt parse_create_udf() {
        expect_kw("CREATE");
        if (match_kw("OR")) expect_kw("REPLACE");
        expect_kw("FUNCTION");
        CreateUdfStmt u;
        u.name = parse_ident_name();
        expect(TokKind::LParen, "'('");
        if (!check(TokKind::RParen)) {
            for (;;) {
                std::string aname = parse_ident_name();
                std::string atype = parse_type_name();
                u.args.emplace_back(std::move(aname), std::move(atype));
                if (!match(TokKind::Comma)) break;
            }
        }
        expect(TokKind::RParen, "')'");
        expect_kw("RETURNS");
        u.ret_type = parse_type_name();
        expect_kw("LANGUAGE");
        std::string lang = to_upper(parse_ident_name());
        if (lang != "CPP" && lang != "C++") err("Only LANGUAGE CPP is supported");
        expect_kw("AS");
        if (check(TokKind::DollarBody) || check(TokKind::StrLit)) {
            u.body = next().text;
        } else {
            err("Expected $$ ... $$ C++ body");
        }
        return u;
    }

    CopyToStmt parse_copy_to() {
        expect_kw("COPY");
        CopyToStmt c;
        if (match(TokKind::LParen)) {
            c.query = parse_query();
            expect(TokKind::RParen, "')'");
        } else {
            c.table_name = parse_ident_name();
        }
        expect_kw("TO");
        if (!check(TokKind::StrLit)) err("Expected output file path string after TO");
        c.path = next().text;
        // Infer default format from extension
        std::string lp = to_lower(c.path);
        if (lp.size() >= 8 && lp.substr(lp.size() - 8) == ".parquet") c.format = "parquet";
        else if (lp.size() >= 4 && lp.substr(lp.size() - 4) == ".csv") c.format = "csv";
        else c.format = "csv";
        if (match(TokKind::LParen)) {
            while (!check(TokKind::RParen) && !check(TokKind::Eof)) {
                if (match_kw("FORMAT")) {
                    c.format = to_lower(parse_ident_name());
                } else {
                    next();
                }
                match(TokKind::Comma);
            }
            expect(TokKind::RParen, "')'");
        }
        return c;
    }

    QueryStmtPtr parse_query() {
        auto q = std::make_shared<QueryStmt>();
        if (match_kw("WITH")) {
            match_kw("RECURSIVE");
            for (;;) {
                CteAst cte;
                cte.name = parse_ident_name();
                if (match(TokKind::LParen)) {
                    for (;;) {
                        cte.col_aliases.push_back(parse_ident_name());
                        if (!match(TokKind::Comma)) break;
                    }
                    expect(TokKind::RParen, "')'");
                }
                expect_kw("AS");
                expect(TokKind::LParen, "'('");
                cte.query = parse_query();
                expect(TokKind::RParen, "')'");
                q->ctes.push_back(std::move(cte));
                if (!match(TokKind::Comma)) break;
            }
        }
        q->branches.push_back(parse_select());
        for (;;) {
            if (match_kw("UNION")) {
                bool is_all = match_kw("ALL");
                q->set_ops.push_back(is_all ? "UNION_ALL" : "UNION");
                q->branches.push_back(parse_select());
            } else if (match_kw("INTERSECT")) {
                bool is_all = match_kw("ALL");
                q->set_ops.push_back(is_all ? "INTERSECT_ALL" : "INTERSECT");
                q->branches.push_back(parse_select());
            } else if (match_kw("EXCEPT")) {
                bool is_all = match_kw("ALL");
                q->set_ops.push_back(is_all ? "EXCEPT_ALL" : "EXCEPT");
                q->branches.push_back(parse_select());
            } else {
                break;
            }
        }
        // If set op present, move trailing ORDER BY / LIMIT / OFFSET from last branch to outer query
        if (q->branches.size() > 1) {
            auto& last = q->branches.back();
            q->outer_order_by = std::move(last->order_by);
            last->order_by.clear();
            q->outer_limit = last->limit;
            last->limit.reset();
            q->outer_offset = last->offset;
            last->offset = 0;
        }
        return q;
    }

    static std::string infer_file_format(const std::string& p) {
        std::string lp = to_lower(p);
        if (lp.size() >= 8 && lp.substr(lp.size() - 8) == ".parquet") return "parquet";
        if (lp.size() >= 4 && lp.substr(lp.size() - 4) == ".pq") return "parquet";
        return "csv";
    }

    static std::string file_stem_alias(const std::string& p) {
        size_t s = p.find_last_of("/\\");
        std::string base = (s == std::string::npos) ? p : p.substr(s + 1);
        size_t d = base.find_last_of('.');
        if (d != std::string::npos && d > 0) base = base.substr(0, d);
        std::string out;
        for (char c : base) out.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
        return out.empty() ? "_file" : out;
    }

    TableSourceAst parse_table_source() {
        TableSourceAst ts;
        if (match(TokKind::LParen)) {
            ts.subquery = parse_query();
            expect(TokKind::RParen, "')'");
            ts.alias = parse_optional_alias();
            if (ts.alias.empty()) ts.alias = "_sub";
            if (match(TokKind::LParen)) {
                for (;;) {
                    ts.col_aliases.push_back(parse_ident_name());
                    if (!match(TokKind::Comma)) break;
                }
                expect(TokKind::RParen, "')'");
            }
            return ts;
        }
        if (check(TokKind::StrLit)) {
            ts.file_path = next().text;
            ts.file_format = infer_file_format(ts.file_path);
            ts.alias = parse_optional_alias();
            if (ts.alias.empty()) ts.alias = file_stem_alias(ts.file_path);
            return ts;
        }
        if ((check_kw("READ_PARQUET") || check_kw("READ_CSV") || check_kw("READ_CSV_AUTO")) && cur(1).kind == TokKind::LParen) {
            std::string fn = next().upper;
            expect(TokKind::LParen, "'('");
            if (!check(TokKind::StrLit)) err("Expected file path string inside " + fn + "(...)");
            ts.file_path = next().text;
            ts.file_format = (fn == "READ_PARQUET") ? "parquet" : "csv";
            while (!check(TokKind::RParen) && !check(TokKind::Eof)) next();
            expect(TokKind::RParen, "')'");
            ts.alias = parse_optional_alias();
            if (ts.alias.empty()) ts.alias = file_stem_alias(ts.file_path);
            return ts;
        }
        ts.table_name = parse_ident_name();
        ts.alias = parse_optional_alias();
        if (ts.alias.empty()) ts.alias = ts.table_name;
        return ts;
    }

    SelectStmtPtr parse_select() {
        auto s = std::make_shared<SelectStmt>();
        expect_kw("SELECT");
        if (match_kw("DISTINCT")) s->distinct = true;
        else match_kw("ALL");

        for (;;) {
            SelectItemAst item;
            item.expr = parse_expr();
            item.alias = parse_optional_alias();
            s->items.push_back(std::move(item));
            if (!match(TokKind::Comma)) break;
        }

        if (match_kw("FROM")) {
            s->has_from = true;
            s->from = parse_table_source();
            for (;;) {
                std::string jtype;
                if (match_kw("JOIN")) {
                    jtype = "INNER";
                } else if (match_kw("INNER")) {
                    expect_kw("JOIN");
                    jtype = "INNER";
                } else if (match_kw("LEFT")) {
                    if (match_kw("ASOF")) {
                        expect_kw("JOIN");
                        jtype = "LEFT_ASOF";
                    } else if (match_kw("SEMI")) {
                        expect_kw("JOIN");
                        jtype = "SEMI";
                    } else if (match_kw("ANTI")) {
                        expect_kw("JOIN");
                        jtype = "ANTI";
                    } else {
                        match_kw("OUTER");
                        expect_kw("JOIN");
                        jtype = "LEFT";
                    }
                } else if (match_kw("RIGHT")) {
                    match_kw("OUTER");
                    expect_kw("JOIN");
                    jtype = "RIGHT";
                } else if (match_kw("FULL")) {
                    match_kw("OUTER");
                    expect_kw("JOIN");
                    jtype = "FULL";
                } else if (match_kw("SEMI")) {
                    expect_kw("JOIN");
                    jtype = "SEMI";
                } else if (match_kw("ANTI")) {
                    expect_kw("JOIN");
                    jtype = "ANTI";
                } else if (match_kw("CROSS")) {
                    expect_kw("JOIN");
                    jtype = "CROSS";
                } else if (match_kw("ASOF")) {
                    if (match_kw("LEFT")) {
                        match_kw("OUTER");
                        expect_kw("JOIN");
                        jtype = "LEFT_ASOF";
                    } else {
                        match_kw("INNER");
                        expect_kw("JOIN");
                        jtype = "ASOF";
                    }
                } else if (match(TokKind::Comma)) {
                    jtype = "COMMA";
                } else {
                    break;
                }
                JoinAst j;
                j.join_type = jtype;
                j.right = parse_table_source();
                if (match_kw("ON")) {
                    j.on_expr = parse_expr();
                } else if (jtype != "CROSS" && jtype != "COMMA") {
                    err("Expected ON clause for " + jtype + " JOIN");
                }
                s->joins.push_back(std::move(j));
            }
        }

        if (match_kw("WHERE")) {
            s->where_expr = parse_expr();
        }
        if (match_kw("GROUP")) {
            expect_kw("BY");
            for (;;) {
                s->group_by.push_back(parse_expr());
                if (!match(TokKind::Comma)) break;
            }
        }
        if (match_kw("HAVING")) {
            s->having_expr = parse_expr();
        }
        if (match_kw("ORDER")) {
            expect_kw("BY");
            s->order_by = parse_order_list();
        }
        if (match_kw("LIMIT")) {
            if (!check(TokKind::IntLit)) err("Expected integer after LIMIT");
            s->limit = std::strtoll(next().text.c_str(), nullptr, 10);
        }
        if (match_kw("OFFSET")) {
            if (!check(TokKind::IntLit)) err("Expected integer after OFFSET");
            s->offset = std::strtoll(next().text.c_str(), nullptr, 10);
        }
        if (!s->limit.has_value() && match_kw("LIMIT")) {
            if (!check(TokKind::IntLit)) err("Expected integer after LIMIT");
            s->limit = std::strtoll(next().text.c_str(), nullptr, 10);
        }
        return s;
    }

    std::vector<OrderAst> parse_order_list() {
        std::vector<OrderAst> out;
        for (;;) {
            OrderAst o;
            o.expr = parse_expr();
            if (match_kw("DESC")) o.desc = true;
            else match_kw("ASC");
            if (match_kw("NULLS")) {
                o.nulls_specified = true;
                if (match_kw("FIRST")) o.nulls_first = true;
                else if (match_kw("LAST")) o.nulls_first = false;
                else err("Expected FIRST or LAST after NULLS");
            }
            out.push_back(std::move(o));
            if (!match(TokKind::Comma)) break;
        }
        return out;
    }

    ExprAstPtr parse_expr() { return parse_or(); }

    ExprAstPtr parse_or() {
        auto lhs = parse_and();
        while (match_kw("OR")) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Binary;
            n->sval = "OR";
            n->left = lhs;
            n->right = parse_and();
            lhs = n;
        }
        return lhs;
    }

    ExprAstPtr parse_and() {
        auto lhs = parse_not();
        while (match_kw("AND")) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Binary;
            n->sval = "AND";
            n->left = lhs;
            n->right = parse_not();
            lhs = n;
        }
        return lhs;
    }

    ExprAstPtr parse_not() {
        if (match_kw("NOT")) {
            if (check_kw("EXISTS")) return parse_exists(true);
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Unary;
            n->sval = "NOT";
            n->left = parse_not();
            return n;
        }
        if (check_kw("EXISTS")) return parse_exists(false);
        return parse_comparison();
    }

    ExprAstPtr parse_exists(bool neg) {
        expect_kw("EXISTS");
        expect(TokKind::LParen, "'('");
        auto n = std::make_shared<ExprAst>();
        n->kind = ExprAst::Kind::ExistsSubquery;
        n->negated = neg;
        n->subquery = parse_query();
        expect(TokKind::RParen, "')'");
        return n;
    }

    ExprAstPtr parse_comparison() {
        auto lhs = parse_additive();
        for (;;) {
            if (match_kw("IS")) {
                bool neg = match_kw("NOT");
                expect_kw("NULL");
                auto n = std::make_shared<ExprAst>();
                n->kind = ExprAst::Kind::Unary;
                n->sval = neg ? "IS_NOT_NULL" : "IS_NULL";
                n->left = lhs;
                lhs = n;
                continue;
            }
            bool neg = false;
            if (check_kw("NOT") && (check_kw("IN", 1) || check_kw("BETWEEN", 1) || check_kw("LIKE", 1) || check_kw("ILIKE", 1))) {
                next();
                neg = true;
            }
            if (match_kw("BETWEEN")) {
                auto lo = parse_additive();
                expect_kw("AND");
                auto hi = parse_additive();
                auto n = std::make_shared<ExprAst>();
                n->kind = ExprAst::Kind::Between;
                n->negated = neg;
                n->left = lhs;
                n->right = lo;
                n->third = hi;
                lhs = n;
                continue;
            }
            if (match_kw("IN")) {
                expect(TokKind::LParen, "'('");
                if (check_kw("SELECT") || check_kw("WITH")) {
                    auto n = std::make_shared<ExprAst>();
                    n->kind = ExprAst::Kind::InSubquery;
                    n->negated = neg;
                    n->left = lhs;
                    n->subquery = parse_query();
                    expect(TokKind::RParen, "')'");
                    lhs = n;
                } else {
                    auto n = std::make_shared<ExprAst>();
                    n->kind = ExprAst::Kind::InList;
                    n->negated = neg;
                    n->left = lhs;
                    if (!check(TokKind::RParen)) {
                        for (;;) {
                            n->args.push_back(parse_expr());
                            if (!match(TokKind::Comma)) break;
                        }
                    }
                    expect(TokKind::RParen, "')'");
                    lhs = n;
                }
                continue;
            }
            if (match_kw("LIKE") || check_kw("ILIKE")) {
                bool ci = false;
                if (toks_[i_ - 1].upper != "LIKE") {
                    ci = true;
                    next();
                }
                auto pat = parse_additive();
                auto n = std::make_shared<ExprAst>();
                n->kind = ExprAst::Kind::Like;
                n->negated = neg;
                n->case_insensitive = ci;
                n->left = lhs;
                n->right = pat;
                lhs = n;
                continue;
            }
            if (neg) err("Unexpected NOT");

            std::string op;
            if (match(TokKind::Eq)) op = "=";
            else if (match(TokKind::Neq)) op = "!=";
            else if (match(TokKind::Lt)) op = "<";
            else if (match(TokKind::Le)) op = "<=";
            else if (match(TokKind::Gt)) op = ">";
            else if (match(TokKind::Ge)) op = ">=";
            else break;

            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Binary;
            n->sval = op;
            n->left = lhs;
            n->right = parse_additive();
            lhs = n;
        }
        return lhs;
    }

    ExprAstPtr parse_additive() {
        auto lhs = parse_multiplicative();
        for (;;) {
            std::string op;
            if (match(TokKind::Plus)) op = "+";
            else if (match(TokKind::Minus)) op = "-";
            else if (match(TokKind::Concat)) op = "||";
            else break;
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Binary;
            n->sval = op;
            n->left = lhs;
            n->right = parse_multiplicative();
            lhs = n;
        }
        return lhs;
    }

    ExprAstPtr parse_multiplicative() {
        auto lhs = parse_unary();
        for (;;) {
            std::string op;
            if (match(TokKind::Star)) op = "*";
            else if (match(TokKind::Slash)) op = "/";
            else if (match(TokKind::Percent)) op = "%";
            else break;
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Binary;
            n->sval = op;
            n->left = lhs;
            n->right = parse_unary();
            lhs = n;
        }
        return lhs;
    }

    ExprAstPtr parse_unary() {
        if (match(TokKind::Minus)) {
            auto inner = parse_unary();
            if (inner->kind == ExprAst::Kind::LitInt) { inner->ival = -inner->ival; return inner; }
            if (inner->kind == ExprAst::Kind::LitFloat) {
                inner->dval = -inner->dval;
                if (!inner->sval.empty()) inner->sval = (inner->sval[0] == '-') ? inner->sval.substr(1) : ("-" + inner->sval);
                return inner;
            }
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Unary;
            n->sval = "NEG";
            n->left = inner;
            return n;
        }
        if (match(TokKind::Plus)) return parse_unary();
        return parse_postfix();
    }

    ExprAstPtr parse_postfix() {
        auto e = parse_primary();
        while (match(TokKind::DoubleColon)) {
            auto c = std::make_shared<ExprAst>();
            c->kind = ExprAst::Kind::Cast;
            c->left = e;
            c->sval = parse_type_name(&c->cast_precision, &c->cast_scale);
            e = c;
        }
        return e;
    }

    WindowSpecAst parse_window_spec() {
        expect_kw("OVER");
        expect(TokKind::LParen, "'('");
        WindowSpecAst ws;
        if (match_kw("PARTITION")) {
            expect_kw("BY");
            for (;;) {
                ws.partition_by.push_back(parse_expr());
                if (!match(TokKind::Comma)) break;
            }
        }
        if (match_kw("ORDER")) {
            expect_kw("BY");
            ws.order_by = parse_order_list();
        }
        if (match_kw("ROWS") || match_kw("RANGE")) {
            ws.has_frame = true;
            if (match_kw("BETWEEN")) {
                ws.start = parse_frame_bound();
                expect_kw("AND");
                ws.end = parse_frame_bound();
            } else {
                ws.start = parse_frame_bound();
                ws.end = {FrameBoundAst::Kind::CurrentRow, 0};
            }
        }
        expect(TokKind::RParen, "')'");
        return ws;
    }

    FrameBoundAst parse_frame_bound() {
        if (match_kw("UNBOUNDED")) {
            if (match_kw("PRECEDING")) return {FrameBoundAst::Kind::UnboundedPreceding, 0};
            if (match_kw("FOLLOWING")) return {FrameBoundAst::Kind::UnboundedFollowing, 0};
            err("Expected PRECEDING or FOLLOWING after UNBOUNDED");
        }
        if (match_kw("CURRENT")) {
            expect_kw("ROW");
            return {FrameBoundAst::Kind::CurrentRow, 0};
        }
        if (check(TokKind::IntLit)) {
            int64_t off = std::strtoll(next().text.c_str(), nullptr, 10);
            if (match_kw("PRECEDING")) return {FrameBoundAst::Kind::Preceding, off};
            if (match_kw("FOLLOWING")) return {FrameBoundAst::Kind::Following, off};
            err("Expected PRECEDING or FOLLOWING");
        }
        err("Invalid window frame bound");
    }

    ExprAstPtr parse_primary() {
        if (match(TokKind::Star)) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Star;
            return n;
        }
        if (check(TokKind::IntLit)) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitInt;
            n->ival = std::strtoll(next().text.c_str(), nullptr, 10);
            return n;
        }
        if (check(TokKind::FloatLit)) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitFloat;
            std::string raw = next().text;
            n->sval = raw;
            n->dval = std::strtod(raw.c_str(), nullptr);
            return n;
        }
        if (check(TokKind::StrLit)) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitString;
            n->sval = next().text;
            return n;
        }
        if (check(TokKind::Param)) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Param;
            n->ival = std::strtoll(next().text.c_str(), nullptr, 10);
            return n;
        }
        if (match_kw("NULL")) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitNull;
            return n;
        }
        if (match_kw("TRUE")) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitBool;
            n->bval = true;
            return n;
        }
        if (match_kw("FALSE")) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitBool;
            n->bval = false;
            return n;
        }
        if (check_kw("DATE") && cur(1).kind == TokKind::StrLit) {
            next();
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitDate;
            n->sval = next().text;
            n->ival = parse_date_literal(n->sval);
            return n;
        }
        if (check_kw("TIMESTAMP") && cur(1).kind == TokKind::StrLit) {
            next();
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitTimestamp;
            n->sval = next().text;
            n->ival = parse_timestamp_literal(n->sval);
            return n;
        }
        if (check_kw("TIMESTAMP") && check_kw("WITH", 1) && check_kw("TIME", 2) && check_kw("ZONE", 3) && cur(4).kind == TokKind::StrLit) {
            next(); next(); next(); next();
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitTimestamptz;
            n->sval = next().text;
            n->ival = parse_timestamp_literal(n->sval);
            return n;
        }
        if (check_kw("TIMESTAMPTZ") && cur(1).kind == TokKind::StrLit) {
            next();
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitTimestamptz;
            n->sval = next().text;
            n->ival = parse_timestamp_literal(n->sval);
            return n;
        }
        if (check_kw("TIME") && cur(1).kind == TokKind::StrLit) {
            next();
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitTime;
            n->sval = next().text;
            n->ival = parse_time_literal(n->sval);
            return n;
        }
        if (match_kw("INTERVAL")) {
            int64_t val = 0;
            if (check(TokKind::StrLit)) {
                val = std::strtoll(next().text.c_str(), nullptr, 10);
            } else if (check(TokKind::IntLit)) {
                val = std::strtoll(next().text.c_str(), nullptr, 10);
            } else if (match(TokKind::Minus) && check(TokKind::IntLit)) {
                val = -std::strtoll(next().text.c_str(), nullptr, 10);
            } else {
                err("Expected interval value");
            }
            std::string unit = to_upper(parse_ident_name());
            if (!unit.empty() && unit.back() == 'S') unit.pop_back();
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitInterval;
            n->ival = val;
            n->sval = unit; // MICROSECOND, MILLISECOND, SECOND, MINUTE, HOUR, DAY, WEEK, MONTH, YEAR
            return n;
        }
        if (match_kw("CAST")) {
            expect(TokKind::LParen, "'('");
            auto arg = parse_expr();
            expect_kw("AS");
            int32_t prec = 0, scale = 0;
            std::string tname = parse_type_name(&prec, &scale);
            expect(TokKind::RParen, "')'");
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Cast;
            n->left = arg;
            n->sval = tname;
            n->cast_precision = prec;
            n->cast_scale = scale;
            return n;
        }
        if (match_kw("EXTRACT")) {
            expect(TokKind::LParen, "'('");
            std::string part = to_upper(parse_ident_name());
            expect_kw("FROM");
            auto arg = parse_expr();
            expect(TokKind::RParen, "')'");
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Extract;
            n->sval = part;
            n->left = arg;
            return n;
        }
        if (match_kw("CASE")) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::Case;
            ExprAstPtr operand;
            if (!check_kw("WHEN")) operand = parse_expr();
            while (match_kw("WHEN")) {
                auto w = parse_expr();
                if (operand) {
                    auto eq = std::make_shared<ExprAst>();
                    eq->kind = ExprAst::Kind::Binary;
                    eq->sval = "=";
                    eq->left = operand;
                    eq->right = w;
                    w = eq;
                }
                expect_kw("THEN");
                auto t = parse_expr();
                n->whens.emplace_back(w, t);
            }
            if (match_kw("ELSE")) n->left = parse_expr();
            expect_kw("END");
            return n;
        }
        if (match(TokKind::LParen)) {
            if (check_kw("SELECT") || check_kw("WITH")) {
                auto n = std::make_shared<ExprAst>();
                n->kind = ExprAst::Kind::ScalarSubquery;
                n->subquery = parse_query();
                expect(TokKind::RParen, "')'");
                return n;
            }
            auto e = parse_expr();
            expect(TokKind::RParen, "')'");
            return e;
        }
        if (check(TokKind::Ident) || check(TokKind::QuotedIdent)) {
            std::string name = next().text;
            if (match(TokKind::LParen)) {
                auto fn = std::make_shared<ExprAst>();
                fn->kind = ExprAst::Kind::FuncCall;
                fn->sval = to_upper(name);
                if (!check(TokKind::RParen)) {
                    if (match_kw("DISTINCT")) fn->distinct = true;
                    if ((fn->sval == "SUBSTRING" || fn->sval == "SUBSTR")) {
                        fn->args.push_back(parse_expr());
                        if (match_kw("FROM")) {
                            fn->args.push_back(parse_expr());
                            if (match_kw("FOR")) {
                                fn->args.push_back(parse_expr());
                            }
                        } else if (match(TokKind::Comma)) {
                            for (;;) {
                                fn->args.push_back(parse_expr());
                                if (!match(TokKind::Comma)) break;
                            }
                        }
                    } else {
                        for (;;) {
                            fn->args.push_back(parse_expr());
                            if (!match(TokKind::Comma)) break;
                        }
                    }
                }
                expect(TokKind::RParen, "')'");
                if (check_kw("OVER")) {
                    fn->window = parse_window_spec();
                }
                return fn;
            }
            if (match(TokKind::Dot)) {
                if (match(TokKind::Star)) {
                    auto st = std::make_shared<ExprAst>();
                    st->kind = ExprAst::Kind::Star;
                    st->table_name = name;
                    return st;
                }
                auto col = std::make_shared<ExprAst>();
                col->kind = ExprAst::Kind::Column;
                col->table_name = name;
                col->sval = parse_ident_name();
                return col;
            }
            auto col = std::make_shared<ExprAst>();
            col->kind = ExprAst::Kind::Column;
            col->sval = name;
            return col;
        }
        err("Unexpected token in expression: '" + cur().text + "'");
    }
};

}  // namespace

ParsedStmt parse_sql(std::string_view sql) {
    Lexer lex(sql);
    auto toks = lex.tokenize();
    Parser p(std::move(toks), sql);
    return p.parse_stmt();
}

}  // namespace warpdb
