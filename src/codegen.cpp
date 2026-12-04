#include "codegen.h"
#include "free_bridge.h"
#include <cstring>
#include <iomanip>
#include <algorithm>
#include <functional>
#include <regex>

namespace rpg {

// Returns true if the expression is a string literal containing "CSV" (case-insensitive).
// Used at codegen time to select the CSV code path for DATA-INTO / DATA-GEN.
static bool isCsvParser(Expression* p) {
    if (!p) return false;
    auto* sl = dynamic_cast<StringLiteral*>(p);
    if (!sl) return false;
    std::string v = sl->value;
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c){ return std::toupper(c); });
    return v.find("CSV") != std::string::npos;
}

std::string CodeGen::generate(Program& program) {
    out_.str("");
    indent_ = 1;
    in_procedure_ = false;
    program.accept(*this);
    std::string code = out_.str();
    // A program that calls programs, or is one (-shared), needs the loader
    // and the parameter formats, which bring <windows.h> or <dlfcn.h> with
    // them -- so only those programs include them.
    if (uses_pgm_calls_ || !shared_program_.empty()) {
        const std::string inc = "#include \"rpg_runtime.h\"\n";
        size_t at = code.find(inc);
        if (at != std::string::npos)
            code.insert(at + inc.size(), "#include \"rpg_call_runtime.h\"\n");
    }
    // Likewise <regex>, slow to compile, only for the regular-expression BIFs.
    if (uses_regex_) {
        const std::string inc = "#include \"rpg_runtime.h\"\n";
        size_t at = code.find(inc);
        if (at != std::string::npos)
            code.insert(at + inc.size(), "#include \"rpg_regex_runtime.h\"\n");
    }
    if (debug_mode_) code = resolveDebugAliases(code);
    return code;
}

// Defined below; needed by visit(Program&) to forward-declare subroutines.
static std::string sanitizeSRName(const std::string& name);

void CodeGen::emitIndent() {
    for (int i = 0; i < indent_; i++) out_ << "    ";
}

std::string CodeGen::emitExpr(Expression& expr) {
    expr_.str("");
    expr.accept(*this);
    return expr_.str();
}

// emitExpr for use while an expression is being written: the text emitted
// so far is set aside and restored, where emitExpr would discard it.
std::string CodeGen::subExpr(Expression& expr) {
    std::ostringstream saved;
    std::swap(saved, expr_);
    expr.accept(*this);
    std::string r = expr_.str();
    std::swap(saved, expr_);
    return r;
}

static std::string stripOuterParens(const std::string& s) {
    if (s.size() >= 2 && s.front() == '(' && s.back() == ')') {
        int depth = 0;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '(') depth++;
            else if (s[i] == ')') depth--;
            if (depth == 0 && i < s.size() - 1) return s;
        }
        return s.substr(1, s.size() - 2);
    }
    return s;
}

// Escapes a raw string for embedding as a C++ string literal — same
// escaping StringLiteral's own codegen uses, factored out here so
// DFTVAL('text') can produce an identical literal for a flat variable's
// initializer.
static std::string cppEscape(const std::string& s) {
    std::ostringstream o;
    for (unsigned char c : s) {
        if (c == '"')       o << "\\\"";
        else if (c == '\\') o << "\\\\";
        else if (c == '\n') o << "\\n";
        else if (c == '\r') o << "\\r";
        else if (c == '\t') o << "\\t";
        else if (c < 0x20 || c >= 0x7f) {
            // Octal: \xNN is greedy and swallows a following hex digit —
            // see visit(StringLiteral).
            char esc[5];
            std::snprintf(esc, sizeof esc, "\\%03o", static_cast<unsigned>(c));
            o << esc;
        }
        else                o << static_cast<char>(c);
    }
    return o.str();
}

void CodeGen::emitLineDirective(int line) {
    if (line > 0) cur_stmt_line_ = line;
    if (debug_mode_ && line > 0 && !source_file_.empty()) {
        // Escaped: a Windows path's backslashes are escapes in a C string,
        // and "C:\\Users\\..." failed to compile under -g.
        out_ << "#line " << line << " \"" << cppEscape(source_file_) << "\"\n";
    }
}

static const char* const kGeneratedLineMarker = "#line __RPGC_GENERATED__";
static const char* const kNoLineMarker = "#line __RPGC_NOLINE__";

void CodeGen::emitGeneratedLine() {
    if (debug_mode_ && !source_file_.empty()) out_ << kGeneratedLineMarker << "\n";
}

void CodeGen::emitNoLine() {
    if (debug_mode_ && !source_file_.empty()) out_ << kNoLineMarker << "\n";
}

// "#line 0" numbers only the line after it (the next is line 1), so each
// line of a no-line stretch gets its own. Line numbers in the .cpp count
// the lines as written out, these included.
std::string CodeGen::resolveLineMarkers(const std::string& code, const std::string& cppPath) {
    const std::string generated = kGeneratedLineMarker, noLine = kNoLineMarker;
    std::string out;
    out.reserve(code.size() + code.size() / 4);
    int line = 0;              // lines written to `out` so far
    bool inNoLine = false;
    auto put = [&](const std::string& text) { out += text; out += '\n'; line++; };
    size_t pos = 0;
    while (pos < code.size()) {
        size_t nl = code.find('\n', pos);
        size_t end = nl == std::string::npos ? code.size() : nl;
        std::string text = code.substr(pos, end - pos);
        pos = nl == std::string::npos ? code.size() : nl + 1;
        if (text == generated) {
            inNoLine = false;
            // The directive names the number of the line after it.
            put("#line " + std::to_string(line + 2) + " \"" + cppEscape(cppPath) + "\"");
            continue;
        }
        if (text == noLine) { inNoLine = true; continue; }
        if (text.rfind("#line ", 0) == 0) inNoLine = false;
        else if (inNoLine) put("#line 0");
        put(text);
    }
    if (!code.empty() && code.back() != '\n' && !out.empty()) out.pop_back();
    return out;
}

static const char* const kAliasMarker = "//@RPGC_ALIAS ";

void CodeGen::emitDebugAlias(const std::string& alias, const std::string& target) {
    if (!debug_mode_) return;
    if (at_file_scope_) global_aliases_.emplace_back(alias, target);
    emitIndent();
    out_ << kAliasMarker << alias << " " << target << "\n";
}

void CodeGen::emitDebugAlias(const std::string& name) {
    std::string lower = name;
    for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
    if (lower != name) emitDebugAlias(lower, name);
}

void CodeGen::emitGlobalDebugAliases() {
    if (!debug_mode_) return;
    bool saved = at_file_scope_;
    at_file_scope_ = false;
    for (const auto& [alias, target] : global_aliases_) emitDebugAlias(alias, target);
    at_file_scope_ = saved;
}

// Names an alias must not take although the generated code does not spell
// them: C++'s keywords, and lowercase object-like macros from the headers a
// program includes (errno is one in every C library; near, far, small and
// interface come with <windows.h>).
static const std::set<std::string>& reservedAliasNames() {
    static const std::set<std::string> names = {
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool",
        "break", "case", "catch", "char", "char16_t", "char32_t", "char8_t", "class",
        "compl", "concept", "const", "const_cast", "consteval", "constexpr", "constinit",
        "continue", "co_await", "co_return", "co_yield", "decltype", "default", "delete",
        "do", "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern",
        "false", "float", "for", "friend", "goto", "if", "inline", "int", "long", "mutable",
        "namespace", "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or",
        "or_eq", "private", "protected", "public", "register", "reinterpret_cast",
        "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
        "static_cast", "struct", "switch", "template", "this", "thread_local", "throw",
        "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using",
        "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
        "main", "errno", "stdin", "stdout", "stderr", "assert", "offsetof", "environ",
        "near", "far", "pascal", "cdecl", "interface", "small", "hyper", "unix", "linux",
    };
    return names;
}

static bool isIdentStart(char c) { return std::isalpha((unsigned char)c) || c == '_'; }
static bool isIdentChar(char c)  { return std::isalnum((unsigned char)c) || c == '_'; }

static bool isCppIdentifier(const std::string& s) {
    if (s.empty() || !isIdentStart(s[0])) return false;
    for (char c : s) if (!isIdentChar(c)) return false;
    return true;
}

std::string CodeGen::resolveDebugAliases(const std::string& code) {
    const std::string marker = kAliasMarker;
    // Every identifier the generated code spells, outside comments and
    // literals (and the markers): an alias by any of these names could
    // shadow it, or be shadowed.
    std::set<std::string> used;
    for (size_t i = 0; i < code.size();) {
        char c = code[i];
        if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
            i = code.find('\n', i); if (i == std::string::npos) break;
        } else if (c == '/' && i + 1 < code.size() && code[i + 1] == '*') {
            i = code.find("*/", i + 2); if (i == std::string::npos) break; i += 2;
        } else if (c == '"' || c == '\'') {
            for (i++; i < code.size() && code[i] != c; i++)
                if (code[i] == '\\') i++;
            i++;
        } else if (isIdentStart(c)) {
            size_t j = i;
            while (j < code.size() && isIdentChar(code[j])) j++;
            used.insert(code.substr(i, j - i));
            i = j;
        } else if (std::isdigit((unsigned char)c)) {
            while (i < code.size() && (isIdentChar(code[i]) || code[i] == '.')) i++;
        } else {
            i++;
        }
    }
    // An alias belongs to the line before it -- a declaration, a function's
    // opening -- and must not take the next RPG line's number: a breakpoint
    // on that line would stop on the alias, before the variable it names
    // is set up (in a subroutine), or while the globals are constructed.
    // So under an RPG #line, it repeats the previous line's number, and the
    // numbering resumes after it. Under the compiler's own markers
    // (resolveLineMarkers, which runs later) it needs nothing.
    std::string out;
    out.reserve(code.size());
    bool rpgMapped = false;    // the last #line named an RPG line
    long rpgNext = 0;          // the number the next line has under it
    std::string rpgFile;       // that #line's file operand, as written
    size_t pos = 0;
    while (pos < code.size()) {
        size_t nl = code.find('\n', pos);
        size_t end = nl == std::string::npos ? code.size() : nl;
        std::string line = code.substr(pos, end - pos);
        pos = nl == std::string::npos ? code.size() : nl + 1;
        size_t at = line.find(marker);
        if (at == std::string::npos || line.find_first_not_of(' ') != at) {
            if (line.rfind("#line ", 0) == 0) {
                size_t numEnd = line.find(' ', 6);
                std::string num = line.substr(6, numEnd == std::string::npos ? std::string::npos : numEnd - 6);
                rpgMapped = !num.empty() && std::all_of(num.begin(), num.end(),
                                                        [](char c) { return std::isdigit((unsigned char)c); });
                if (rpgMapped) {
                    rpgNext = std::stol(num);
                    rpgFile = numEnd == std::string::npos ? "" : line.substr(numEnd);
                }
            } else if (rpgMapped) {
                rpgNext++;
            }
            out += line;
            if (nl != std::string::npos) out += '\n';
            continue;
        }
        std::istringstream fields(line.substr(at + marker.size()));
        std::string alias, target;
        fields >> alias >> target;
        if (!isCppIdentifier(alias) || !isCppIdentifier(target) || used.count(alias) ||
            reservedAliasNames().count(alias))
            continue;   // the line goes, rather than becoming a blank one
        std::string decl = line.substr(0, at) + "[[maybe_unused]] auto& " + alias + " = " + target + ";\n";
        if (rpgMapped && rpgNext > 1)
            out += "#line " + std::to_string(rpgNext - 1) + rpgFile + "\n" + decl +
                   "#line " + std::to_string(rpgNext) + rpgFile + "\n";
        else
            out += decl;
    }
    return out;
}

void CodeGen::emitStatements(std::vector<std::unique_ptr<Statement>>& stmts) {
    for (auto& s : stmts) {
        emitLineDirective(s->line);
        s->accept(*this);
    }
    // What closes the block (a brace, a loop's jump back) is not the last
    // statement's.
    if (!stmts.empty()) emitNoLine();
}

std::string CodeGen::typeToString(RPGType type, int /*length*/, int digits) {
    if (type == RPGType::INT10 && digits > 10) return "long long";
    if (type == RPGType::UNS && digits > 10) return "unsigned long long";
    switch (type) {
        case RPGType::CHAR: return "std::string";
        case RPGType::VARCHAR: return "std::string";
        case RPGType::INT10: return "int";
        case RPGType::PACKED:
        case RPGType::ZONED: return "double";
        case RPGType::IND: return "bool";
        case RPGType::DATE: return "RpgDate";
        case RPGType::TIME: return "RpgTime";
        case RPGType::TIMESTAMP: return "RpgTimestamp";
        case RPGType::POINTER: return "void*";
        case RPGType::UNS: return "unsigned int";
        case RPGType::FLOAT4: return "float";
        case RPGType::FLOAT8: return "double";
        case RPGType::BINDEC: return "int";
        case RPGType::UCS2: return "std::string";
        case RPGType::OBJECT: return "void*";
    }
    return "int";
}

std::string CodeGen::paramTypeToString(const ParamDecl& p) {
    std::string base;
    if (!p.likeds.empty()) {
        base = p.likeds + "_t";
    } else {
        base = typeToString(p.type, p.length, p.digits);
    }
    if (p.omit) {
        return base + "*";  // *OMIT params use pointers (nullptr = omitted)
    } else if (p.by_value) {
        return base;
    } else if (p.is_const) {
        // CONST accepts any expression of a compatible type — a literal, a
        // calculation — so it binds as a const reference; the procedure
        // body sees a fitted copy (see visit(DclProc)).
        return "const " + base + "&";
    } else {
        return base + "&";
    }
}

// A host variable filled by FETCH or SELECT INTO holds the column value
// as the driver returned it — a CHAR(10) host variable receiving 'Bob'
// held three bytes, a PACKED(9:2) one receiving 1.239 held 1.239. Fit it
// to its declaration after the fetch, as any other assignment is. `decl`
// names the declared variable, `target` the storage filled (an array
// element, for a multi-row FETCH).
void CodeGen::emitSqlIntoRefit(const std::string& decl, const std::string& target) {
    std::string stmt = refitStmt(attrsOfName(decl), target);
    if (stmt.empty()) return;
    emitIndent();
    out_ << "if (__frc == SQL_SUCCESS || __frc == SQL_SUCCESS_WITH_INFO) " << stmt << "\n";
}

// The C++ name a parameter is received under. A plain CONST parameter
// arrives under a private name and is copied, fitted, into a const local
// with the RPG name (see visit(DclProc)); every other parameter is received
// directly under its own name.
std::string CodeGen::cppParamName(const ParamDecl& p) const {
    if (p.is_const && !p.by_value && !p.omit && p.likeds.empty()) return p.name + "__const";
    return p.name;
}

std::string CodeGen::escapeSqlForCpp(const std::string& sql) {
    std::string result;
    for (char c : sql) {
        switch (c) {
            case '\n': result += " "; break;
            case '\r': break;
            case '\t': result += " "; break;
            case '"':  result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            default:   result += c; break;
        }
    }
    return result;
}

std::string CodeGen::sqlCommentText(const std::string& sql) {
    // Replace newlines with spaces for single-line comment
    std::string result;
    for (char c : sql) {
        if (c == '\n' || c == '\r') result += ' ';
        else result += c;
    }
    return result;
}

// A host variable as the C++ names it: a subfield of a data structure
// that isn't QUALIFIED is written :txt, and lives in its DS's struct.
std::string CodeGen::sqlHostRef(const std::string& name) const {
    if (name.find('.') == std::string::npos) {
        auto it = unqualified_subfields_.find(name);
        if (it != unqualified_subfields_.end()) return it->second + "." + name;
    }
    return name;
}

// An input host variable's value, generated as any reference to it is --
// so a subfield of a data structure that isn't QUALIFIED, or an OVERLAY
// subfield (a view, called to build), comes out right.
std::string CodeGen::sqlHostValue(const std::string& name) {
    size_t dot = name.find('.');
    std::unique_ptr<Expression> e = std::make_unique<Identifier>(name.substr(0, dot));
    while (dot != std::string::npos) {
        size_t next = name.find('.', dot + 1);
        e = std::make_unique<DotExpr>(std::move(e), name.substr(dot + 1, next == std::string::npos
                                                                ? std::string::npos : next - dot - 1));
        dot = next;
    }
    return emitExpr(*e);
}

void CodeGen::emitSqlBindParam(const std::string& var, int index, const std::string& handle) {
    std::string value = sqlHostValue(var);
    emitIndent();
    out_ << "__sql_env.bindParam(" << handle << ", " << index << ", " << value << ");\n";
}

void CodeGen::emitSqlBindParamWithInd(const std::string& var, const std::string& ind_var, int index, const std::string& handle) {
    std::string value = sqlHostValue(var), ind = sqlHostValue(ind_var);
    emitIndent();
    out_ << "__sql_env.bindParamWithInd(" << handle << ", " << index << ", " << value
         << ", (int)" << ind << ");\n";
}

void CodeGen::emitSqlBindCol(const std::string& var, int index, const std::string& handle) {
    emitIndent();
    out_ << "SQLLEN __sql_ind_" << index << " = 0;\n";
    emitIndent();
    out_ << "__sql_env.bindCol(" << handle << ", " << index << ", " << var
         << ", __sql_strbuf_" << index << ", sizeof(__sql_strbuf_" << index
         << "), __sql_ind_" << index << ");\n";
}

std::vector<std::string> CodeGen::expandSqlIntoVars(const std::vector<std::string>& vars) {
    std::vector<std::string> expanded;
    for (auto& v : vars) {
        auto dit = ds_defs_.find(v);
        if (dit != ds_defs_.end()) {
            // It's a DS — expand into qualified field references. An
            // OVERLAY subfield is a view of bytes another one holds.
            for (auto& f : dit->second->fields) {
                if (f.overlay_field.empty()) expanded.push_back(v + "." + f.name);
            }
        } else {
            expanded.push_back(sqlHostRef(v));
        }
    }
    return expanded;
}

std::vector<HostVarWithInd> CodeGen::expandSqlIntoVarsWithInd(const std::vector<HostVarWithInd>& vars) {
    std::vector<HostVarWithInd> expanded;
    for (auto& hvwi : vars) {
        auto dit = ds_defs_.find(hvwi.var);
        if (dit != ds_defs_.end() && hvwi.ind_var.empty()) {
            for (auto& f : dit->second->fields) {
                if (f.overlay_field.empty()) expanded.push_back({hvwi.var + "." + f.name, ""});
            }
        } else {
            expanded.push_back({sqlHostRef(hvwi.var),
                                hvwi.ind_var.empty() ? hvwi.ind_var : sqlHostRef(hvwi.ind_var)});
        }
    }
    return expanded;
}

// Host variables of a multi-row FETCH or INSERT (FOR :n ROWS), as pairs of
// (declared name, row __ri's element). A plain array binds arr[__ri]. A DS
// array -- Db2 for i's host structure array, the only form IBM accepts --
// binds each subfield of ds[__ri] in order.
std::vector<std::pair<std::string, std::string>> CodeGen::multiRowTargets(const std::vector<std::string>& vars) {
    std::vector<std::pair<std::string, std::string>> targets;
    for (auto& v : vars) {
        auto dit = ds_defs_.find(v);
        if (dit != ds_defs_.end() && dit->second->dim > 0) {
            for (auto& f : dit->second->fields)
                targets.push_back({v + "." + f.name, v + "[__ri]." + f.name});
        } else {
            targets.push_back({v, v + "[__ri]"});
        }
    }
    return targets;
}

// A DS array host variable stands for one column per subfield, so it needs
// that many parameter markers: ":emp" becomes ":emp, :emp, :emp" before
// replaceHostVarsWithMarkers(). Binding order comes from multiRowTargets().
std::string CodeGen::expandDsArrayHostVars(const std::string& sql) {
    std::string out;
    size_t i = 0;
    while (i < sql.size()) {
        if (sql[i] != ':') { out += sql[i++]; continue; }
        size_t j = i + 1;
        while (j < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[j])) || sql[j] == '_')) j++;
        std::string name = sql.substr(i + 1, j - i - 1);
        std::string upper = name;
        for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        auto dit = ds_defs_.find(upper);
        if (dit != ds_defs_.end() && dit->second->dim > 0 && !dit->second->fields.empty()) {
            for (size_t f = 0; f < dit->second->fields.size(); f++)
                out += (f ? ", :" : ":") + name;
        } else {
            out += sql.substr(i, j - i);
        }
        i = j;
    }
    return out;
}

static bool isSqlSetOption(const std::string& sql);

void CodeGen::visit(ExecSqlStmt& node) {
    uses_sql_ = true;
    emitIndent();
    out_ << "// EXEC SQL " << sqlCommentText(node.sql_text) << "\n";

    // SET OPTION sets precompiler options. COMMIT is the one with an effect
    // here: *NONE and *NC turn commitment control off, the isolation
    // levels (*CHG/*UR, *CS, *ALL/*RS, *RR) leave it on. The rest name
    // things this compiler has no use for, and are not SQL to send to the
    // database.
    if (isSqlSetOption(node.sql_text)) {
        std::string up = node.sql_text;
        for (auto& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        std::regex commitRe(R"(\bCOMMIT\s*=\s*(\*[A-Z]+))");
        std::smatch m;
        if (std::regex_search(up, m, commitRe)) {
            std::string v = m[1];
            if (v == "*NONE" || v == "*NC") {
                emitIndent(); out_ << "__sql_env.setCommitControl(false);\n";
            } else if (v == "*CHG" || v == "*UR" || v == "*CS" || v == "*ALL" ||
                       v == "*RS" || v == "*RR") {
                emitIndent(); out_ << "__sql_env.setCommitControl(true);\n";
            } else {
                report_semantic_error(node.line, "SET OPTION COMMIT = " + v + " is not a "
                    "commitment control level; use *NONE, *NC, *CHG, *UR, *CS, *ALL, *RS or *RR");
            }
        }
        return;
    }

    switch (node.kind) {
        case SqlStmtKind::COMMIT:
            emitIndent();
            out_ << "__sql_env.commit();\n";
            break;
        case SqlStmtKind::ROLLBACK:
            emitIndent();
            out_ << "__sql_env.rollback();\n";
            break;
        case SqlStmtKind::CONNECT: {
            auto info = parseConnect(node.sql_text);
            if (info.is_reset) {
                emitIndent();
                out_ << "__sql_env.disconnect();\n";
            } else if (info.user == "__CONNSTR__") {
                // Connection string mode: CONNECT USING :connStr
                emitIndent();
                out_ << "__sql_env.connectStr(" << info.server << ");\n";
            } else if (!info.user.empty()) {
                emitIndent();
                out_ << "__sql_env.connect(" << info.server
                     << ", " << info.user << ", " << info.password << ");\n";
            } else {
                emitIndent();
                out_ << "__sql_env.connect(" << info.server << ");\n";
            }
            break;
        }
        case SqlStmtKind::DISCONNECT:
            emitIndent();
            out_ << "__sql_env.disconnect();\n";
            break;
        case SqlStmtKind::DECLARE_CURSOR: {
            std::string cursor_name = extractCursorName(node.sql_text);
            std::string query = extractCursorQuery(node.sql_text);
            std::string parameterized = replaceHostVarsWithMarkers(query);
            std::vector<std::string> host_vars = extractHostVariables(query);
            emitIndent();
            out_ << "__sql_env.declareCursor(\"" << cursor_name
                 << "\", \"" << escapeSqlForCpp(parameterized) << "\");\n";
            // Store host vars for binding at OPEN time
            if (!host_vars.empty()) {
                cursor_host_vars_[cursor_name] = host_vars;
            }
            break;
        }
        case SqlStmtKind::OPEN_CURSOR: {
            std::string cursor_name = extractCursorName(node.sql_text);
            auto it = cursor_host_vars_.find(cursor_name);
            if (it != cursor_host_vars_.end() && !it->second.empty()) {
                // Bind host variables before opening
                emitIndent();
                out_ << "{\n";
                indent_++;
                emitIndent();
                out_ << "SQLHSTMT __cstmt = __sql_env.getCursorStmt(\"" << cursor_name << "\");\n";
                emitIndent();
                out_ << "__sql_env.clearParamBufs();\n";
                for (size_t i = 0; i < it->second.size(); i++) {
                    emitSqlBindParam(it->second[i], static_cast<int>(i + 1), "__cstmt");
                }
                indent_--;
                emitIndent();
                out_ << "}\n";
            }
            emitIndent();
            out_ << "__sql_env.openCursor(\"" << cursor_name << "\");\n";
            break;
        }
        case SqlStmtKind::CLOSE_CURSOR: {
            std::string cursor_name = extractCursorName(node.sql_text);
            emitIndent();
            out_ << "__sql_env.closeCursor(\"" << cursor_name << "\");\n";
            break;
        }
        case SqlStmtKind::FETCH: {
            std::string cursor_name = extractCursorName(node.sql_text);
            std::vector<HostVarWithInd> raw_into = extractFetchIntoWithInd(node.sql_text);
            std::vector<HostVarWithInd> into_hvwi = expandSqlIntoVarsWithInd(raw_into);
            // For multi-row FETCH, fall back to plain var names (indicators not supported with FOR :n ROWS)
            std::vector<std::string> into_vars;
            for (auto& h : into_hvwi) into_vars.push_back(h.var);
            std::vector<std::string> raw_vars;
            for (auto& h : raw_into) raw_vars.push_back(h.var);
            std::string rows_var;
            bool multi_row = parseFetchForRows(node.sql_text, rows_var);

            emitIndent();
            out_ << "{\n";
            indent_++;
            emitIndent();
            out_ << "SQLHSTMT __cstmt = __sql_env.getCursorStmt(\"" << cursor_name << "\");\n";

            if (multi_row) {
                // Multi-row FETCH: loop N times into array elements
                emitIndent();
                out_ << "for (int __ri = 0; __ri < " << rows_var << "; __ri++) {\n";
                indent_++;

                auto targets = multiRowTargets(raw_vars);
                for (size_t i = 0; i < targets.size(); i++) {
                    emitIndent();
                    out_ << "char __sql_strbuf_" << (i+1) << "[4096] = {};\n";
                }
                for (size_t i = 0; i < targets.size(); i++) {
                    emitIndent();
                    out_ << "SQLLEN __sql_ind_" << (i+1) << " = 0;\n";
                    emitIndent();
                    out_ << "__sql_env.bindCol(__cstmt, " << (i+1) << ", "
                         << targets[i].second << ", __sql_strbuf_" << (i+1)
                         << ", sizeof(__sql_strbuf_" << (i+1) << "), __sql_ind_" << (i+1) << ");\n";
                }
                emitIndent();
                out_ << "SQLRETURN __frc = SQLFetch(__cstmt);\n";
                emitIndent();
                out_ << "__sql_env.updateStmtDiag(__cstmt, __frc);\n";
                emitIndent();
                out_ << "if (__frc != SQL_SUCCESS && __frc != SQL_SUCCESS_WITH_INFO) break;\n";
                for (size_t i = 0; i < targets.size(); i++) {
                    emitIndent();
                    out_ << "RpgSqlEnv::copyStrBuf(" << targets[i].second
                         << ", __sql_strbuf_" << (i+1) << ", __frc, __sql_ind_" << (i+1) << ");\n";
                    emitSqlIntoRefit(targets[i].first, targets[i].second);
                    emitIndent();
                    out_ << "__sql_env.nullNeedsIndicator(__frc, __sql_ind_" << (i+1) << ");\n";
                }

                indent_--;
                emitIndent();
                out_ << "}\n";
            } else {
                // Single-row FETCH
                for (size_t i = 0; i < into_vars.size(); i++) {
                    emitIndent();
                    out_ << "char __sql_strbuf_" << (i+1) << "[4096] = {};\n";
                }
                for (size_t i = 0; i < into_vars.size(); i++) {
                    emitSqlBindCol(into_vars[i], static_cast<int>(i + 1), "__cstmt");
                }
                for (size_t i = 0; i < into_vars.size(); i++) {
                    emitIndent();
                    out_ << "auto __sql_keep_" << (i+1) << " = " << into_vars[i] << ";\n";
                }
                emitIndent();
                out_ << "SQLRETURN __frc = SQLFetch(__cstmt);\n";
                emitIndent();
                out_ << "__sql_env.updateStmtDiag(__cstmt, __frc);\n";
                for (size_t i = 0; i < into_vars.size(); i++) {
                    emitIndent();
                    out_ << "RpgSqlEnv::copyStrBuf(" << into_vars[i]
                         << ", __sql_strbuf_" << (i+1) << ", __frc, __sql_ind_" << (i+1) << ");\n";
                    emitIndent();
                    out_ << "RpgSqlEnv::keepOnNull(" << into_vars[i] << ", __sql_keep_" << (i+1)
                         << ", __frc, __sql_ind_" << (i+1) << ");\n";
                    emitSqlIntoRefit(into_vars[i], into_vars[i]);
                    if (!into_hvwi[i].ind_var.empty()) {
                        emitIndent();
                        out_ << into_hvwi[i].ind_var << " = (__sql_ind_" << (i+1) << " < 0) ? -1 : 0;\n";
                    } else {
                        emitIndent();
                        out_ << "__sql_env.nullNeedsIndicator(__frc, __sql_ind_" << (i+1) << ");\n";
                    }
                }
            }

            indent_--;
            emitIndent();
            out_ << "}\n";
            break;
        }
        case SqlStmtKind::SELECT_INTO: {
            // Strip INTO clause and bind result columns
            std::string stripped;
            std::vector<HostVarWithInd> raw_into_hvwi = extractSelectIntoWithInd(node.sql_text, stripped);
            std::vector<HostVarWithInd> into_hvwi = expandSqlIntoVarsWithInd(raw_into_hvwi);
            std::string parameterized = replaceHostVarsWithMarkers(stripped);
            std::vector<HostVarWithInd> host_hvwi = extractHostVarsWithInd(stripped);

            emitIndent();
            out_ << "{\n";
            indent_++;
            emitIndent();
            out_ << "SQLHSTMT __hstmt = __sql_env.allocStmt();\n";
            emitIndent();
            out_ << "__sql_env.clearParamBufs();\n";
            emitIndent();
            out_ << "SQLPrepare(__hstmt, (SQLCHAR*)\"" << escapeSqlForCpp(parameterized) << "\", SQL_NTS);\n";

            // Bind input parameters
            for (size_t i = 0; i < host_hvwi.size(); i++) {
                if (host_hvwi[i].ind_var.empty()) {
                    emitSqlBindParam(host_hvwi[i].var, static_cast<int>(i + 1));
                } else {
                    emitSqlBindParamWithInd(host_hvwi[i].var, host_hvwi[i].ind_var, static_cast<int>(i + 1));
                }
            }

            // Declare string buffers for output columns (needed since bind happens before fetch)
            for (size_t i = 0; i < into_hvwi.size(); i++) {
                emitIndent();
                out_ << "char __sql_strbuf_" << (i+1) << "[4096] = {};\n";
            }

            // Bind output columns
            for (size_t i = 0; i < into_hvwi.size(); i++) {
                emitSqlBindCol(into_hvwi[i].var, static_cast<int>(i + 1));
            }

            for (size_t i = 0; i < into_hvwi.size(); i++) {
                emitIndent();
                out_ << "auto __sql_keep_" << (i+1) << " = " << into_hvwi[i].var << ";\n";
            }

            // Execute and fetch
            emitIndent();
            out_ << "SQLExecute(__hstmt);\n";
            emitIndent();
            out_ << "SQLRETURN __frc = SQLFetch(__hstmt);\n";
            emitIndent();
            out_ << "__sql_env.updateStmtDiag(__hstmt, __frc);\n";

            // Copy string buffers back to string variables after fetch; assign indicator vars
            for (size_t i = 0; i < into_hvwi.size(); i++) {
                emitIndent();
                out_ << "RpgSqlEnv::copyStrBuf(" << into_hvwi[i].var
                     << ", __sql_strbuf_" << (i+1) << ", __frc, __sql_ind_" << (i+1) << ");\n";
                emitIndent();
                out_ << "RpgSqlEnv::keepOnNull(" << into_hvwi[i].var << ", __sql_keep_" << (i+1)
                     << ", __frc, __sql_ind_" << (i+1) << ");\n";
                emitSqlIntoRefit(into_hvwi[i].var, into_hvwi[i].var);
                if (!into_hvwi[i].ind_var.empty()) {
                    emitIndent();
                    out_ << into_hvwi[i].ind_var << " = (__sql_ind_" << (i+1) << " < 0) ? -1 : 0;\n";
                } else {
                    emitIndent();
                    out_ << "__sql_env.nullNeedsIndicator(__frc, __sql_ind_" << (i+1) << ");\n";
                }
            }

            emitIndent();
            out_ << "SQLFreeHandle(SQL_HANDLE_STMT, __hstmt);\n";
            indent_--;
            emitIndent();
            out_ << "}\n";
            break;
        }
        case SqlStmtKind::PREPARE: {
            std::string stmt_name, from_var;
            parsePrepare(node.sql_text, stmt_name, from_var);
            emitIndent();
            out_ << "__sql_env.prepareStmt(\"" << stmt_name << "\", " << from_var << ");\n";
            break;
        }
        case SqlStmtKind::EXECUTE: {
            std::string stmt_name;
            std::vector<std::string> using_vars;
            parseExecute(node.sql_text, stmt_name, using_vars);
            if (!using_vars.empty()) {
                emitIndent();
                out_ << "{\n";
                indent_++;
                emitIndent();
                out_ << "SQLHSTMT __pstmt = __sql_env.getPreparedStmt(\"" << stmt_name << "\");\n";
                emitIndent();
                out_ << "__sql_env.clearParamBufs();\n";
                for (size_t i = 0; i < using_vars.size(); i++) {
                    emitSqlBindParam(using_vars[i], static_cast<int>(i + 1), "__pstmt");
                }
                indent_--;
                emitIndent();
                out_ << "}\n";
            }
            emitIndent();
            out_ << "__sql_env.executeStmt(\"" << stmt_name << "\");\n";
            break;
        }
        case SqlStmtKind::EXECUTE_IMMEDIATE: {
            std::string host_var = parseExecuteImmediate(node.sql_text);
            if (!host_var.empty()) {
                emitIndent();
                out_ << "__sql_env.execDirect(" << host_var << ");\n";
            } else {
                // Literal SQL after EXECUTE IMMEDIATE (no host var)
                std::string upper = node.sql_text;
                for (auto& c : upper) c = toupper(static_cast<unsigned char>(c));
                size_t pos = upper.find("IMMEDIATE");
                if (pos != std::string::npos) {
                    pos += 9;
                    while (pos < node.sql_text.size() && std::isspace(static_cast<unsigned char>(node.sql_text[pos]))) pos++;
                    std::string literal_sql = node.sql_text.substr(pos);
                    emitIndent();
                    out_ << "__sql_env.execDirect(\"" << escapeSqlForCpp(literal_sql) << "\");\n";
                }
            }
            break;
        }
        case SqlStmtKind::GET_DIAGNOSTICS: {
            auto items = parseGetDiagnostics(node.sql_text);
            for (auto& item : items) {
                std::string value;
                if (item.item == "ROW_COUNT")
                    value = "static_cast<int>(__sql_env.row_count)";
                else if (item.item == "NUMBER")
                    value = "(__sql_env.sqlcode != 0 ? 1 : 0)";
                else if (item.item == "MORE")
                    value = "std::string(\"N\")";
                else if (item.item == "MESSAGE_TEXT")
                    value = "__sql_env.message";
                else if (item.item == "MESSAGE_LENGTH" || item.item == "MESSAGE_OCTET_LENGTH")
                    value = "static_cast<int>(__sql_env.message.size())";
                else if (item.item == "RETURNED_SQLSTATE")
                    value = "__sql_env.sqlstate";
                else if (item.item == "DB2_RETURNED_SQLCODE" || item.item == "DB2_RETURN_STATUS" ||
                         item.item == "RETURN_STATUS")
                    value = "__sql_env.sqlcode";
                else if (item.item == "DB2_MESSAGE_ID")
                    value = "__sql_env.messageId()";
                else {
                    report_semantic_error(node.line, "GET DIAGNOSTICS " + item.item + " is not "
                        "supported; the items are ROW_COUNT, NUMBER, MORE, MESSAGE_TEXT, "
                        "MESSAGE_LENGTH, MESSAGE_OCTET_LENGTH, RETURNED_SQLSTATE, "
                        "DB2_RETURNED_SQLCODE, DB2_MESSAGE_ID and DB2_RETURN_STATUS");
                    continue;
                }
                std::string var = sqlHostRef(item.var);
                emitIndent();
                out_ << var << " = " << fitValue(attrsOfName(var), value, FitMode::Scale) << ";\n";
            }
            break;
        }
        case SqlStmtKind::CALL: {
            std::string proc_name;
            std::vector<std::string> params;
            parseCall(node.sql_text, proc_name, params);
            std::string call_sql = "{CALL " + proc_name + "(";
            for (size_t i = 0; i < params.size(); i++) {
                if (i > 0) call_sql += ", ";
                call_sql += "?";
            }
            call_sql += ")}";
            if (params.empty()) {
                emitIndent();
                out_ << "__sql_env.execDirect(\"" << escapeSqlForCpp(call_sql) << "\");\n";
            } else {
                emitIndent();
                out_ << "{\n";
                indent_++;
                emitIndent();
                out_ << "SQLHSTMT __hstmt = __sql_env.allocStmt();\n";
                emitIndent();
                out_ << "__sql_env.clearParamBufs();\n";
                emitIndent();
                out_ << "SQLPrepare(__hstmt, (SQLCHAR*)\"" << escapeSqlForCpp(call_sql) << "\", SQL_NTS);\n";
                for (size_t i = 0; i < params.size(); i++) {
                    emitSqlBindParam(params[i], static_cast<int>(i + 1));
                }
                emitIndent();
                out_ << "SQLRETURN __erc = SQLExecute(__hstmt);\n";
                emitIndent();
                out_ << "__sql_env.updateStmtDiag(__hstmt, __erc);\n";
                emitIndent();
                out_ << "SQLFreeHandle(SQL_HANDLE_STMT, __hstmt);\n";
                indent_--;
                emitIndent();
                out_ << "}\n";
            }
            break;
        }
        default: {
            // Check for multi-row INSERT (FOR :n ROWS)
            std::string rows_var, stripped_sql;
            bool multi_row = parseInsertForRows(node.sql_text, rows_var, stripped_sql);
            std::string sql_text = multi_row ? stripped_sql : portableSavepoint(node.sql_text);

            // General case: prepare + bind params + execute (INSERT/UPDATE/DELETE/other)
            std::vector<HostVarWithInd> host_hvwi = extractHostVarsWithInd(sql_text);
            std::string parameterized = replaceHostVarsWithMarkers(multi_row ? expandDsArrayHostVars(sql_text) : sql_text);

            if (host_hvwi.empty() && !multi_row) {
                // Simple execution, no host variables
                emitIndent();
                out_ << "__sql_env.execDirect(\"" << escapeSqlForCpp(parameterized) << "\");\n";
            } else if (multi_row && !host_hvwi.empty()) {
                // Multi-row INSERT: loop N times with array element bindings (indicators not supported)
                emitIndent();
                out_ << "{\n";
                indent_++;
                emitIndent();
                out_ << "SQLHSTMT __hstmt = __sql_env.allocStmt();\n";
                emitIndent();
                out_ << "SQLPrepare(__hstmt, (SQLCHAR*)\"" << escapeSqlForCpp(parameterized) << "\", SQL_NTS);\n";
                emitIndent();
                out_ << "for (int __ri = 0; __ri < " << rows_var << "; __ri++) {\n";
                indent_++;
                emitIndent();
                out_ << "__sql_env.clearParamBufs();\n";
                std::vector<std::string> host_vars;
                for (auto& h : host_hvwi) host_vars.push_back(h.var);
                auto targets = multiRowTargets(host_vars);
                for (size_t i = 0; i < targets.size(); i++) {
                    emitIndent();
                    out_ << "__sql_env.bindParam(__hstmt, " << (i+1) << ", "
                         << targets[i].second << ");\n";
                }
                emitIndent();
                out_ << "SQLRETURN __erc = SQLExecute(__hstmt);\n";
                emitIndent();
                out_ << "__sql_env.updateStmtDiag(__hstmt, __erc);\n";
                emitIndent();
                out_ << "if (__erc != SQL_SUCCESS && __erc != SQL_SUCCESS_WITH_INFO) break;\n";
                indent_--;
                emitIndent();
                out_ << "}\n";
                emitIndent();
                out_ << "SQLFreeHandle(SQL_HANDLE_STMT, __hstmt);\n";
                indent_--;
                emitIndent();
                out_ << "}\n";
            } else {
                emitIndent();
                out_ << "{\n";
                indent_++;
                emitIndent();
                out_ << "SQLHSTMT __hstmt = __sql_env.allocStmt();\n";
                emitIndent();
                out_ << "__sql_env.clearParamBufs();\n";
                emitIndent();
                out_ << "SQLPrepare(__hstmt, (SQLCHAR*)\"" << escapeSqlForCpp(parameterized) << "\", SQL_NTS);\n";

                for (size_t i = 0; i < host_hvwi.size(); i++) {
                    if (host_hvwi[i].ind_var.empty()) {
                        emitSqlBindParam(host_hvwi[i].var, static_cast<int>(i + 1));
                    } else {
                        emitSqlBindParamWithInd(host_hvwi[i].var, host_hvwi[i].ind_var, static_cast<int>(i + 1));
                    }
                }

                emitIndent();
                out_ << "SQLRETURN __erc = SQLExecute(__hstmt);\n";
                emitIndent();
                out_ << "__sql_env.updateStmtDiag(__hstmt, __erc);\n";
                emitIndent();
                out_ << "SQLFreeHandle(SQL_HANDLE_STMT, __hstmt);\n";
                indent_--;
                emitIndent();
                out_ << "}\n";
            }
            break;
        }
    }
}

// Declarations come before executable code: in the main source section,
// every DCL-S/DS/C/PR/F/ENUM precedes the first calculation, and in a
// subprocedure every declaration precedes that procedure's first
// calculation. IBM i rejects a declaration after a calculation (RNF0724 in
// the main procedure, RNF0725 in a subprocedure: "The statement type is out
// of sequence"); rpgc used to accept one
// anywhere. Subroutines are calculations. Subprocedure definitions are
// neither — they follow the main section by design — and fixed-format
// I/O-spec layouts have spec-order rules of their own.
// EXEC SQL SET OPTION sets precompiler options, not something done at run
// time; it usually comes first in the source, ahead of the declarations.
static bool isSqlSetOption(const std::string& sql) {
    std::string up;
    for (char c : sql) up += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    size_t b = up.find_first_not_of(" \t\r\n");
    if (b == std::string::npos || up.compare(b, 3, "SET") != 0) return false;
    size_t o = up.find_first_not_of(" \t\r\n", b + 3);
    return o != std::string::npos && o > b + 3 && up.compare(o, 6, "OPTION") == 0;
}

static bool isDeclaration(const Statement* s) {
    if (auto* sql = dynamic_cast<const ExecSqlStmt*>(s)) return isSqlSetOption(sql->sql_text);
    return dynamic_cast<const DclS*>(s) || dynamic_cast<const DclDS*>(s) ||
           dynamic_cast<const DclC*>(s) || dynamic_cast<const DclPR*>(s) ||
           dynamic_cast<const DclF*>(s) || dynamic_cast<const DclEnum*>(s);
}

// A name declared twice in one scope -- two DCL-S, a DCL-S and a DCL-C, a
// field and an unqualified data structure's subfield, or a procedure's
// local and one of its parameters. The C++ compiler used to be the one to
// object. A procedure's local may share a global's name: it hides it.
static void checkDuplicateNames(const std::vector<std::unique_ptr<Statement>>& stmts,
                                const std::vector<ParamDecl>* params, const std::string& scope) {
    std::map<std::string, int> seen;   // name -> line first declared (0: a parameter)
    auto declare = [&](const std::string& name, int line) {
        if (name.empty() || name == "*N") return;
        auto it = seen.find(name);
        if (it == seen.end()) { seen[name] = line; return; }
        report_semantic_error(line, "The name " + name + " is already defined in " + scope +
            (it->second > 0 ? " (line " + std::to_string(it->second) + ")"
                            : std::string(" as a parameter")) +
            "; a name is declared once (IBM: RNF3316)");
    };
    if (params)
        for (const auto& p : *params) declare(p.name, 0);
    for (const auto& up : stmts) {
        const Statement* s = up.get();
        if (auto* d = dynamic_cast<const DclS*>(s)) declare(d->name, d->line);
        else if (auto* c = dynamic_cast<const DclC*>(s)) declare(c->name, c->line);
        else if (auto* ds = dynamic_cast<const DclDS*>(s)) {
            declare(ds->name, ds->line);
            if (!ds->qualified)
                for (const auto& f : ds->fields) declare(f.name, f.line > 0 ? f.line : ds->line);
        }
    }
}

static void checkDeclarationOrder(const std::vector<std::unique_ptr<Statement>>& stmts,
                                  const std::string& scope) {
    int firstCalc = 0;
    for (const auto& up : stmts) {
        const Statement* s = up.get();
        if (dynamic_cast<const DclProc*>(s) || dynamic_cast<const IRecordFormat*>(s) ||
            dynamic_cast<const ORecordFormat*>(s))
            continue;
        if (!isDeclaration(s)) {
            if (!firstCalc) firstCalc = s->line > 0 ? s->line : -1;
            continue;
        }
        if (firstCalc)
            // IBM numbers the two scopes separately: RNF0724 for the main
            // procedure, RNF0725 for a subprocedure.
            report_semantic_error(s->line, "The statement type is out of sequence for " + scope +
                ": declarations must come before its first executable statement" +
                (firstCalc > 0 ? " (line " + std::to_string(firstCalc) + ")" : std::string()) +
                "; move this declaration up (IBM: " +
                (scope == "the main procedure" ? "RNF0724" : "RNF0725") + ")");
    }
}

// Subroutines come last: once a procedure's first BEGSR appears, nothing but
// further subroutines may follow in it (the main procedure's subroutines
// end the mainline; a subprocedure's end the procedure). IBM i ignores
// each calculation after an ENDSR with RNF5005, severity 30; rpgc used to
// run it as mainline. Declarations there are RNF0724/0725's to report, and
// subprocedure definitions and fixed-format I/O layouts are not
// calculations.
static void checkSubroutinesLast(const std::vector<std::unique_ptr<Statement>>& stmts,
                                 const std::string& scope) {
    bool inSubroutines = false;
    for (const auto& up : stmts) {
        const Statement* s = up.get();
        if (dynamic_cast<const BegSR*>(s)) { inSubroutines = true; continue; }
        if (!inSubroutines || isDeclaration(s) || dynamic_cast<const DclProc*>(s) ||
            dynamic_cast<const IRecordFormat*>(s) || dynamic_cast<const ORecordFormat*>(s))
            continue;
        report_semantic_error(s->line, "Operation entry following ENDSR operation is not valid: "
            "subroutines must come after all other calculations in " + scope +
            "; move this statement above the first BEGSR (IBM: RNF5005)");
    }
}

void CodeGen::visit(Program& node) {
    debug_dump_ = node.debug_dump;
    nolenchk_ = node.nolenchk;
    checkDeclarationOrder(node.statements, "the main procedure");
    checkDuplicateNames(node.statements, nullptr, "the main source section");
    checkSubroutinesLast(node.statements, "the main procedure");
    // Store date/time format settings
    datfmt_ = node.datfmt;
    timfmt_ = node.timfmt;

    // *USER constant requires PSDS initialization
    if (node.uses_user_const || node.uses_progname) uses_psds_ = true;

    // Scan for EXEC SQL / XML-INTO / PSDS / RLA usage to set feature flags
    for (auto& stmt : node.statements) {
        if (dynamic_cast<ExecSqlStmt*>(stmt.get())) uses_sql_ = true;
        if (dynamic_cast<XmlIntoStmt*>(stmt.get())) uses_xml_ = true;
        if (auto* di = dynamic_cast<DataIntoStmt*>(stmt.get())) {
            if (isCsvParser(di->parser.get())) uses_csv_ = true; else uses_json_ = true;
        }
        if (auto* dg = dynamic_cast<DataGenStmt*>(stmt.get())) {
            if (isCsvParser(dg->parser.get())) uses_csv_ = true; else uses_json_ = true;
        }
        auto* ds = dynamic_cast<DclDS*>(stmt.get());
        if (ds && ds->is_psds) uses_psds_ = true;
        auto* dclf = dynamic_cast<DclF*>(stmt.get());
        if (dclf && dclf->usage == "DISK") uses_rla_ = true;
        if (dclf && dclf->usage == "DISK" && dclf->recordLen > 0) uses_flatfile_ = true;
        if (dclf && dclf->usage == "WORKSTN") {
            uses_dspf_ = true;
            dspf_includes_.push_back(dclf->name);
        }
        if (auto* irf = dynamic_cast<IRecordFormat*>(stmt.get())) {
            flat_input_formats_[irf->fileName].push_back(irf);
            uses_flatfile_ = true;
        }
        if (auto* orf = dynamic_cast<ORecordFormat*>(stmt.get())) {
            flat_output_formats_[orf->fileName].push_back(orf);
            uses_flatfile_ = true;
        }
        // Also check inside procedures, and procedures inside those
        std::function<void(DclProc*)> scanProc = [&](DclProc* proc) {
            for (auto& s : proc->body) {
                if (dynamic_cast<ExecSqlStmt*>(s.get())) uses_sql_ = true;
                if (dynamic_cast<XmlIntoStmt*>(s.get())) uses_xml_ = true;
                if (auto* di = dynamic_cast<DataIntoStmt*>(s.get())) {
                    if (isCsvParser(di->parser.get())) uses_csv_ = true; else uses_json_ = true;
                }
                if (auto* dg = dynamic_cast<DataGenStmt*>(s.get())) {
                    if (isCsvParser(dg->parser.get())) uses_csv_ = true; else uses_json_ = true;
                }
                if (auto* inner = dynamic_cast<DclProc*>(s.get())) scanProc(inner);
            }
        };
        if (auto* proc = dynamic_cast<DclProc*>(stmt.get())) scanProc(proc);
    }
    if (uses_rla_) {
        // Only activate RLA if at least one file has a schema in ext_file_descs_
        bool has_schema = false;
        for (auto& stmt : node.statements) {
            auto* dclf = dynamic_cast<DclF*>(stmt.get());
            if (dclf && dclf->usage == "DISK" && ext_file_descs_.count(dclf->name)) {
                has_schema = true;
                break;
            }
        }
        uses_rla_ = has_schema;
    }
    if (uses_rla_) uses_sql_ = true; // RLA piggybacks on SQL runtime

    out_ << "#include \"rpg_runtime.h\"\n";
    if (uses_dspf_) {
        out_ << "#include \"rpg_dspf_runtime.h\"\n";
    }
    if (uses_sql_) {
        out_ << "#include \"rpg_sql_runtime.h\"\n";
    }
    if (uses_xml_) {
        out_ << "#include \"rpg_xml_runtime.h\"\n";
    }
    if (uses_json_) {
        out_ << "#include \"rpg_json_runtime.h\"\n";
    }
    if (uses_csv_) {
        out_ << "#include \"rpg_csv_runtime.h\"\n";
    }
    if (uses_flatfile_) {
        out_ << "#include \"rpg_flatfile_runtime.h\"\n";
    }
    out_ << "#include <algorithm>\n";
    out_ << "#include <array>\n";
    out_ << "#include <cmath>\n";
    out_ << "#include <iostream>\n";
    out_ << "#include <string>\n";
    out_ << "#include <vector>\n";
    // The per-file display descriptors define the record-buffer structs.
    // They used to be included from visit(DclF&), i.e. in the middle of
    // main()'s body; they cannot stay there now that the declarations they
    // type live at file scope, and a header that itself includes <string>
    // must not land inside the anonymous namespace below.
    for (const auto& dn : dspf_includes_) {
        if (dspf_descs_.count(dn)) out_ << "#include \"" << dn << "_dspf.h\"\n";
    }

    // Emit date/time format configuration if non-default
    if (!datfmt_.empty()) {
        out_ << "static const std::string RPG_DATFMT = \"" << datfmt_ << "\";\n";
    }
    if (!timfmt_.empty()) {
        out_ << "static const std::string RPG_TIMFMT = \"" << timfmt_ << "\";\n";
    }

    // Categorize statements into DS definitions, procs/prototypes, and main body
    std::vector<Statement*> ds_stmts;
    std::vector<Statement*> main_stmts;
    std::vector<Statement*> proc_stmts;
    std::vector<Statement*> export_decls; // EXPORT/IMPORT vars go at file scope

    for (auto& stmt : node.statements) {
        if (dynamic_cast<DclProc*>(stmt.get()) || dynamic_cast<DclPR*>(stmt.get())) {
            proc_stmts.push_back(stmt.get());
        } else if (dynamic_cast<DclDS*>(stmt.get())) {
            ds_stmts.push_back(stmt.get());
        } else {
            // Check if this is an EXPORT or IMPORT DclS — goes at file scope
            auto* dcls = dynamic_cast<DclS*>(stmt.get());
            if (dcls) { global_dcls_[dcls->name] = dcls; global_decl_names_.insert(dcls->name); }
            if (dcls && (dcls->is_export || dcls->is_import)) {
                export_decls.push_back(stmt.get());
            } else {
                main_stmts.push_back(stmt.get());
            }
        }
    }

    // Emit DS struct definitions at file scope (needed for procedure params)
    indent_ = 0;
    for (auto* s : ds_stmts) {
        s->accept(*this);
    }

    // Emit EXPORT/IMPORT declarations at file scope
    for (auto* s : export_decls) {
        s->accept(*this);
    }

    // Emit global SQL env if needed
    if (uses_sql_) {
        out_ << "static RpgSqlEnv __sql_env;\n\n";
    }

    // Pre-collect all procedure/prototype signatures (needed for OVERLOAD wrapper generation)
    for (auto* s : proc_stmts) {
        if (auto* pr = dynamic_cast<DclPR*>(s)) {
            // An OVERLOAD prototype's signature is its return type: what a
            // call through it yields.
            {
                std::vector<std::shared_ptr<Expression>> d;
                for (const auto& prm : pr->interface.params) d.push_back(prm.dflt);
                proto_param_dflt_[pr->name] = d;
            }
            bool dep = proc_sigs_.count(pr->name) && proc_sigs_[pr->name].deprecated;
            std::string depMsg = dep ? proc_sigs_[pr->name].deprecated_msg : "";
            proc_sigs_[pr->name] = pr->interface;
            if (dep && !pr->interface.deprecated) {   // DEPRECATED on the DCL-PROC
                proc_sigs_[pr->name].deprecated = true;
                proc_sigs_[pr->name].deprecated_msg = depMsg;
            }
            if (!pr->overload_impls.empty()) overloads_[pr->name] = pr->overload_impls;
        } else if (auto* proc = dynamic_cast<DclProc*>(s)) {
            // DEPRECATED may be on the DCL-PR or the DCL-PROC; either counts.
            bool dep = proc_sigs_.count(proc->name) && proc_sigs_[proc->name].deprecated;
            std::string depMsg = dep ? proc_sigs_[proc->name].deprecated_msg : "";
            proc_sigs_[proc->name] = proc->interface;
            if (dep && !proc->interface.deprecated) {
                proc_sigs_[proc->name].deprecated = true;
                proc_sigs_[proc->name].deprecated_msg = depMsg;
            }
            std::function<void(DclProc*)> collect = [&](DclProc* outer) {
                for (auto& st : outer->body)
                    if (auto* inner = dynamic_cast<DclProc*>(st.get())) {
                        nested_proc_names_.insert(inner->name);
                        collect(inner);
                    }
            };
            collect(proc);
        }
    }

    // *ENTRY PLIST parameters become C++ reference parameters, and their
    // D-specs are then suppressed rather than declared (entry_params_).
    // That has to be settled before any declaration is emitted, because the
    // declarations now go to file scope ahead of the procedures.
    std::string entry_params_str;
    bool entry_ok = true;
    if (!node.entry_params.empty()) {
        std::map<std::string, DclS*> decls;
        for (auto* st : main_stmts)
            if (auto* d = dynamic_cast<DclS*>(st)) decls[d->name] = d;
        for (size_t i = 0; i < node.entry_params.size(); i++) {
            const std::string& pname = node.entry_params[i].name;
            auto dit = decls.find(pname);
            if (dit == decls.end()) {
                report_semantic_error(node.entry_params[i].line,
                    "*ENTRY PLIST: parameter '" + pname +
                    "' is not a declared standalone field — a caller passes it by address, "
                    "so its type has to come from a D-spec in this member");
                entry_ok = false;
                continue;
            }
            entry_params_.insert(pname);
            if (!entry_params_str.empty()) entry_params_str += ", ";
            entry_params_str += typeToString(dit->second->type, dit->second->length, dit->second->digits) + "& " + pname;
        }
    }

    // Module globals.
    //
    // RPG scopes everything declared in the main source section to the whole
    // module: a subprocedure sees it, and so does the mainline. These used to
    // be emitted as locals of main(), which made them invisible to every
    // subprocedure — `gcount = gcount + 1` inside a DCL-PROC came out as
    // "use of undeclared identifier". Emitting them at file scope, ahead of
    // the procedures that reference them, is what gives them the lifetime and
    // visibility RPG says they have.
    //
    // The anonymous namespace gives internal linkage, which matters once more
    // than one module is linked together (NOMAIN/EXPORT): two modules that
    // each declare a field called I must not collide. Genuinely shared
    // variables go through EXPORT/IMPORT above, outside this namespace.
    std::vector<Statement*> global_decls;
    std::vector<Statement*> main_body;
    for (auto* st : main_stmts) {
        if (dynamic_cast<DclS*>(st) || dynamic_cast<DclC*>(st) || dynamic_cast<DclF*>(st))
            global_decls.push_back(st);
        else
            main_body.push_back(st);
    }
    main_stmts.swap(main_body);

    out_ << "\nnamespace { // module globals — visible to every subprocedure\n";
    indent_ = 0;
    at_file_scope_ = true;
    out_ << "RpgInd rpg_indicators[100] = {};\n";
    out_ << "bool rpg_inlr = false;   // *INLR\n";

    // DS instances. Only the declaration belongs out here; anything that has
    // to *run* (a vector's reserve, PSDS field initialisation) stays in main.
    for (auto* s : ds_stmts) {
        auto* ds = dynamic_cast<DclDS*>(s);
        // TEMPLATE: the struct type exists for LIKEDS to name, but there is
        // no data structure of this name to store into.
        if (ds->is_template || !ds->based_ptr.empty()) continue;
        std::string type_name = ds->like_ds.empty() ? ds->name + "_t" : ds->like_ds + "_t";
        if (ds->dim > 0 && (ds->dim_type == 1 || ds->dim_type == 2)) {
            out_ << "std::vector<" << type_name << "> " << ds->name << ";\n";
        } else if (ds->dim > 0) {
            out_ << "std::array<" << type_name << ", " << ds->dim << "> " << ds->name << ";\n";
        } else {
            out_ << type_name << " " << ds->name << ";\n";
        }
        emitDebugAlias(ds->name);
    }
    // *INLR and *IN01-*IN99, under names a debugger can take: inlr, in[50].
    {
        auto taken = [&](const std::string& n) {
            if (global_decl_names_.count(n)) return true;
            for (auto* s : ds_stmts) if (static_cast<DclDS*>(s)->name == n) return true;
            return false;
        };
        if (!taken("INLR")) emitDebugAlias("inlr", "rpg_inlr");
        if (!taken("IN"))   emitDebugAlias("in", "rpg_indicators");
    }

    for (auto* s : global_decls) {
        emitLineDirective(s->line);
        s->accept(*this);
    }
    emitGeneratedLine();
    // BASED data structures, after the fields their pointers may be.
    for (auto* s : ds_stmts) {
        auto* ds = dynamic_cast<DclDS*>(s);
        if (!ds->based_ptr.empty() && !ds->is_template) {
            emitBasedDsInstance(*ds);
            emitDebugAlias(ds->name);
        }
    }
    // INZ on the program's data structures: run before main, after every
    // global and constant an initial value could name.
    for (auto* s : ds_stmts) {
        auto* ds = dynamic_cast<DclDS*>(s);
        bool dft = false, subf = false;
        const DclDS* layout = dsInitPlan(*ds, dft, subf);
        if (!layout || (ds->dim > 0 && ds->dim_type != 0)) continue;
        std::ostringstream body;
        std::swap(body, out_);
        indent_ = 1;
        emitDsInit(ds->name, ds->like_ds.empty() ? ds->name : ds->like_ds, *layout,
                   dft, subf, ds->dim > 0);
        indent_ = 0;
        std::swap(body, out_);
        if (!body.str().empty())
            out_ << "const bool __rpg_inz_" << ds->name << " = [] {\n" << body.str()
                 << "    return true;\n}();\n";
    }
    // The PSDS's subfields, copied from the runtime's program status by the
    // position each starts at: at program start, and again wherever an
    // error is handled (visit(MonitorStmt), the *PSSR), so they read the
    // status and exception of the error being handled, as on IBM i.
    if (uses_psds_) {
        out_ << "void rpg_psds_fill() {\n";
        for (auto* s : ds_stmts) {
            auto* ds = dynamic_cast<DclDS*>(s);
            if (!ds->is_psds || ds->dim != 0) continue;
            for (auto& f : ds->fields) {
                if (f.pos <= 0) continue;
                bool is_numeric = (f.type == RPGType::INT10 || f.type == RPGType::PACKED ||
                                   f.type == RPGType::ZONED || f.type == RPGType::FLOAT8 ||
                                   f.type == RPGType::UNS);
                std::string src = is_numeric
                    ? "static_cast<double>(rpg_psds_field_int(" + std::to_string(f.pos) + "))"
                    : "rpg_psds_field_str(" + std::to_string(f.pos) + ")";
                out_ << "    " << ds->name << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals, src) << ";\n";
            }
        }
        out_ << "}\n";
    }
    at_file_scope_ = false;
    // The mainline's header and set-up are the compiler's: credited to the
    // last declaration, a breakpoint on the first statement's line or two
    // stopped there before any statement had run.
    emitGeneratedLine();
    out_ << "} // namespace\n\n";

    // Split the mainline's subroutines out of its executable statements.
    // They are emitted as file-scope functions below; forward-declaring the
    // whole set here is what lets EXSR resolve in either direction, and lets
    // two subroutines call each other.
    std::vector<Statement*> sr_stmts;
    Statement* inzsr_stmt = nullptr;
    Statement* pssr_stmt = nullptr;
    {
        std::vector<Statement*> rest;
        for (auto* st : main_stmts) {
            auto* bsr = dynamic_cast<BegSR*>(st);
            if (bsr && bsr->name == "*INZSR")      inzsr_stmt = st;
            else if (bsr && bsr->name == "*PSSR")  pssr_stmt  = st;
            else if (bsr)                          sr_stmts.push_back(st);
            else                                   rest.push_back(st);
        }
        main_stmts.swap(rest);
    }
    {
        std::vector<Statement*> all_srs = sr_stmts;
        if (pssr_stmt)  all_srs.push_back(pssr_stmt);
        if (inzsr_stmt) all_srs.push_back(inzsr_stmt);
        for (auto* st : all_srs) {
            out_ << "static void sr_"
                 << sanitizeSRName(static_cast<BegSR*>(st)->name) << "();\n";
        }
        if (!all_srs.empty()) out_ << "\n";
    }

    // A procedure with no DCL-PR may be called before it is defined, as on
    // IBM i, so each is declared ahead of every procedure body -- the same
    // signature visit(DclProc) gives its definition.
    {
        std::set<std::string> prototyped;
        for (auto* s : proc_stmts)
            if (auto* pr = dynamic_cast<DclPR*>(s)) prototyped.insert(pr->name);
        bool any = false;
        for (auto* s : proc_stmts) {
            auto* proc = dynamic_cast<DclProc*>(s);
            if (!proc || prototyped.count(proc->name)) continue;
            const auto& in = proc->interface;
            out_ << (in.has_return ? typeToString(in.return_type, 0, in.return_digits) : "void")
                 << " " << proc->name << "(";
            for (size_t i = 0; i < in.params.size(); i++)
                out_ << (i ? ", " : "") << paramTypeToString(in.params[i]);
            bool nopass = std::any_of(in.params.begin(), in.params.end(),
                                      [](const ParamDecl& p) { return p.nopass; });
            if (nopass) out_ << ", int _rpg_parms";
            out_ << ");\n";
            any = true;
        }
        if (any) out_ << "\n";
    }

    // Emit prototypes, then OVERLOAD dispatchers, then procedures. A
    // dispatcher calls its candidates by name, so it comes after every
    // prototype, wherever in the source its own DCL-PR sits.
    auto isOverload = [](Statement* s) {
        auto* pr = dynamic_cast<DclPR*>(s);
        return pr && !pr->overload_impls.empty();
    };
    for (auto* s : proc_stmts)
        if (dynamic_cast<DclPR*>(s) && !isOverload(s)) s->accept(*this);
    for (auto* s : proc_stmts)
        if (isOverload(s)) s->accept(*this);
    // Each procedure starts at its DCL-PROC line: a breakpoint there stops
    // on entry, as on IBM i. Its header used to be credited to whatever RPG
    // line came before it.
    for (auto* s : proc_stmts)
        if (!dynamic_cast<DclPR*>(s)) {
            emitLineDirective(s->line);
            s->accept(*this);
            emitGeneratedLine();
        }

    // Subroutine definitions, after the procedures so a subroutine may call
    // one, and after the globals it reads.
    if (!sr_stmts.empty() || pssr_stmt || inzsr_stmt) {
        sr_at_file_scope_ = true;
        indent_ = 0;
        for (auto* st : sr_stmts) { emitLineDirective(st->line); st->accept(*this); emitGeneratedLine(); }
        if (pssr_stmt)  { emitLineDirective(pssr_stmt->line);  pssr_stmt->accept(*this); emitGeneratedLine(); }
        if (inzsr_stmt) { emitLineDirective(inzsr_stmt->line); inzsr_stmt->accept(*this); emitGeneratedLine(); }
        sr_at_file_scope_ = false;
        out_ << "\n";
    }

    // NOMAIN: no main() function
    if (node.nomain) {
        if (!shared_program_.empty())
            report_semantic_error(1, "rpgc -shared builds a program for others to call, which "
                "needs a main procedure; this module is NOMAIN");
        return;
    }

    // MAIN(procname): emit a main() that calls the named procedure
    if (!node.main_proc.empty()) {
        out_ << (shared_program_.empty() ? "int main() {\n" : "static int rpg_program_main() {\n");
        out_ << "    " << node.main_proc << "();\n";
        out_ << "    return " << mainEnd() << ";\n";
        out_ << "}\n";
        if (!shared_program_.empty()) emitProgramExport(node);
        return;
    }

    // *ENTRY PLIST: the mainline becomes a callable function rather than
    // an int main(). RPG passes parameters by address, so each is a T& —
    // the same signature a caller's traditional CALL synthesizes from its
    // own PARM operands, which is what lets the two link. The parameters
    // are declared by ordinary D-specs too, so their local declarations
    // are suppressed below (entry_params_) and the C++ parameter is the
    // one storage location, exactly as p.929 describes.
    if (!node.entry_params.empty()) {
        if (!entry_ok) return;
        out_ << "void " << (shared_program_.empty() ? node.entry_name : "rpg_program_entry")
             << "(" << entry_params_str << ") {\n";
        out_ << "    RpgSrReturnScope __sr_scope;\n";
        void_return_ = true;
    } else if (!shared_program_.empty()) {
        // A called program: its mainline, called by the exported function
        // (emitProgramExport).
        out_ << "static int rpg_program_main() {\n";
        out_ << "    RpgSrReturnScope __sr_scope;\n";
        if (uses_psds_) out_ << "    rpg_psds_init(\"" << shared_program_ << "\");\n";
    } else if (uses_psds_) {
        // Emit main (use argc/argv when PSDS is declared)
        out_ << "int main(int argc, char* argv[]) {\n";
        out_ << "    (void)argc;\n";
        out_ << "    rpg_psds_init(argv[0]);\n";
    } else {
        out_ << "int main() {\n";
    }
    indent_ = 1;
    emitGlobalDebugAliases();

    // Anything a file-scope declaration needed to *run* rather than declare.
    for (const auto& dline : deferred_init_) {
        emitIndent();
        out_ << dline << "\n";
    }

    // The DS instances themselves are declared at file scope above; what is
    // left here is the part that has to execute.
    for (auto* s : ds_stmts) {
        auto* ds = dynamic_cast<DclDS*>(s);
        if (ds->dim > 0 && (ds->dim_type == 1 || ds->dim_type == 2)) {
            emitIndent();
            out_ << ds->name << ".reserve(" << ds->dim << ");\n";
        }
        // A PSDS's subfields are filled from the runtime (rpg_psds_fill).
    }
    if (uses_psds_) { emitIndent(); out_ << "rpg_psds_fill();\n"; }

    // Subroutines were split out and defined at file scope above; what is
    // left in main_stmts is the mainline's executable statements.
    std::vector<Statement*>& exec_stmts = main_stmts;

    // 1.5 Auto-connect from rpgc.conf (if DSN provided and program uses SQL or RLA)
    if (!conf_dsn_.empty() && uses_sql_) {
        emitIndent();
        out_ << "__sql_env.connectStr(\"" << conf_dsn_ << "\");\n";
    }

    for (auto& f : deferred_flat_opens_) {
        emitIndent();
        out_ << f << "_open = " << f << "_ff.open(" << flat_paths_[f] << ", "
             << flat_record_len_[f] << ");\n";
    }

    // Emit RAII auto-disconnect guard (fires before any return)
    if (uses_sql_) {
        emitIndent();
        out_ << "struct __SqlGuard { ~__SqlGuard() { __sql_env.disconnect(); } } __sql_guard;\n";
    }

    // dspf_init: open display file descriptor(s) for each WORKSTN file
    if (uses_dspf_) {
        for (auto& [fname, df] : file_defs_) {
            if (df->usage != "WORKSTN") continue;
            if (!dspf_descs_.count(fname)) continue;
            emitIndent();
            out_ << "dspf_init(\"" << fname << ".dspfd\");\n";
        }
        emitIndent();
        out_ << "struct __DspfGuard { ~__DspfGuard() { dspf_close(); } } __dspf_guard;\n";
    }

    // *INZSR runs before any executable statement of the mainline.
    if (inzsr_stmt) {
        emitIndent();
        out_ << "sr__INZSR();\n";
    }

    // *ENTRY PLIST PARM factor 1 (SC09-2508 p.929 step 3): "in the called
    // procedure, after it receives control and after any normal program
    // initialization, the contents of the result field of a PARM operation
    // are copied into the factor 1 field" — hence after *INZSR, before any
    // executable statement.
    for (const auto& ep : node.entry_params) {
        if (ep.target.empty()) continue;
        emitIndent();
        out_ << ep.target << " = " << ep.name << ";\n";
    }
    // *ENTRY PLIST PARM factor 2 (p.929 step 4): copied into the parameter
    // when control returns to the caller, by whichever exit (RpgOnReturn).
    {
        std::string copies;
        for (const auto& ep : node.entry_params) {
            if (ep.source.empty()) continue;
            const std::string& f2 = ep.source;
            std::string value;
            if (f2.front() == '\'') {
                // A character literal, its doubled quotes undone.
                std::string text = f2.size() >= 2 ? f2.substr(1, f2.size() - 2) : std::string();
                std::string lit;
                for (size_t i = 0; i < text.size(); i++) {
                    if (text[i] == '\'' && i + 1 < text.size() && text[i + 1] == '\'') i++;
                    lit += text[i];
                }
                value = "std::string(\"" + cppEscape(lit) + "\")";
            } else if (isdigit((unsigned char)f2.front()) || f2.front() == '-' || f2.front() == '.') {
                value = f2;
            } else if (var_types_.count(f2)) {
                value = f2;
            } else {
                report_semantic_error(ep.line, "*ENTRY PLIST: PARM factor 2 '" + f2 +
                    "' is neither a declared field nor a literal");
                continue;
            }
            copies += " " + ep.name + " = " + value + ";";
        }
        if (!copies.empty()) {
            emitIndent();
            out_ << "RpgOnReturn __entry_return([&] {" << copies << " });\n";
        }
    }

    // 4. Emit remaining executable statements — wrap in try/catch if *PSSR exists
    if (pssr_stmt) {
        emitIndent(); out_ << "try {\n"; indent_++;
    }
    // The RPG cycle: with no primary file, a program that reaches the end of
    // its calculations with LR off runs them again, as on IBM i; LR on, or
    // RETURN, ends it. *INZSR and the *ENTRY copies above run once.
    bool cycle = !exec_stmts.empty();
    if (cycle) { emitIndent(); out_ << "do {\n"; indent_++; }
    for (auto* s : exec_stmts) {
        emitLineDirective(s->line);
        s->accept(*this);
    }
    emitNoLine();
    if (cycle) { indent_--; emitIndent(); out_ << "} while (!rpg_inlr);\n"; }
    if (pssr_stmt) {
        indent_--; emitIndent(); out_ << "} catch (const RpgCallerEscape&) { throw; } catch (...) {\n";
        indent_++;
        if (uses_psds_) { emitIndent(); out_ << "rpg_psds_sync(); rpg_psds_fill();\n"; }
        // Reaching the *PSSR's ENDSR (no RETURN) ends the program in error,
        // as on IBM i (RNX9001); a RETURN in it ends the program normally.
        emitIndent(); out_ << "sr__PSSR();\n";
        emitIndent();
        if (void_return_) out_ << "if (rpg_sr_returned) return;\n";
        else out_ << "if (rpg_sr_returned) return " << mainEnd() << ";\n";
        emitIndent(); out_ << "rpg_pssr_ended();\n";
        indent_--; emitIndent(); out_ << "}\n";
    }
    // The program's exit status (rpg_main_end): 0, unless a halt indicator
    // is on or the program set one.
    if (!void_return_) { emitIndent(); out_ << "return " << mainEnd() << ";\n"; }
    out_ << "}\n";
    emitGeneratedLine();
    void_return_ = false;
    if (!shared_program_.empty()) emitProgramExport(node);
}

// OPTIONS(*NOPASS) on a parameter passed by reference needs the callee to
// receive "no argument" for a reference, which this compiler has no
// representation for yet (a C++ reference cannot be absent; *OMIT uses a
// pointer, and its call sites only handle *OMIT itself). VALUE and CONST
// parameters are copies and default cleanly. Say so rather than emit C++
// that doesn't compile.
// A character argument as OPTIONS(*TRIM), *UPPER and *LOWER have it on
// entry: blanks trimmed from both ends, as on IBM i, and upper- or
// lower-cased (OpenRPG extensions). The value is then fitted to the
// parameter as usual, so a trimmed CHAR(n) is padded again on the right.
static std::string convertedArg(const ParamDecl& p, std::string v) {
    if (p.trim_opt) v = "rpg_trim(" + v + ")";
    if (p.upper_opt) v = "rpg_upper(" + v + ")";
    if (p.lower_opt) v = "rpg_lower(" + v + ")";
    return v;
}

static void checkParamOptions(const std::vector<ParamDecl>& params, const std::string& proc) {
    for (auto& p : params) {
        if (p.trim_opt || p.upper_opt || p.lower_opt) {
            const char* opt = p.upper_opt ? "*UPPER" : p.lower_opt ? "*LOWER" : "*TRIM";
            bool chars = p.likeds.empty() && (p.type == RPGType::CHAR || p.type == RPGType::VARCHAR);
            if (!chars || !(p.is_const || p.by_value) || p.omit)
                report_semantic_error(0, "parameter " + p.name + " of " + proc + ": OPTIONS(" +
                    opt + ") is for a character parameter passed CONST or VALUE, without *OMIT");
            if (p.upper_opt && p.lower_opt)
                report_semantic_error(0, "parameter " + p.name + " of " + proc +
                    ": OPTIONS(*UPPER) and OPTIONS(*LOWER) cannot both be given");
        }
        if (p.nopass && !p.by_value && !p.is_const && !p.omit && p.likeds.empty())
            report_semantic_error(0, "parameter " + p.name + " of " + proc +
                ": OPTIONS(*NOPASS) on a parameter passed by reference is not supported "
                "yet; declare it VALUE or CONST (see TODO.md)");
        // *OMIT passes a null address; a VALUE parameter has none to pass.
        if (p.omit && p.by_value)
            report_semantic_error(0, "parameter " + p.name + " of " + proc + ": OPTIONS(*OMIT) "
                "is not valid for a parameter passed by value; make it CONST (IBM: RNF3753)");
    }
}

void CodeGen::visit(DclPR& node) {
    checkParamOptions(node.interface.params, node.name);
    // A program is not a C++ function to declare: it is found when called.
    // A program receives its parameters in IBM i's formats, each a fixed size.
    if (!node.extpgm.empty())
        for (const auto& p : node.interface.params)
            if (p.type == RPGType::VARCHAR && p.length == 0 && p.likeds.empty())
                report_semantic_error(node.line, "Parameter " + p.name + " of program " +
                    node.name + " needs a length: a program's parameters have a fixed size, so "
                    "CHAR with no length is for procedures");
    if (!node.extpgm.empty()) {
        pgm_protos_[node.name] = &node;
        uses_pgm_calls_ = true;
        return;
    }
    // OVERLOAD: every candidate returns what the overloaded prototype does
    // (IBM: RNF3244). A call normally goes straight to the one candidate it
    // fits (resolveOverload); the inline wrappers below serve the calls
    // whose argument types codegen cannot tell, and leave the choice to C++.
    if (!node.overload_impls.empty()) {
        // A return type as RPG spells it: INT(10), PACKED(9:2), VARCHAR(30).
        auto retText = [](const ProcInterface& p) -> std::string {
            if (!p.has_return) return "*NONE";
            auto n = [](int v) { return std::to_string(v); };
            switch (p.return_type) {
                case RPGType::CHAR:      return "CHAR(" + n(p.return_length) + ")";
                case RPGType::VARCHAR:   return "VARCHAR(" + n(p.return_length) + ")";
                case RPGType::INT10:     return "INT(" + n(p.return_digits ? p.return_digits : 10) + ")";
                case RPGType::UNS:       return "UNS(" + n(p.return_digits ? p.return_digits : 10) + ")";
                case RPGType::PACKED:    return "PACKED(" + n(p.return_digits) + ":" + n(p.return_decimals) + ")";
                case RPGType::ZONED:     return "ZONED(" + n(p.return_digits) + ":" + n(p.return_decimals) + ")";
                case RPGType::FLOAT4:    return "FLOAT(4)";
                case RPGType::FLOAT8:    return "FLOAT(8)";
                case RPGType::IND:       return "IND";
                case RPGType::DATE:      return "DATE";
                case RPGType::TIME:      return "TIME";
                case RPGType::TIMESTAMP: return "TIMESTAMP";
                case RPGType::POINTER:   return "POINTER";
                default:                 return "another type";
            }
        };
        for (auto& impl : node.overload_impls) {
            auto it = proc_sigs_.find(impl);
            if (it == proc_sigs_.end()) {
                report_semantic_error(node.line, "OVERLOAD(" + impl + ") of " + node.name +
                    ": " + impl + " is not a prototyped procedure");
                continue;
            }
            const ProcInterface& c = it->second;
            const ProcInterface& o = node.interface;
            bool same = c.has_return == o.has_return &&
                (!c.has_return || (c.return_type == o.return_type &&
                                   c.return_length == o.return_length &&
                                   c.return_digits == o.return_digits &&
                                   c.return_decimals == o.return_decimals));
            if (!same)
                report_semantic_error(node.line, "Return type " + retText(c) + " of " + impl +
                    " does not match type " + retText(o) + " of overloaded prototype " +
                    node.name + ": every candidate must return the overload's type (IBM: RNF3244)");
        }
        for (auto& impl : node.overload_impls) {
            auto it = proc_sigs_.find(impl);
            if (it == proc_sigs_.end()) continue;
            const ProcInterface& sig = it->second;
            std::string ret = sig.has_return ? typeToString(sig.return_type, 0, sig.return_digits) : "void";
            out_ << "inline " << ret << " " << node.name << "(";
            for (size_t i = 0; i < sig.params.size(); i++) {
                if (i > 0) out_ << ", ";
                out_ << paramTypeToString(sig.params[i]) << " __p" << i;
            }
            out_ << ") { ";
            if (sig.has_return) out_ << "return ";
            out_ << impl << "(";
            for (size_t i = 0; i < sig.params.size(); i++) {
                if (i > 0) out_ << ", ";
                out_ << "__p" << i;
            }
            out_ << "); }\n";
        }
        return;
    }

    bool has_nopass = std::any_of(node.interface.params.begin(), node.interface.params.end(),
                                  [](const ParamDecl& p) { return p.nopass; });
    bool has_omit = std::any_of(node.interface.params.begin(), node.interface.params.end(),
                                 [](const ParamDecl& p) { return p.omit; });
    if (has_nopass) {
        nopass_procs_.insert(node.name);
    }
    if (has_nopass || has_omit) {
        nopass_proc_params_[node.name] = node.interface.params;
    }

    // Determine the C++ function name
    std::string cppName = node.name;
    if (!node.extproc.empty()) {
        cppName = node.extproc;
        // Track the mapping: RPG name → C++ name
        extproc_map_[node.name] = node.extproc;
    } else if (!node.extpgm.empty()) {
        cppName = node.extpgm;
        extproc_map_[node.name] = node.extpgm;
    }

    // Emit C++ forward declaration
    std::string ret = node.interface.has_return
        ? typeToString(node.interface.return_type, 0, node.interface.return_digits) : "void";
    out_ << ret << " " << cppName << "(";
    for (size_t i = 0; i < node.interface.params.size(); i++) {
        if (i > 0) out_ << ", ";
        out_ << paramTypeToString(node.interface.params[i])
             << " " << node.interface.params[i].name;
        if (node.interface.params[i].nopass) {
            out_ << " = " << paramTypeDefault(node.interface.params[i]);
        }
    }
    if (has_nopass) {
        out_ << ", int _rpg_parms = " << countRequiredParams(node.interface.params);
    }
    out_ << ");\n";
    if (!node.extpgm.empty()) {
        out_ << "// EXTPGM: " << node.name << " → " << node.extpgm << "\n";
    }
}

void CodeGen::visit(DclProc& node) {
    checkParamOptions(node.interface.params, node.name);
    checkDeclarationOrder(node.body, "procedure " + node.name);
    checkDuplicateNames(node.body, &node.interface.params, "procedure " + node.name);
    checkSubroutinesLast(node.body, "procedure " + node.name);
    bool has_nopass = std::any_of(node.interface.params.begin(), node.interface.params.end(),
                                  [](const ParamDecl& p) { return p.nopass; });

    std::string ret = node.interface.has_return
        ? typeToString(node.interface.return_type, 0, node.interface.return_digits) : "void";

    // A procedure inside a procedure (an OpenRPG extension) is a lambda in
    // its parent, assigned to a std::function the parent declared with its
    // subroutines, so it sees the parent's locals and parameters, can be
    // called anywhere in the parent, and can call itself. Everything this
    // visit sets for the procedure it emits is the parent's again after.
    bool nested = proc_depth_ > 0;
    struct Saved {
        bool in_procedure, void_return, has_nopass;
        int parm_count, indent;
        std::string proc_name;
        FieldAttrs ret_attrs;
        std::set<std::string> const_params;
    } parent{in_procedure_, void_return_, has_nopass_params_, current_proc_parm_count_, indent_,
             current_proc_name_, current_return_attrs_, const_params_};
    int base = nested ? indent_ : 0;
    if (nested) {
        if (has_nopass)
            report_semantic_error(node.line, "Procedure " + node.name + " is inside procedure " +
                current_proc_name_ + ", so it cannot have *NOPASS parameters");
        if (node.is_export)
            report_semantic_error(node.line, "Procedure " + node.name + " is inside procedure " +
                current_proc_name_ + ", so it cannot be EXPORTed");
        has_nopass = false;
    }
    proc_depth_++;
    // The parent's own nested procedures are callable throughout it.
    auto saved_sigs = proc_sigs_;
    for (auto& s : node.body)
        if (auto* inner = dynamic_cast<DclProc*>(s.get())) proc_sigs_[inner->name] = inner->interface;

    void_return_ = !node.interface.has_return;
    if (nested) {
        emitIndent();
        out_ << node.name << " = [&](";
    } else {
        out_ << ret << " " << node.name << "(";
    }
    for (size_t i = 0; i < node.interface.params.size(); i++) {
        if (i > 0) out_ << ", ";
        out_ << paramTypeToString(node.interface.params[i])
             << " " << cppParamName(node.interface.params[i]);
        // Don't emit default values here - they go in the prototype (DclPR)
    }
    if (has_nopass) {
        out_ << ", int _rpg_parms";
    }
    out_ << (nested ? ") -> " + ret + " {\n" : ") {\n");
    // Its set-up (parameter copies, the try) is the DCL-PROC line's too, so
    // a breakpoint there stops on entry, before the first statement.
    emitLineDirective(node.line);
    indent_ = base + 1;
    in_procedure_ = true;
    const DclProc* saved_proc_node = current_proc_node_;
    current_proc_node_ = &node;
    const_params_.clear();
    // A procedure's own declarations are local to it. The attribute tables
    // are flat maps keyed by name, so without this a local that shares a
    // global's name replaced the global's entry for the rest of the
    // compile, and the mainline was generated against the local's type —
    // harmless while nothing acted on the entry, but assignment now fits
    // values to it, so a global INT(10) RESULT was being fitted as the
    // VARCHAR(100) RESULT of a procedure emitted before main().
    auto saved_types    = var_types_;
    auto saved_lengths  = var_lengths_;
    auto saved_digits   = var_digits_;
    auto saved_decimals = var_decimals_;
    auto saved_arrays   = array_vars_;
    auto saved_unqual   = unqualified_subfields_;
    auto saved_likeds_params = likeds_params_;
    auto saved_proc_params = proc_params_;

    // Parameters are declared fields like any other. Registering them lets
    // EVAL fit a value assigned to one. A VALUE parameter is RPG's own
    // copy of the argument converted to the declared type, so it is fitted
    // on entry: CHAR(10) VALUE passed 'AB' holds 'AB' plus eight blanks. A
    // by-reference parameter is the caller's storage, already its caller's
    // declared shape, and is left alone. (*OMIT parameters are pointers
    // and LIKEDS ones whole structures; neither is a scalar to fit.)
    // DEFAULT(value): from the DCL-PI, or else from the procedure's DCL-PR.
    auto paramDefault = [&](size_t i) -> std::shared_ptr<Expression> {
        if (node.interface.params[i].dflt) return node.interface.params[i].dflt;
        auto pd = proto_param_dflt_.find(node.name);
        if (pd != proto_param_dflt_.end() && i < pd->second.size()) return pd->second[i];
        return nullptr;
    };
    auto saved_omit_defaulted = omit_defaulted_;
    for (size_t pi = 0; pi < node.interface.params.size(); pi++) {
        auto& p = node.interface.params[pi];
        std::shared_ptr<Expression> dflt = paramDefault(pi);
        if (dflt && !p.nopass && !p.omit)
            report_semantic_error(node.line, "parameter " + p.name + " of " + node.name +
                ": DEFAULT is for a parameter that can be left out, with OPTIONS(*NOPASS) "
                "or OPTIONS(*OMIT)");
        // An *OMIT parameter with a DEFAULT, omitted, points at a local
        // holding the default; %OMITTED still says it was omitted.
        if (dflt && p.omit && p.likeds.empty()) {
            std::string t = typeToString(p.type, p.length, p.digits);
            emitIndent(); out_ << "bool __omitted_" << p.name << " = (" << p.name << " == nullptr);\n";
            emitIndent(); out_ << t << " __dflt_" << p.name << " = "
                               << fitValue(p.type, p.length, p.decimals, t + "(" + emitExpr(*dflt) + ")")
                               << ";\n";
            emitIndent(); out_ << "if (" << p.name << " == nullptr) " << p.name << " = &__dflt_"
                               << p.name << ";\n";
            omit_defaulted_.insert(p.name);
        }
        proc_params_.insert(p.name);
        if (!p.likeds.empty()) likeds_params_[p.name] = p.likeds;
        if (!p.likeds.empty() && p.is_const) const_params_.insert(p.name);
        if (p.omit || !p.likeds.empty()) continue;
        // A *NOPASS parameter not passed has its DEFAULT.
        std::string given = std::to_string(pi + 1);
        std::string dfltVal = dflt && p.nopass
            ? typeToString(p.type, p.length, p.digits) + "(" + emitExpr(*dflt) + ")" : "";
        var_types_[p.name]    = p.type;
        var_lengths_[p.name]  = p.length;
        var_digits_[p.name]   = p.digits;
        var_decimals_[p.name] = p.decimals;
        if (p.is_const && !p.by_value) {
            // CONST: the body sees a read-only value of the declared type.
            // On IBM i a temporary of that type is made when the argument
            // doesn't already match — CHAR(10) CONST passed 'AB' holds 'AB'
            // plus eight blanks — so the incoming reference is fitted into
            // a const local under the parameter's own name.
            const_params_.insert(p.name);
            FieldAttrs pa = attrsOfName(p.name);
            emitIndent();
            std::string arg = convertedArg(p, cppParamName(p));
            if (!dfltVal.empty())
                arg = "(_rpg_parms >= " + given + " ? " + typeToString(p.type, p.length, p.digits) +
                      "(" + arg + ") : " + dfltVal + ")";
            out_ << "const " << typeToString(p.type, p.length, p.digits) << " " << p.name << " = "
                 << fitValue(pa, arg, FitMode::Overflow) << ";\n";
            continue;
        }
        if (!p.by_value) continue;
        FieldAttrs pa = attrsOfName(p.name);
        std::string fitted = fitValue(pa, convertedArg(p, p.name), FitMode::Overflow);
        if (fitted != p.name) { emitIndent(); out_ << p.name << " = " << fitted << ";\n"; }
        if (!dfltVal.empty()) {
            emitIndent();
            out_ << "if (_rpg_parms < " << given << ") " << p.name << " = "
                 << fitValue(pa, dfltVal, FitMode::Overflow) << ";\n";
        }
    }
    // An error that leaves a procedure reaches its caller as status 202,
    // "called program or procedure failed" (IBM i; test239, test310). Fitting
    // the arguments above is part of the call, so an error there keeps its
    // own status (103 for a VALUE parameter too small: test239).
    emitIndent(); out_ << "try {\n";
    indent_ = base + 2;
    for (const auto& p : node.interface.params) emitDebugAlias(p.name);
    if (std::any_of(node.body.begin(), node.body.end(),
                    [](const std::unique_ptr<Statement>& s) { return dynamic_cast<BegSR*>(s.get()); })) {
        emitIndent(); out_ << "bool __sr_ret = false;\n";
        if (!void_return_) { emitIndent(); out_ << ret << " __sr_val{};\n"; }
    }
    current_return_attrs_ = FieldAttrs{};
    if (node.interface.has_return) {
        current_return_attrs_.known    = true;
        current_return_attrs_.type     = node.interface.return_type;
        current_return_attrs_.length   = node.interface.return_length;
        current_return_attrs_.digits   = node.interface.return_digits;
        current_return_attrs_.decimals = node.interface.return_decimals;
    }
    current_proc_parm_count_ = static_cast<int>(node.interface.params.size());
    has_nopass_params_ = has_nopass;
    current_proc_name_ = node.name;
    if (has_nopass) {
        nopass_procs_.insert(node.name);
    }

    // Detect *PSSR in procedure body
    Statement* proc_pssr_stmt = nullptr;
    for (auto& s : node.body) {
        auto* bsr = dynamic_cast<BegSR*>(s.get());
        if (bsr && bsr->name == "*PSSR") {
            proc_pssr_stmt = s.get();
            break;
        }
    }
    // A procedure's subroutines are lambdas, to reach its locals. Each is
    // declared up front as a std::function and assigned right after the
    // declarations, so an EXSR before the BEGSR -- the usual layout -- and
    // subroutines calling each other in either direction all find it.
    std::vector<Statement*> proc_srs;
    for (auto& s : node.body)
        if (dynamic_cast<BegSR*>(s.get()) && s.get() != proc_pssr_stmt) proc_srs.push_back(s.get());
    // Its nested procedures go the same way, declared before either is
    // defined so each can call the other.
    std::vector<DclProc*> inner_procs;
    for (auto& s : node.body)
        if (auto* inner = dynamic_cast<DclProc*>(s.get())) inner_procs.push_back(inner);
    auto emitProcSubroutines = [&]() {
        for (auto* ip : inner_procs) {
            std::string iret = ip->interface.has_return
                ? typeToString(ip->interface.return_type, 0, ip->interface.return_digits) : "void";
            emitIndent(); out_ << "std::function<" << iret << "(";
            for (size_t i = 0; i < ip->interface.params.size(); i++)
                out_ << (i ? ", " : "") << paramTypeToString(ip->interface.params[i]);
            out_ << ")> " << ip->name << ";\n";
        }
        if (!proc_srs.empty()) {
            emitIndent(); out_ << "std::function<void()> ";
            for (size_t i = 0; i < proc_srs.size(); i++)
                out_ << (i ? ", " : "") << "sr_" << sanitizeSRName(static_cast<BegSR*>(proc_srs[i])->name);
            out_ << ";\n";
            sr_predeclared_ = true;
            for (auto* s : proc_srs) { emitLineDirective(s->line); s->accept(*this); }
            sr_predeclared_ = false;
        }
        for (auto* ip : inner_procs) { emitLineDirective(ip->line); ip->accept(*this); }
    };
    // Statements emitted in order: not declarations, subroutines, or nested
    // procedures, which all go first.
    auto isBodyStmt = [](Statement* s) {
        return !dynamic_cast<DclS*>(s) && !dynamic_cast<DclC*>(s) && !dynamic_cast<DclDS*>(s) &&
               !dynamic_cast<BegSR*>(s) && !dynamic_cast<DclProc*>(s);
    };

    if (!node.on_exit_body.empty()) {
        // Emit declarations first, then scope guard, then executable statements
        for (auto& s : node.body) {
            if (dynamic_cast<DclS*>(s.get()) || dynamic_cast<DclC*>(s.get()) || dynamic_cast<DclDS*>(s.get())) {
                s->accept(*this);
            }
        }
        emitProcSubroutines();
        // Emit *PSSR lambda before scope guard
        if (proc_pssr_stmt) {
            proc_pssr_stmt->accept(*this);
        }
        emitIndent();
        out_ << "auto _on_exit_fn = rpg_make_scope_guard([&]() {\n";
        indent_++;
        emitStatements(node.on_exit_body);
        indent_--;
        emitIndent();
        out_ << "});\n";
        if (proc_pssr_stmt) {
            emitIndent(); out_ << "try {\n"; indent_++;
        }
        for (auto& s : node.body) {
            if (isBodyStmt(s.get())) {
                s->accept(*this);
            }
        }
        if (proc_pssr_stmt) {
            indent_--; emitIndent(); out_ << "} catch (const RpgCallerEscape&) { throw; } catch (...) {\n";
            // A RETURN in the *PSSR returns from the procedure; reaching
            // its ENDSR ends the procedure in error, which its caller sees
            // as status 202 (IBM i).
            indent_++; emitIndent(); out_ << "sr__PSSR();\n";
            emitIndent(); out_ << (void_return_ ? "if (__sr_ret) return;\n" : "if (__sr_ret) return __sr_val;\n");
            emitIndent(); out_ << "throw;\n";
            indent_--; emitIndent(); out_ << "}\n";
        }
    } else {
        // Separate declarations, *PSSR, subroutines, and executable statements
        if (proc_pssr_stmt) {
            // Need to emit declarations first, then *PSSR lambda, then try/catch around the rest
            for (auto& s : node.body) {
                if (dynamic_cast<DclS*>(s.get()) || dynamic_cast<DclC*>(s.get()) || dynamic_cast<DclDS*>(s.get())) {
                    s->accept(*this);
                }
            }
            emitProcSubroutines();
            proc_pssr_stmt->accept(*this);
            emitIndent(); out_ << "try {\n"; indent_++;
            for (auto& s : node.body) {
                if (isBodyStmt(s.get())) {
                    s->accept(*this);
                }
            }
            indent_--; emitIndent(); out_ << "} catch (const RpgCallerEscape&) { throw; } catch (...) {\n";
            // A RETURN in the *PSSR returns from the procedure; reaching
            // its ENDSR ends the procedure in error, which its caller sees
            // as status 202 (IBM i).
            indent_++; emitIndent(); out_ << "sr__PSSR();\n";
            emitIndent(); out_ << (void_return_ ? "if (__sr_ret) return;\n" : "if (__sr_ret) return __sr_val;\n");
            emitIndent(); out_ << "throw;\n";
            indent_--; emitIndent(); out_ << "}\n";
        } else if (proc_srs.empty() && inner_procs.empty()) {
            emitStatements(node.body);
        } else {
            for (auto& s : node.body)
                if (dynamic_cast<DclS*>(s.get()) || dynamic_cast<DclC*>(s.get()) || dynamic_cast<DclDS*>(s.get())) {
                    emitLineDirective(s->line);
                    s->accept(*this);
                }
            emitProcSubroutines();
            for (auto& s : node.body)
                if (isBodyStmt(s.get())) {
                    emitLineDirective(s->line);
                    s->accept(*this);
                }
            emitNoLine();
        }
    }
    in_procedure_ = false;
    current_proc_node_ = saved_proc_node;
    const_params_.clear();
    current_return_attrs_ = FieldAttrs{};
    var_types_    = std::move(saved_types);
    var_lengths_  = std::move(saved_lengths);
    var_digits_   = std::move(saved_digits);
    var_decimals_ = std::move(saved_decimals);
    array_vars_   = std::move(saved_arrays);
    unqualified_subfields_ = std::move(saved_unqual);
    likeds_params_ = std::move(saved_likeds_params);
    proc_params_ = std::move(saved_proc_params);
    indent_ = base + 1;
    emitIndent(); out_ << "} catch (const RpgCallerEscape& __e) { rpg_escape_arrives(__e); }\n";
    emitIndent(); out_ << "  catch (const RpgError& __e) { rpg_procedure_failed(__e); }\n";
    indent_ = base;
    emitIndent(); out_ << (nested ? "};\n" : "}\n");
    proc_depth_--;
    proc_sigs_ = std::move(saved_sigs);
    omit_defaulted_ = std::move(saved_omit_defaulted);
    in_procedure_ = parent.in_procedure;
    void_return_ = parent.void_return;
    has_nopass_params_ = parent.has_nopass;
    current_proc_parm_count_ = parent.parm_count;
    current_proc_name_ = parent.proc_name;
    current_return_attrs_ = parent.ret_attrs;
    const_params_ = parent.const_params;
    indent_ = parent.indent;
}

void CodeGen::visit(ExprStmt& node) {
    emitIndent();
    out_ << emitExpr(*node.expr) << ";\n";
}

void CodeGen::visit(DclF& node) {
    if (node.usage == "WORKSTN") {
        file_defs_[node.name] = &node;
        emitIndent();
        out_ << "// --- WORKSTN file: " << node.name << " ---\n";

        auto dit = dspf_descs_.find(node.name);
        if (dit == dspf_descs_.end()) {
            emitIndent();
            out_ << "// No .dspfd descriptor found for " << node.name
                 << " — run: dspfc " << node.name << ".dspf\n";
            return;
        }
        const DspfFileInfo& dfi = dit->second;

        // Emit struct instances and flat RPG field variables
        for (const DspfRecInfo& rec : dfi.records) {
            emitIndent();
            out_ << rec.name << "_buf " << rec.name << "_buf_ = {}; "
                 << "// record format buffer\n";
            emitIndent();
            out_ << "bool " << rec.name << "_eof = false; "
                 << "// %EOF(" << rec.name << ") — meaningful after READC\n";
            for (const DspfFldInfo& f : rec.fields) {
                // A numeric field has its DDS declaration, as a DISK file's
                // fields do: 3S 0 is ZONED(3:0), so %CHAR gives "42", not the
                // "42.000000" of an undeclared double, and an assignment is
                // fitted to its digits and decimals.
                if (f.dtype == 'S' || f.dtype == 'P' || f.dtype == 'F') {
                    const std::string& vn = f.rpgName();
                    var_types_[vn] = f.dtype == 'S' ? RPGType::ZONED
                                   : f.dtype == 'P' ? RPGType::PACKED : RPGType::FLOAT8;
                    var_lengths_[vn]  = f.len;
                    var_digits_[vn]   = f.dtype == 'F' ? 0 : f.len;
                    var_decimals_[vn] = f.dtype == 'F' ? 0 : f.dec;
                }
                // HIDDEN fields still get a flat variable — "hidden" only
                // means not rendered, not "no data" (e.g. SFLRCDNBR HIDDEN
                // needs to be readable after EXFMT to know which row was
                // selected).
                emitIndent();
                // DFTVAL('text') seeds the field's initial value — its
                // displayed content before the program ever sets it, on
                // both a normal record and (since a subfile row's stored
                // fields come from whatever the flat var held at WRITE
                // time) a subfile row too.
                if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                    out_ << "std::string " << f.rpgName() << " = \"" << cppEscape(f.dftval)
                         << "\"; // " << rec.name << "." << f.name << "\n";
                } else if (f.dtype == 'B') {
                    long dv = 0;
                    if (!f.dftval.empty()) { try { dv = std::stol(f.dftval); } catch (...) {} }
                    out_ << "long " << f.rpgName() << " = " << dv << ";\n";
                } else {
                    double dv = 0.0;
                    if (!f.dftval.empty()) { try { dv = std::stod(f.dftval); } catch (...) {} }
                    out_ << "double " << f.rpgName() << " = " << dv << ";\n";
                }
            }
        }
        return;
    }
    if (node.usage != "DISK") {
        emitIndent();
        out_ << "// DCL-F " << node.name << " " << node.usage << "\n";
        return;
    }

    // Register for opcode lookup
    file_defs_[node.name] = &node;

    // Program-described (I-spec/O-spec) file — mutually exclusive with the
    // externally-described/RLA path below (see TODO.md item #4).
    auto finIt = flat_input_formats_.find(node.name);
    auto foutIt = flat_output_formats_.find(node.name);
    if (finIt != flat_input_formats_.end() || foutIt != flat_output_formats_.end() ||
        (node.usage == "DISK" && node.recordLen > 0)) {
        emitIndent();
        out_ << "// --- File " << node.name << " (program-described) ---\n";

        // Union of fields across every I-spec record format for this
        // file, first-declared-wins on name collisions across formats.
        std::vector<std::string> fieldOrder;
        std::map<std::string, RPGType> fieldTypes;
        std::map<std::string, int> fieldDecimals;
        std::map<std::string, int> fieldLengths;
        int recLen = node.recordLen;
        if (finIt != flat_input_formats_.end()) {
            for (auto* rf : finIt->second) {
                for (auto& f : rf->fields) {
                    if (!fieldTypes.count(f.name)) {
                        fieldTypes[f.name] = f.type;
                        fieldDecimals[f.name] = f.decimals;
                        fieldLengths[f.name] = f.toPos - f.fromPos + 1;
                        fieldOrder.push_back(f.name);
                    }
                    if (f.toPos > recLen) recLen = f.toPos;
                }
            }
        }
        if (recLen < 1) recLen = 1;
        flat_record_len_[node.name] = recLen;

        for (auto& fname : fieldOrder) {
            RPGType t = fieldTypes[fname];
            var_types_[fname] = t;
            var_decimals_[fname] = fieldDecimals[fname];
            var_lengths_[fname] = fieldLengths[fname];
            std::string cpptype = typeToString(t);
            emitIndent();
            if (cpptype == "std::string") {
                out_ << cpptype << " " << fname << ";\n";
            } else if (cpptype == "bool") {
                out_ << cpptype << " " << fname << " = false;\n";
            } else if (cpptype == "void*") {
                out_ << cpptype << " " << fname << " = nullptr;\n";
            } else {
                out_ << cpptype << " " << fname << " = 0;\n";
            }
        }

        std::string lowerName = node.name;
        for (auto& c : lowerName) c = (char)tolower((unsigned char)c);

        // The file opened: EXTFILE's, or <name>.txt. EXTFILE(var) is read
        // when the file is opened, so a USROPN program can set it first.
        std::string path = "std::string(\"" + lowerName + ".txt\")";
        if (node.extfile_var) path = "rpg_trim(" + node.extfile + ")";
        else if (!node.extfile.empty()) path = "std::string(\"" + cppEscape(node.extfile) + "\")";
        flat_paths_[node.name] = path;

        emitIndent(); out_ << "RpgFlatFile " << node.name << "_ff;\n";
        emitIndent(); out_ << "bool " << node.name << "_eof   = false;\n";
        emitIndent(); out_ << "bool " << node.name << "_found = false;\n";
        emitIndent();
        if (node.usropn) {
            out_ << "bool " << node.name << "_open = false;   // USROPN: opened by OPEN\n";
        } else if (node.extfile_var) {
            // The variable has its initial value once the program starts.
            out_ << "bool " << node.name << "_open = false;\n";
            deferred_flat_opens_.push_back(node.name);
        } else {
            out_ << "bool " << node.name << "_open = " << node.name << "_ff.open("
                 << path << ", " << recLen << ");\n";
        }
        return;
    }

    auto it = ext_file_descs_.find(node.name);
    if (it == ext_file_descs_.end()) {
        emitIndent();
        out_ << "// DCL-F " << node.name << " DISK — no schema found (add " << node.name << ".extdesc)\n";
        return;
    }
    const ExternalFileDesc& desc = it->second;

    // Emit per-file state variables
    emitIndent();
    out_ << "// --- File " << node.name << " (table: " << desc.tableName << ") ---\n";

    // Per-field variables (act as the "record buffer"). Each is a declared
    // field like any other when the descriptor says what the column is: a
    // CHAR column is a fixed-length field that starts as blanks, and all of
    // them are registered so assignment, %CHAR and reads fit them (see
    // emitRlaCopyBack). A field from a cache that predates the column kind
    // is declared as it always was.
    for (auto& f : desc.fields) {
        emitIndent();
        std::string fvar = node.prefix.empty() ? f.name : node.prefix + f.name;
        registerExtField(fvar, f);
        if (f.cppType == "std::string" && f.kind == "char" && f.length > 0) {
            out_ << "std::string " << fvar << "(" << f.length << ", ' ');\n";
        } else if (f.cppType == "std::string") {
            out_ << "std::string " << fvar << ";\n";
        } else if (f.cppType == "long") {
            out_ << "long " << fvar << " = 0;\n";
        } else {
            out_ << "double " << fvar << " = 0.0;\n";
        }
    }

    // Per-file flags and handles
    emitIndent(); out_ << "bool " << node.name << "_eof   = false;\n";
    emitIndent(); out_ << "bool " << node.name << "_found = false;\n";
    emitIndent(); out_ << "SQLHSTMT " << node.name << "_scroll = SQL_NULL_HSTMT;\n";
    emitIndent(); out_ << "SQLHSTMT " << node.name << "_chain  = SQL_NULL_HSTMT;\n";
    emitIndent(); out_ << "SQLHSTMT " << node.name << "_ins    = SQL_NULL_HSTMT;\n";
    emitIndent(); out_ << "SQLHSTMT " << node.name << "_upd    = SQL_NULL_HSTMT;\n";
    emitIndent(); out_ << "SQLHSTMT " << node.name << "_del    = SQL_NULL_HSTMT;\n";
    emitIndent(); out_ << "bool " << node.name << "_open  = false;\n";
}

// IRecordFormat/ORecordFormat are purely declarative (like DclDS) — their
// data is consumed via flat_input_formats_/flat_output_formats_ (built in
// the visit(Program&) pre-pass) by visit(DclF&) and the ReadStmt/WriteStmt/
// UpdateStmt program-described branches, not emitted at their own position
// in the statement stream.
void CodeGen::visit(IRecordFormat&) {}
void CodeGen::visit(ORecordFormat&) {}

void CodeGen::visit(DclC& node) {
    const_cats_[node.name] = argCategory(*node.value);
    emitIndent();
    // Determine type from value expression
    if (dynamic_cast<StringLiteral*>(node.value.get())) {
        out_ << "const std::string " << node.name << " = " << emitExpr(*node.value) << ";\n";
    } else if (dynamic_cast<FloatLiteral*>(node.value.get())) {
        out_ << "constexpr double " << node.name << " = " << emitExpr(*node.value) << ";\n";
    } else {
        out_ << "constexpr int " << node.name << " = " << emitExpr(*node.value) << ";\n";
    }
    if (at_file_scope_ || in_procedure_) emitDebugAlias(node.name);
}

int CodeGen::operandDecimals(const rpg::Expression* expr) const {
    std::string name;
    if (auto* id = dynamic_cast<const rpg::Identifier*>(expr)) {
        name = id->name;
    } else if (auto* arr = dynamic_cast<const rpg::ArrayAccess*>(expr)) {
        // Every element of an array shares the array's declared scale.
        name = arr->name;
    }
    if (name.empty()) return -1;
    auto it = var_decimals_.find(name);
    return (it == var_decimals_.end()) ? -1 : it->second;
}

bool CodeGen::decimalScale(const rpg::Expression& e, int& dec, bool& decimal) const {
    if (dynamic_cast<const IntLiteral*>(&e)) { dec = 0; return true; }
    if (auto* fl = dynamic_cast<const FloatLiteral*>(&e)) {
        // A numeric literal with a point is a decimal literal in RPG; its
        // scale is the digits written after the point.
        if (fl->scale >= 0) { dec = fl->scale; decimal = true; return true; }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.15g", fl->value);
        const char* pt = std::strchr(buf, '.');
        if (std::strchr(buf, 'e')) return false;
        dec = pt ? static_cast<int>(std::strlen(pt + 1)) : 0;
        decimal = true;
        return true;
    }
    if (auto* be = dynamic_cast<const BinaryExpr*>(&e)) {
        if (be->op != BinOp::ADD && be->op != BinOp::SUB && be->op != BinOp::MUL) return false;
        int l = 0, r = 0;
        if (!decimalScale(*be->left, l, decimal) || !decimalScale(*be->right, r, decimal)) return false;
        dec = be->op == BinOp::MUL ? std::min(l + r, 63) : std::max(l, r);
        return true;
    }
    // %DEC/%DECH(x : digits : decimals) have the scale they are given;
    // %INT/%INTH/%UNS/%UNSH have none.
    if (auto* bif = dynamic_cast<const BIFCall*>(&e)) {
        if ((bif->name == "DEC" || bif->name == "DECH") && bif->args.size() >= 3) {
            if (auto* il = dynamic_cast<const IntLiteral*>(bif->args[2].get())) {
                dec = il->value; decimal = true; return true;
            }
            return false;
        }
        if (bif->name == "INT" || bif->name == "INTH" || bif->name == "UNS" || bif->name == "UNSH") {
            dec = 0; return true;
        }
        return false;
    }
    FieldAttrs a = attrsOf(e);
    if (!a.known) return false;
    if (a.type == RPGType::PACKED || a.type == RPGType::ZONED) {
        dec = a.decimals; decimal = true; return true;
    }
    if (a.type == RPGType::INT10 || a.type == RPGType::UNS) { dec = 0; return true; }
    return false;
}

int CodeGen::editDigits(const FieldAttrs& a) {
    if (!a.known) return 0;
    if (a.type == RPGType::PACKED || a.type == RPGType::ZONED) return a.digits > 0 ? a.digits : a.length;
    if (a.type == RPGType::INT10 || a.type == RPGType::UNS)
        return a.digits > 0 ? a.digits : a.length > 0 ? a.length : 10;
    return 0;
}

void CodeGen::visit(DclS& node) {
    emitDclS(node);
    // A program-level field (in the module globals' namespace) or a
    // procedure's local: not a TEMPLATE, which has no storage; not an *ENTRY
    // parameter, which is the entry function's own; not IMPORT/EXPORT,
    // declared outside the namespace.
    if (node.is_template || entry_params_.count(node.name) || node.is_import || node.is_export)
        return;
    if (at_file_scope_ || in_procedure_) emitDebugAlias(node.name);
}

void CodeGen::emitDclS(DclS& node) {
    // LIKE(name): the field takes the referenced declaration's type,
    // length and scale -- a standalone field, or a subfield at any depth,
    // LIKE(ds.field) or LIKE(ds.inner.field) -- and is then declared like
    // any other: INZ, STATIC, DIM and the default initial value (n blanks
    // for a CHAR(n)) included.
    if (!node.like_var.empty()) {
        auto it = var_types_.find(node.like_var);
        if (it != var_types_.end()) {
            node.type = it->second;
            node.length = var_lengths_[node.like_var];
            node.digits = var_digits_[node.like_var];
            node.decimals = var_decimals_[node.like_var];
        } else if (node.like_var.find('.') != std::string::npos) {
            FieldAttrs a = attrsOfName(node.like_var);
            if (!a.known) {
                report_semantic_error(node.line, "LIKE(" + node.like_var + "): " + node.like_var +
                    " is not a subfield of a data structure (IBM: RNF7030)");
                return;
            }
            node.type = a.type;
            node.length = a.length;
            node.digits = a.digits;
            node.decimals = a.decimals;
        }
    }

    // Track variable info for RESET/CLEAR
    var_types_[node.name] = node.type;
    var_lengths_[node.name] = node.length;
    var_digits_[node.name] = node.digits;
    var_decimals_[node.name] = node.decimals;
    if (!node.datfmt.empty()) var_datfmt_[node.name] = node.datfmt;
    if (!node.timfmt.empty()) var_timfmt_[node.name] = node.timfmt;
    if (node.inz_value) has_inz_.insert(node.name);
    if (node.dim > 0) array_vars_.insert(node.name);
    if (node.dim > 0) array_sort_[node.name] = node.sort_order;
    if (node.dim > 0) array_dim_[node.name] = node.dim;
    // dtaara_vars_ holds the C++ expression for the data area's name.
    if (!node.dtaara_var.empty()) {
        dtaara_vars_[node.name] = "rpg_trim(" + node.dtaara_var + ")";
        dtaara_name_vars_[node.name] = node.dtaara_var;
    }
    else if (!node.dtaara_name.empty())
        dtaara_vars_[node.name] = "std::string(\"" + node.dtaara_name + "\")";

    // TEMPLATE: skip emission (type definition only, no variable)
    if (node.is_template) return;

    // An *ENTRY PLIST parameter is already declared as this function's own
    // C++ parameter. Its types are registered above like any other field;
    // only the local declaration is skipped, so the caller's storage is
    // what the body reads and writes.
    if (entry_params_.count(node.name)) return;

    // IMPORT: emit as extern declaration
    if (node.is_import) {
        emitIndent();
        out_ << "extern " << typeToString(node.type, node.length, node.digits) << " " << node.name << ";\n";
        return;
    }

    // Handle BASED(pointer) — reference via pointer
    if (!node.based_ptr.empty()) {
        emitIndent();
        out_ << typeToString(node.type, node.length, node.digits) << "& " << node.name
             << " = *reinterpret_cast<" << typeToString(node.type, node.length, node.digits)
             << "*>(" << node.based_ptr << ");\n";
        return;
    }

    emitIndent();
    // Emit static keyword if needed
    if (node.is_static) out_ << "static ";
    // Handle DIM arrays
    if (node.dim > 0) {
        if (node.dim_type == 1 || node.dim_type == 2) {
            // DIM(*VAR:max) or DIM(*AUTO:max) — use std::vector
            out_ << "std::vector<" << typeToString(node.type, node.length, node.digits) << "> " << node.name;
            std::vector<std::string> listed = listElements(node);
            if (!listed.empty()) {
                // INZ(%LIST(...)): the array starts with the list's elements.
                out_ << " = {";
                for (size_t i = 0; i < listed.size(); i++) out_ << (i ? ", " : "") << listed[i];
                out_ << "}";
            }
            out_ << ";\n";
            varying_arrays_.insert(node.name);
            if (node.dim_type == 2) auto_arrays_[node.name] = node.dim;
            std::string init = arrayElementInit(node);
            if (!init.empty()) vector_fill_[node.name] = init;
            // Reserving capacity is a statement, not part of the
            // declaration, so at file scope it has to be deferred into
            // main() rather than emitted here.
            if (at_file_scope_) {
                deferred_init_.push_back(node.name + ".reserve(" + std::to_string(node.dim) + ");");
            } else {
                emitIndent();
                out_ << node.name << ".reserve(" << node.dim << ");\n";
            }
        } else {
            // Every element starts as a standalone field of its type does:
            // CHAR(n) as n blanks, everything else zero. A bare std::array
            // left CHAR elements as empty strings, and inside a procedure
            // (automatic storage) left numeric elements uninitialized —
            // whatever was on the stack.
            std::string elemType = typeToString(node.type, node.length, node.digits);
            out_ << "std::array<" << elemType << ", " << node.dim << "> " << node.name;
            // INZ on an array initializes every element; it used to be
            // dropped here, and INZ with DIM was a syntax error besides.
            std::string init = arrayElementInit(node);
            if (!node.ctdata_elems.empty()) {
                // CTDATA: the elements the **CTDATA section gave, in order;
                // any it did not reach start as usual (blank or zero).
                out_ << " = {";
                for (size_t i = 0; i < node.ctdata_elems.size(); i++) {
                    if (i > 0) out_ << ", ";
                    out_ << ctdataElement(node, node.ctdata_elems[i]);
                }
                out_ << "}";
                if ((int)node.ctdata_elems.size() < node.dim &&
                    (node.type == RPGType::CHAR))
                    deferred_init_.push_back("for (size_t __i = " + std::to_string(node.ctdata_elems.size()) +
                        "; __i < " + node.name + ".size(); __i++) " + node.name +
                        "[__i] = std::string(" + std::to_string(node.length) + ", ' ');");
            } else if (std::vector<std::string> listed = listElements(node); !listed.empty()) {
                // INZ(%LIST(...)): each element its own value, the rest as
                // without an INZ.
                std::string dflt = init.empty() ? elemType + "{}" : init;
                out_ << " = rpg_list_array<" << elemType << ", " << node.dim << ">(" << dflt << ", {";
                for (size_t i = 0; i < listed.size(); i++) out_ << (i ? ", " : "") << listed[i];
                out_ << "})";
                init = "list";   // a shadow copy for RESET, below
            } else if (!init.empty())
                out_ << " = rpg_filled_array<" << elemType << ", " << node.dim << ">("
                     << "static_cast<" << elemType << ">(" << init << "))";
            else
                out_ << "{}";
            out_ << ";\n";
            // Shadow copy for RESET, as for a scalar with INZ. A CTDATA
            // array's trailing CHAR elements are filled in main(), so its
            // copy is taken there, after them.
            if (!node.ctdata_elems.empty()) {
                has_inz_.insert(node.name);
                emitIndent();
                out_ << "std::array<" << elemType << ", " << node.dim << "> _init_" << node.name << ";\n";
                deferred_init_.push_back("_init_" + node.name + " = " + node.name + ";");
            } else if (!init.empty()) {
                emitIndent();
                out_ << "const auto _init_" << node.name << " = " << node.name << ";\n";
            }
        }
        return;
    }
    switch (node.type) {
        case RPGType::CHAR:
            if (node.is_const) {
                out_ << "const std::string " << node.name << " = " << emitInzValue(node) << ";\n";
            } else if (node.inz_value) {
                out_ << "std::string " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "std::string " << node.name << "(" << node.length << ", ' ');\n";
            }
            break;
        case RPGType::VARCHAR:
            if (node.inz_value) {
                out_ << "std::string " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "std::string " << node.name << ";\n";
            }
            break;
        case RPGType::INT10: {
            std::string t = typeToString(node.type, node.length, node.digits);
            if (node.is_const) {
                out_ << "const " << t << " " << node.name << " = " << emitInzValue(node) << ";\n";
            } else if (node.inz_value) {
                out_ << t << " " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << t << " " << node.name << " = 0;\n";
            }
            break;
        }
        case RPGType::PACKED:
        case RPGType::ZONED:
            if (node.is_const) {
                out_ << "const double " << node.name << " = " << emitInzValue(node) << ";\n";
            } else if (node.inz_value) {
                out_ << "double " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "double " << node.name << " = 0.0;\n";
            }
            break;
        // INZ(*ON) or INZ('1') starts an indicator on; it used to be
        // ignored (#27). An indicator is the character '1' or '0'.
        case RPGType::IND: {
            std::string init = "false";
            if (auto* sl = dynamic_cast<StringLiteral*>(node.inz_value.get())) {
                if (sl->value != "1" && sl->value != "0")
                    report_semantic_error(node.line, "INZ('" + sl->value + "') on indicator " + node.name +
                        ": an indicator's value is '1' or '0' (*ON or *OFF)");
                init = sl->value == "1" ? "true" : "false";
            } else if (node.inz_value) {
                init = "static_cast<bool>(" + emitInzValue(node) + ")";
            }
            out_ << (node.is_const ? "const bool " : "bool ") << node.name << " = " << init << ";\n";
            break;
        }
        // INZ on a date, time or timestamp: a typed literal (INZ(D'...')), or
        // INZ(*SYS) for the moment the program starts. It was ignored.
        case RPGType::DATE:
            out_ << "RpgDate " << node.name;
            if (node.inz_value) out_ << " = RpgDate(" << emitInzValue(node) << ")";
            out_ << ";\n";
            break;
        case RPGType::TIME:
            out_ << "RpgTime " << node.name;
            if (node.inz_value) out_ << " = RpgTime(" << emitInzValue(node) << ")";
            out_ << ";\n";
            break;
        case RPGType::TIMESTAMP:
            out_ << "RpgTimestamp " << node.name;
            if (node.inz_value) out_ << " = RpgTimestamp(" << emitInzValue(node) << ")";
            out_ << ";\n";
            break;
        case RPGType::POINTER:
            // INZ(%ADDR(field)) or INZ(*NULL), as IBM i allows a pointer.
            out_ << "void* " << node.name << " = "
                 << (node.inz_value ? emitInzValue(node) : std::string("nullptr")) << ";\n";
            break;
        case RPGType::UNS: {
            std::string t = typeToString(node.type, node.length, node.digits);
            if (node.inz_value) {
                out_ << t << " " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << t << " " << node.name << " = 0;\n";
            }
            break;
        }
        case RPGType::FLOAT4:
            if (node.inz_value) {
                out_ << "float " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "float " << node.name << " = 0.0f;\n";
            }
            break;
        case RPGType::FLOAT8:
            if (node.inz_value) {
                out_ << "double " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "double " << node.name << " = 0.0;\n";
            }
            break;
        case RPGType::BINDEC:
            if (node.inz_value) {
                out_ << "int " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "int " << node.name << " = 0;\n";
            }
            break;
        case RPGType::UCS2:
            if (node.inz_value) {
                out_ << "std::string " << node.name << " = " << emitInzValue(node) << ";\n";
            } else {
                out_ << "std::string " << node.name << ";\n";
            }
            break;
        case RPGType::OBJECT:
            out_ << "void* " << node.name << " = nullptr; // OBJECT(*JAVA:'" << node.java_class << "')\n";
            break;
    }
    // Emit shadow variable for RESET support if INZ was specified
    if (node.inz_value) {
        emitIndent();
        out_ << "const auto _init_" << node.name << " = " << node.name << ";\n";
    }
}

// The DS definition a name refers to, following LIKEDS to the one that
// actually declares the subfields.
const DclDS* CodeGen::resolveDsDef(const std::string& name) const {
    std::string cur = name;
    for (int guard = 0; guard < 16; ++guard) {
        auto it = ds_defs_.find(cur);
        if (it == ds_defs_.end()) return nullptr;
        if (it->second->like_ds.empty()) return it->second;
        cur = it->second->like_ds;
    }
    return nullptr;
}

// The DS definition a name denotes: a DS, or a LIKEDS subfield reached
// through a qualified name, ds.sub or ds.sub.inner.
const DclDS* CodeGen::dsOfName(const std::string& name) const {
    size_t dot = name.find('.');
    const DclDS* cur = resolveDsDef(name.substr(0, dot));
    while (cur && dot != std::string::npos) {
        size_t next = name.find('.', dot + 1);
        std::string field = name.substr(dot + 1, next == std::string::npos ? std::string::npos : next - dot - 1);
        const DclDS* inner = nullptr;
        for (auto& f : cur->fields)
            if (f.name == field && !f.likeds.empty()) inner = resolveDsDef(f.likeds);
        cur = inner;
        dot = next;
    }
    return cur;
}

// The DS definition an expression denotes: a DS name, one element of a DS
// array (which parses as either ArrayAccess or FuncCall), or a LIKEDS
// subfield of another DS, an element of one when it has DIM,
// ds.sub(i), which parses as an ArrayAccess of the qualified name.
const DclDS* CodeGen::dsOfExpr(const Expression& e) const {
    if (auto* id = dynamic_cast<const Identifier*>(&e)) return resolveDsDef(id->name);
    if (auto* aa = dynamic_cast<const ArrayAccess*>(&e)) return dsOfName(aa->name);
    if (auto* fc = dynamic_cast<const FuncCall*>(&e)) return resolveDsDef(fc->name);
    if (auto* dot = dynamic_cast<const DotExpr*>(&e)) {
        const DclDS* parent = dsOfExpr(*dot->object);
        if (!parent) return nullptr;
        for (auto& f : parent->fields)
            if (f.name == dot->field && !f.likeds.empty()) return resolveDsDef(f.likeds);
    }
    return nullptr;
}

// Declared type, length and scale of a field reference. Codegen keyed all
// of this on bare names (var_types_ and friends), so anything reached
// through a DS — ds.f, ds(i).f — lost its declaration: a PACKED(9:2)
// subfield printed through %CHAR as 1250.000000, and *BLANKS assigned to a
// CHAR subfield was taken for a numeric target.
CodeGen::FieldAttrs CodeGen::attrsOf(const Expression& e) const {
    FieldAttrs a;
    if (auto* b = dynamic_cast<const BIFCall*>(&e)) {
        // ds(*).subfield has the subfield's declaration, and %XFOOT the
        // declaration of the elements it adds up.
        if (b->name == "__DSCOL" && b->args.size() == 2) {
            auto* ds = static_cast<const Identifier*>(b->args[0].get());
            auto* f = static_cast<const StringLiteral*>(b->args[1].get());
            DotExpr dot(std::make_unique<Identifier>(ds->name), f->value);
            return attrsOf(dot);
        }
        if (b->name == "XFOOT" && b->args.size() == 1) return attrsOf(*b->args[0]);
        return a;
    }
    if (auto* id = dynamic_cast<const Identifier*>(&e)) {
        auto t = var_types_.find(id->name);
        if (t == var_types_.end()) {
            auto uq = unqualified_subfields_.find(id->name);
            if (uq == unqualified_subfields_.end()) return a;
            DotExpr dot(std::make_unique<Identifier>(uq->second), id->name);
            return attrsOf(dot);
        }
        a.known = true;
        a.type = t->second;
        auto l = var_lengths_.find(id->name);  if (l != var_lengths_.end()) a.length = l->second;
        auto g = var_digits_.find(id->name);   if (g != var_digits_.end()) a.digits = g->second;
        auto d = var_decimals_.find(id->name); if (d != var_decimals_.end()) a.decimals = d->second;
        return a;
    }
    // An element of an array has the array's element declaration. A DIM'd
    // subfield's element parses as ArrayAccess named "DS.FIELD"; a
    // standalone array's as ArrayAccess (a target) or FuncCall (a value).
    std::string arrName;
    if (auto* aa = dynamic_cast<const ArrayAccess*>(&e)) arrName = aa->name;
    else if (auto* fc = dynamic_cast<const FuncCall*>(&e)) {
        if (fc->args.size() == 1 && array_vars_.count(fc->name)) arrName = fc->name;
        else {
            // A procedure call has its declared return type.
            auto sig = proc_sigs_.find(fc->name);
            if (sig == proc_sigs_.end() || !sig->second.has_return) return a;
            a.known    = true;
            a.type     = sig->second.return_type;
            a.length   = sig->second.return_length;
            a.digits   = sig->second.return_digits;
            a.decimals = sig->second.return_decimals;
            return a;
        }
    }
    if (!arrName.empty()) {
        size_t dotPos = arrName.find('.');
        if (dotPos == std::string::npos) {
            std::string q = unqualArray(arrName);
            if (!q.empty()) {
                ArrayAccess qa(q, std::make_unique<IntLiteral>(1));
                return attrsOf(qa);
            }
            if (!array_vars_.count(arrName) || ds_defs_.count(arrName)) return a;
            Identifier id(arrName);
            return attrsOf(id);
        }
        size_t lastDot = arrName.rfind('.');
        const DclDS* ds = dsOfName(arrName.substr(0, lastDot));
        if (!ds) return a;
        std::string fname = arrName.substr(lastDot + 1);
        for (auto& f : ds->fields) {
            if (f.name != fname || f.dim <= 0 || !f.likeds.empty()) continue;
            if (!f.like_var.empty()) return attrsOfName(f.like_var);
            a.known = true; a.type = f.type; a.length = f.length;
            a.digits = f.digits; a.decimals = f.decimals;
            return a;
        }
        return a;
    }

    const std::string* field = nullptr;
    const Expression* object = nullptr;
    if (auto* dot = dynamic_cast<const DotExpr*>(&e)) { field = &dot->field; object = dot->object.get(); }
    if (!field) return a;
    const DclDS* ds = dsOfExpr(*object);
    if (!ds) return a;
    for (auto& f : ds->fields) {
        if (f.name != *field || !f.likeds.empty() || f.dim > 0) continue;
        // LIKE(x): the subfield has x's declaration.
        if (!f.like_var.empty()) return f.like_var == *field ? a : attrsOfName(f.like_var);
        a.known = true;
        a.type = f.type;
        a.length = f.length;
        a.digits = f.digits;
        a.decimals = f.decimals;
        return a;
    }
    return a;
}

// attrsOf for a name as generated code spells it — "FLD" or "DS.FLD" —
// which is how SQL host variables reach codegen.
CodeGen::FieldAttrs CodeGen::attrsOfName(const std::string& cppName) const {
    size_t dot = cppName.find('.');
    if (dot == std::string::npos) return attrsOf(Identifier(cppName));
    // A.B.C as (A.B).C
    std::unique_ptr<Expression> e = std::make_unique<Identifier>(cppName.substr(0, dot));
    while (dot != std::string::npos) {
        size_t next = cppName.find('.', dot + 1);
        e = std::make_unique<DotExpr>(std::move(e), cppName.substr(dot + 1, next == std::string::npos
                                                                      ? std::string::npos : next - dot - 1));
        dot = next;
    }
    return attrsOf(*e);
}

// Every assignment in RPG leaves the target holding a value of its
// declared type: CHAR(n) padded or truncated to n, VARCHAR(n) cut at n,
// PACKED/ZONED truncated to their scale. C++ assignment does none of
// that, so anything that stores into a declared field goes through here.
std::string CodeGen::fitValue(RPGType type, int length, int decimals, const std::string& rhs) const {
    if (type == RPGType::CHAR && length > 0)
        return "rpg_fit_char(" + rhs + ", " + std::to_string(length) + ")";
    if (type == RPGType::VARCHAR && length > 0)
        return "rpg_fit_varchar(" + rhs + ", " + std::to_string(length) + ")";
    if (type == RPGType::PACKED || type == RPGType::ZONED)
        return "rpg_trunc_dec(static_cast<double>(" + rhs + "), " + std::to_string(decimals) + ")";
    return rhs;
}

std::string CodeGen::fitValue(const FieldAttrs& a, const std::string& rhs, FitMode mode) const {
    if (!a.known) return rhs;
    if (mode == FitMode::Scale || a.type == RPGType::CHAR || a.type == RPGType::VARCHAR)
        return fitValue(a.type, a.length, a.decimals, rhs);
    int digits = a.digits > 0 ? a.digits : a.length;
    if (a.type == RPGType::PACKED || a.type == RPGType::ZONED) {
        const char* fn = (mode == FitMode::HighTrunc) ? "rpg_fit_dec_hi" : "rpg_fit_dec";
        return std::string(fn) + "(static_cast<double>(" + rhs + "), " + std::to_string(digits) +
               ", " + std::to_string(a.decimals) + ")";
    }
    // An integer holds what its size does: INT(5) -32768 to 32767, INT(20)
    // eight bytes. The value is checked as it is, an integer exactly.
    if (mode == FitMode::Overflow && a.type == RPGType::INT10)
        return "rpg_fit_intn(" + rhs + ", " + std::to_string(digits) + ")";
    if (mode == FitMode::Overflow && a.type == RPGType::UNS)
        return "rpg_fit_unsn(" + rhs + ", " + std::to_string(digits) + ")";
    return rhs;
}

std::string CodeGen::refitStmt(const FieldAttrs& a, const std::string& target) const {
    if (!a.known) return "";
    std::string fitted = fitValue(a, target);
    if (fitted == target) return "";
    return target + " = " + fitted + ";";
}

// An INZ value naming a figurative constant needs the type-aware expansion
// figConstValue() gives it: *BLANKS is six spaces on a CHAR(6) and zero on
// a numeric field. Emitting it as a plain expression printed the internal
// placeholder name instead, so "DCL-S c CHAR(6) INZ(*BLANKS)" generated
// "std::string C = RPG_BLANKS;" -- C++ that does not compile.
std::string CodeGen::emitInzValue(const rpg::DclS& node) {
    // A character initial value longer than the field is an error on IBM i
    // (RNF3431), not something to truncate. A numeric one with too many
    // decimal places is only a note there (RNF3481) and is truncated, which
    // fitValue below does.
    if (auto* sl = dynamic_cast<const rpg::StringLiteral*>(node.inz_value.get())) {
        if ((node.type == RPGType::CHAR || node.type == RPGType::VARCHAR) && node.length > 0 &&
            static_cast<int>(sl->value.size()) > node.length)
            report_semantic_error(node.line, "Length of initial value '" + sl->value +
                "' exceeds length of field " + node.name + " (IBM: RNF3431)");
    }
    // An initial value is fixed when the program is compiled; %DATE, %TIME
    // and %TIMESTAMP of the current moment are not (RNF0314). INZ(*SYS) is
    // the form that gives the date or time the program starts.
    if (auto* bif = dynamic_cast<const rpg::BIFCall*>(node.inz_value.get())) {
        if ((bif->name == "DATE" || bif->name == "TIME" || bif->name == "TIMESTAMP") &&
            bif->args.empty())
            report_semantic_error(node.line, "Built-in function %" + bif->name + " does not "
                "have a value known at compile time; initialize " + node.name +
                " with INZ(*SYS) for the current " + (bif->name == "DATE" ? "date" :
                bif->name == "TIME" ? "time" : "timestamp") + " (IBM: RNF0314)");
    }
    if (auto* id = dynamic_cast<const rpg::Identifier*>(node.inz_value.get())) {
        std::string v = figConstValue(id->name, node.type, node.name);
        if (!v.empty()) return v;
    }
    // The initial value is held to the declaration like any assigned one:
    // INZ('ABCDEFG') on a CHAR(5) is 'ABCDE', INZ(12.345) on a ZONED(7:2)
    // is 12.34.
    return fitValue(attrsOfName(node.name), emitExpr(*node.inz_value));
}

// The value each element of an array starts with (and a varying array's
// new elements take when %ELEM grows it): its INZ value, fitted, when it
// has one; otherwise its type's initial value, which for CHAR(n) is n
// blanks. "" means the element type's own default is right.
std::string CodeGen::arrayElementInit(const rpg::DclS& node) {
    // INZ(%LIST(...)) gives each element its own value (listElements); an
    // element past the list's end starts as if there were no INZ.
    auto* l = dynamic_cast<const BIFCall*>(node.inz_value.get());
    if (node.inz_value && !(l && l->name == "LIST")) return emitInzValue(node);
    if (node.type == RPGType::CHAR && node.length > 0)
        return "std::string(" + std::to_string(node.length) + ", ' ')";
    return "";
}

// INZ(%LIST(a : b : ...)) on an array, an OpenRPG extension: element i
// starts as the list's value i, fitted to the element's type. A list longer
// than the array is an error. Empty when the INZ is not a %LIST.
std::vector<std::string> CodeGen::listElements(const rpg::DclS& node) {
    std::vector<std::string> out;
    auto* l = dynamic_cast<BIFCall*>(node.inz_value.get());
    if (!l || l->name != "LIST") return out;
    if (static_cast<int>(l->args.size()) > node.dim)
        report_semantic_error(node.line, "INZ(%LIST(...)) on " + node.name + " gives " +
            std::to_string(l->args.size()) + " values, but the array has only " +
            std::to_string(node.dim) + " elements");
    std::string elemType = typeToString(node.type, node.length, node.digits);
    for (auto& a : l->args) {
        if (auto* sl = dynamic_cast<StringLiteral*>(a.get()))
            if ((node.type == RPGType::CHAR || node.type == RPGType::VARCHAR) && node.length > 0 &&
                static_cast<int>(sl->value.size()) > node.length)
                report_semantic_error(node.line, "Length of initial value '" + sl->value +
                    "' exceeds length of an element of " + node.name + " (IBM: RNF3431)");
        std::string v = elemType + "(" + emitExpr(*a) + ")";
        if (node.type == RPGType::CHAR || node.type == RPGType::VARCHAR)
            v = fitValue(node.type, node.length, node.decimals, v);
        out.push_back(v);
    }
    return out;
}

std::string CodeGen::figConstValue(const std::string& name, RPGType type, const std::string& var_name) {
    auto it = var_lengths_.find(var_name);
    return figConstValueLen(name, type, it != var_lengths_.end() ? it->second : 0);
}

std::string CodeGen::figConstValueLen(const std::string& name, RPGType type, int length) {
    if (name == "RPG_BLANKS") {
        if (type == RPGType::CHAR) {
            if (length > 0)
                return "std::string(" + std::to_string(length) + ", ' ')";
            return "\"\"";
        }
        if (type == RPGType::VARCHAR) return "\"\"";
        return "0";
    } else if (name == "RPG_ZEROS") {
        if (type == RPGType::CHAR || type == RPGType::VARCHAR) return "\"\"";
        if (type == RPGType::PACKED || type == RPGType::ZONED) return "0.0";
        return "0";
    } else if (name == "RPG_USER") {
        return "rpg_user_profile()";
    } else if (name == "RPG_SYS") {
        // INZ(*SYS): the date, time or timestamp when the program starts
        if (type == RPGType::DATE) return "rpg_current_date()";
        if (type == RPGType::TIME) return "rpg_current_time()";
        if (type == RPGType::TIMESTAMP) return "rpg_current_timestamp()";
        return "";
    } else if (name == "RPG_HIVAL") {
        if (type == RPGType::INT10) return "INT_MAX";
        if (type == RPGType::PACKED || type == RPGType::ZONED) return "DBL_MAX";
        return "std::string(9999, '\\xFF')";
    } else if (name == "RPG_LOVAL") {
        if (type == RPGType::INT10) return "INT_MIN";
        if (type == RPGType::PACKED || type == RPGType::ZONED) return "-DBL_MAX";
        return "\"\"";
    }
    return "";
}

// IBM i's type families for assignment: numeric, character-like (CHAR,
// VARCHAR, IND and a data structure, which assign to one another), date,
// time, timestamp and pointer. A value of one family cannot be assigned to
// a target of another (RNF7416). Where codegen cannot tell a type, nothing
// is reported.
void CodeGen::checkAssignTypes(const Expression& target, const Expression& value, int line) {
    auto family = [](ArgCat c) {
        if (c == ArgCat::Ind || c == ArgCat::DS) return ArgCat::Char;
        return c;
    };
    ArgCat t = family(argCategory(target)), v = family(argCategory(value));
    if (t == ArgCat::Unknown || v == ArgCat::Unknown || t == ArgCat::Omit || v == ArgCat::Omit) return;
    if (t == v) return;
    auto name = [](ArgCat c) -> std::string {
        switch (c) {
            case ArgCat::Numeric: return "numeric";
            case ArgCat::Char: return "character";
            case ArgCat::Date: return "date";
            case ArgCat::Time: return "time";
            case ArgCat::Timestamp: return "timestamp";
            case ArgCat::Pointer: return "pointer";
            default: return "other";
        }
    };
    std::string hint;
    if (t == ArgCat::Char) hint = "; convert it with %CHAR";
    else if (t == ArgCat::Numeric && v == ArgCat::Char) hint = "; convert it with %DEC or %INT";
    else if (t == ArgCat::Date) hint = "; convert it with %DATE";
    else if (t == ArgCat::Time) hint = "; convert it with %TIME";
    else if (t == ArgCat::Timestamp) hint = "; convert it with %TIMESTAMP";
    report_semantic_error(line, "The types of the right and left hand side do not match: a " +
        name(v) + " value cannot be assigned to a " + name(t) + " target" + hint +
        " (IBM: RNF7416)");
}

void CodeGen::visit(EvalStmt& node) {
    checkAssignTypes(*node.target, *node.value, node.line > 0 ? node.line : cur_stmt_line_);
    if (argCategory(*node.target) == ArgCat::Char) {
        dsAsChars(node.value);
        indAsChars(node.value);
    } else if (argCategory(*node.target) == ArgCat::Ind && argCategory(*node.value) == ArgCat::Char) {
        std::vector<std::unique_ptr<Expression>> args;
        args.push_back(std::move(node.value));
        node.value = std::make_unique<BIFCall>("__CHARSIND", std::move(args));
    }
    if (auto* uid = dynamic_cast<Identifier*>(node.value.get()); uid && uid->name == "RPG_USER")
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
            "*USER is only valid as an initial value, INZ(*USER); declare a CHAR(10) field "
            "with INZ(*USER) and use that (IBM: RNF7416)");
    // *IN = value: every one of the 99 indicators.
    if (auto* ind = dynamic_cast<IndicatorExpr*>(node.target.get());
        ind && ind->number == IndicatorExpr::ARRAY && !ind->index) {
        uses_indicators_ = true;
        std::string val = emitExpr(*node.value);
        emitIndent();
        out_ << "{ bool __v = " << val << "; for (int __i = 1; __i <= 99; ++__i) rpg_indicators[__i] = __v; }\n";
        return;
    }
    // Check for %ELEM(array) = n (resize varying array)
    auto* lhs_bif = dynamic_cast<BIFCall*>(node.target.get());
    // A varying array's element count, allocated or current, cannot exceed
    // the maximum in its DIM(*VAR : max); a constant that does is RNF7563.
    if (lhs_bif && lhs_bif->name == "ELEM" && !lhs_bif->args.empty()) {
        auto* arr = dynamic_cast<rpg::Identifier*>(lhs_bif->args[0].get());
        auto* lit = dynamic_cast<rpg::IntLiteral*>(node.value.get());
        auto dim = arr ? array_dim_.find(arr->name) : array_dim_.end();
        if (lit && dim != array_dim_.end() && lit->value > dim->second)
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
                "%ELEM(" + arr->name + ") cannot be set to " + std::to_string(lit->value) +
                ": the array holds at most " + std::to_string(dim->second) +
                " elements, the maximum in its DIM (IBM: RNF7563)");
    }
    if (lhs_bif && lhs_bif->name == "ELEM" && !lhs_bif->args.empty()) {
        emitIndent();
        std::string arr = emitExpr(*lhs_bif->args[0]);
        std::string val = emitExpr(*node.value);
        // Check second arg: *ALLOC → reserve, *KEEP → resize (keep capacity), default → resize
        bool is_alloc = false;
        if (lhs_bif->args.size() >= 2) {
            auto* second = dynamic_cast<rpg::Identifier*>(lhs_bif->args[1].get());
            is_alloc = second && second->name == "__ALLOC";
            // *KEEP: resize without shrink — C++ .resize() already preserves capacity, same as default
        }
        if (is_alloc) {
            out_ << arr << ".reserve(" << val << ");";
        } else {
            // New elements take the array's initial value (for CHAR, blanks),
            // not an empty string.
            auto vf = vector_fill_.end();
            if (auto* aid = dynamic_cast<rpg::Identifier*>(lhs_bif->args[0].get()))
                vf = vector_fill_.find(aid->name);
            if (vf != vector_fill_.end())
                out_ << arr << ".resize(" << val << ", " << vf->second << ");";
            else
                out_ << arr << ".resize(" << val << ");";
        }
        if (node.line > 0) out_ << " // line " << node.line;
        out_ << "\n";
        return;
    }

    // %SUBST(field : start {: length}) = value: the value goes into that
    // part of the field, padded with blanks or cut to the length, as an
    // assignment to a field of that length would be (rpg_subst_set).
    if (lhs_bif && lhs_bif->name == "SUBST") {
        int line = lhs_bif->line > 0 ? lhs_bif->line : (node.line > 0 ? node.line : cur_stmt_line_);
        if (!checkSubstOperands(*lhs_bif, true, line)) return;
        Expression* fld = lhs_bif->args[0].get();
        std::string val = emitExpr(*node.value);
        emitIndent();
        out_ << "rpg_subst_set(" << subExpr(*fld) << ", " << subExpr(*lhs_bif->args[1]) << ", "
             << (lhs_bif->args.size() == 3 ? subExpr(*lhs_bif->args[2]) : "RPG_SUBST_TO_END")
             << ", " << val << ", " << (nolenchk_ ? "true" : "false") << ");";
        if (node.line > 0) out_ << " // line " << node.line;
        out_ << "\n";
        return;
    }

    // RPG forbids changing a CONST parameter (the caller's value may be a
    // temporary or a literal). Said here, not left to the C++ compiler,
    // whose error would name the generated code.
    {
        // The parameter itself, or a subfield or element of it.
        const Expression* root = node.target.get();
        std::string rootName;
        while (auto* dot = dynamic_cast<const DotExpr*>(root)) root = dot->object.get();
        if (auto* tid = dynamic_cast<const Identifier*>(root)) rootName = tid->name;
        else if (auto* aa = dynamic_cast<const ArrayAccess*>(root)) rootName = aa->name.substr(0, aa->name.find('.'));
        else if (auto* fc = dynamic_cast<const FuncCall*>(root)) rootName = fc->name;
        if (!rootName.empty() && const_params_.count(rootName))
            report_semantic_error(node.line, "cannot assign to CONST parameter " + rootName);
    }

    emitIndent();
    std::string target_str = emitExpr(*node.target);

    // Check for *ALL'x' on RHS
    auto* rhs_bif = dynamic_cast<BIFCall*>(node.value.get());
    if (rhs_bif && rhs_bif->name == "ALL" && !rhs_bif->args.empty()) {
        int len = 50; // default
        FieldAttrs ta = attrsOf(*node.target);
        if (ta.known && ta.length > 0) len = ta.length;
        // Through the literal emitter, not pasted raw: a pattern holding a
        // quote, a backslash or a NUL (*ALLX'00') broke the generated C++
        // or was cut short.
        out_ << target_str << " = rpg_all(" << emitExpr(*rhs_bif->args[0]) << ", " << len << ");";
        if (node.line > 0) out_ << " // line " << node.line;
        out_ << "\n";
        return;
    }

    // Check for figurative constant on RHS
    auto* rhs_id = dynamic_cast<Identifier*>(node.value.get());
    if (rhs_id) {
        FieldAttrs ta = attrsOf(*node.target);
        RPGType ttype = ta.known ? ta.type : RPGType::INT10;
        std::string fc = figConstValueLen(rhs_id->name, ttype, ta.length);
        if (!fc.empty()) {
            out_ << target_str << " = " << fc << ";";
            if (node.line > 0) out_ << " // line " << node.line;
            out_ << "\n";
            return;
        }
    }

    // (M) and (R) choose IBM's precision rules for intermediate results; only
    // (H) rounds the result.
    bool half_adj = node.extenders.find('H') != std::string::npos;
    bool error_ext = node.extenders.find('E') != std::string::npos;

    std::string rhs = emitExpr(*node.value);
    if (half_adj) {
        // Check if target is a numeric type so we apply rounding
        FieldAttrs ta = attrsOf(*node.target);
        bool is_numeric = false;
        if (ta.known) {
            auto t = ta.type;
            is_numeric = (t == RPGType::INT10 || t == RPGType::PACKED ||
                          t == RPGType::ZONED  || t == RPGType::FLOAT4 ||
                          t == RPGType::FLOAT8 || t == RPGType::UNS    ||
                          t == RPGType::BINDEC);
        }
        if (is_numeric) {
            // Round at the target's own decimal position. std::round alone
            // rounds at the units position, which silently drops the cents
            // of any scaled result; and decltype on a by-reference target
            // (a *ENTRY PARM, say) names a reference type, which cannot be
            // constructed from the rounded temporary at all.
            int dec = ta.decimals;
            rhs = "rpg_half_adjust(static_cast<double>(" + rhs + "), " +
                  std::to_string(dec) + ")";
        }
    }

    // Hold the value to the target's declaration, which a plain C++
    // assignment does not: a CHAR(5) assigned 'AB' must hold 'AB   ', and
    // a PACKED(9:2) assigned 1.239 must hold 1.23.
    {
        // (H) has already rounded at the scale, so the truncation part is a
        // no-op after it; the overflow check still applies. (T) is the
        // fixed-format arithmetic opcodes' high-order truncation.
        FieldAttrs fa = attrsOf(*node.target);
        bool hiTrunc = node.extenders.find('T') != std::string::npos;
        rhs = fitValue(fa, rhs, hiTrunc ? FitMode::HighTrunc : FitMode::Overflow);
    }

    if (error_ext) {
        out_ << "rpg_error_flag() = false; rpg_status_code() = 0;\n";
        emitIndent();
        out_ << "try { " << target_str << " = " << rhs << "; }";
        out_ << " catch (...) { rpg_error_flag() = true; rpg_status_code() = 202; }";
    } else {
        out_ << target_str << " = " << rhs << ";";
    }
    if (node.line > 0) out_ << " // line " << node.line;
    out_ << "\n";
}

// The longest a DSPLY message can be, computed from declarations the way IBM
// i does at compile time, or -1 when it cannot be sized here (and is then
// not checked). IBM rejects a message whose declared length exceeds 52
// (RNF7016) even when the value at run time would be short.
int CodeGen::displayLength(Expression& e) {
    if (auto* sl = dynamic_cast<StringLiteral*>(&e)) return static_cast<int>(sl->value.size());
    if (auto* be = dynamic_cast<BinaryExpr*>(&e)) {
        if (be->op != BinOp::ADD) return -1;
        int l = displayLength(*be->left), r = displayLength(*be->right);
        return (l < 0 || r < 0) ? -1 : l + r;
    }
    if (auto* bif = dynamic_cast<BIFCall*>(&e)) {
        if (bif->args.empty()) return -1;
        const std::string& n = bif->name;
        if (n == "TRIM" || n == "TRIML" || n == "TRIMR" || n == "UPPER" || n == "LOWER" ||
            n == "XLATE")
            return displayLength(*bif->args[n == "XLATE" ? 2 : 0]);
        if (n == "SUBST") {
            if (bif->args.size() >= 3)
                if (auto* il = dynamic_cast<IntLiteral*>(bif->args[2].get())) return il->value;
            return displayLength(*bif->args[0]);
        }
        if (n == "CHAR") {
            // Integer arithmetic yields a 20-digit integer on IBM i, so
            // %CHAR(a * b) of two INT(10)s is 21 characters, not 11.
            std::function<bool(Expression&)> isInt = [&](Expression& x) -> bool {
                if (dynamic_cast<IntLiteral*>(&x)) return true;
                if (auto* b = dynamic_cast<BinaryExpr*>(&x))
                    return (b->op == BinOp::ADD || b->op == BinOp::SUB || b->op == BinOp::MUL) &&
                           isInt(*b->left) && isInt(*b->right);
                FieldAttrs xa = attrsOf(x);
                return xa.known && (xa.type == RPGType::INT10 || xa.type == RPGType::UNS);
            };
            if (dynamic_cast<BinaryExpr*>(bif->args[0].get()))
                return isInt(*bif->args[0]) ? 21 : -1;
            FieldAttrs fa = attrsOf(*bif->args[0]);
            if (!fa.known) return displayLength(*bif->args[0]);
            switch (fa.type) {
                case RPGType::DATE: return 10;
                case RPGType::TIME: return 8;
                case RPGType::TIMESTAMP: return 26;
                case RPGType::CHAR: case RPGType::VARCHAR: return fa.length;
                case RPGType::INT10: case RPGType::UNS: return 11;
                case RPGType::IND: return 1;
                case RPGType::FLOAT4: return 14;
                case RPGType::FLOAT8: return 23;
                case RPGType::PACKED: case RPGType::ZONED: {
                    int digits = fa.digits > 0 ? fa.digits : fa.length;
                    return digits > 0 ? digits + 1 + (fa.decimals > 0 ? 1 : 0) : -1;
                }
                default: return -1;
            }
        }
        return -1;
    }
    FieldAttrs fa = attrsOf(e);
    if (!fa.known) return -1;
    if (fa.type == RPGType::CHAR || fa.type == RPGType::VARCHAR) return fa.length;
    if (fa.type == RPGType::IND) return 1;
    return -1;
}

void CodeGen::visit(DsplyStmt& node) {
    int len = displayLength(*node.expr);
    if (len > 52)
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
            "Display length " + std::to_string(len) + " greater than maximum allowed of 52: "
            "DSPLY shows at most 52 characters, judged from the declared lengths of what is "
            "displayed; shorten a declaration or display a %SUBST of it (IBM: RNF7016)");
    dsAsChars(node.expr);
    // What DSPLY shows depends on the operand's type, as on IBM i: a
    // numeric field its bare digits, a FLOAT its external form, a date or
    // time its value.
    FieldAttrs a = attrsOf(*node.expr);
    std::string v = emitExpr(*node.expr);
    if (a.known && editDigits(a) > 0)
        v = "rpg_dsply_numeric(" + v + ", " + std::to_string(editDigits(a)) + ", " +
            std::to_string(a.decimals) + ")";
    else if (a.known && (a.type == RPGType::FLOAT4 || a.type == RPGType::FLOAT8))
        v = "rpg_float_text(" + v + ", " + (a.type == RPGType::FLOAT4 ? "true" : "false") + ")";
    else if (a.known && (a.type == RPGType::DATE || a.type == RPGType::TIME || a.type == RPGType::TIMESTAMP))
        v = "rpg_to_char(" + v + ")";
    emitIndent();
    out_ << "std::cout << " << v << " << std::endl;\n";
}

void CodeGen::visit(ReturnStmt& node) {
    emitIndent();
    if (in_subroutine_) {
        // A RETURN in a subroutine returns from the procedure or program:
        // record it (and the value) and leave the subroutine; the EXSR that
        // called it returns in turn (afterSubroutine).
        if (in_procedure_) {
            out_ << "{ ";
            if (node.has_expr)
                out_ << "__sr_val = " << fitValue(current_return_attrs_, emitExpr(*node.expr),
                                                  FitMode::Overflow) << "; ";
            out_ << "__sr_ret = true; return; }\n";
        } else {
            out_ << "{ rpg_sr_returned = true; return; }\n";
        }
        return;
    }
    if (node.has_expr) {
        // A procedure returns a value of its declared return type: RETURN
        // 'AB' from one declared CHAR(10) returns 'AB' plus eight blanks.
        std::string val = emitExpr(*node.expr);
        if (in_procedure_) val = fitValue(current_return_attrs_, val, FitMode::Overflow);
        out_ << "return " << val << ";\n";
    } else if (void_return_) {
        // A bare RETURN in a function with no return value. `node.code` is
        // main()'s exit status, which a void function has nowhere to put.
        out_ << "return;\n";
    } else {
        out_ << "return " << mainEnd() << ";\n";   // the mainline: the program ends
    }
}

void CodeGen::visit(IfStmt& node) {
    emitIndent();
    out_ << "if (" << stripOuterParens(emitExpr(*node.condition)) << ") {\n";
    indent_++;
    emitStatements(node.then_body);
    indent_--;
    for (auto& branch : node.elseif_branches) {
        emitIndent();
        out_ << "} else if (" << stripOuterParens(emitExpr(*branch.condition)) << ") {\n";
        indent_++;
        emitStatements(branch.body);
        indent_--;
    }
    if (!node.else_body.empty()) {
        emitIndent();
        out_ << "} else {\n";
        indent_++;
        emitStatements(node.else_body);
        indent_--;
    }
    emitIndent();
    out_ << "}\n";
}

void CodeGen::visit(DowStmt& node) {
    emitIndent();
    out_ << "while (" << stripOuterParens(emitExpr(*node.condition)) << ") {\n";
    indent_++;
    emitStatements(node.body);
    indent_--;
    emitIndent();
    out_ << "}\n";
}

void CodeGen::visit(DouStmt& node) {
    emitIndent();
    out_ << "do {\n";
    indent_++;
    emitStatements(node.body);
    indent_--;
    // The test comes after the body; it is the DOU's.
    emitLineDirective(node.line);
    emitIndent();
    out_ << "} while (!(" << stripOuterParens(emitExpr(*node.condition)) << "));\n";
}

void CodeGen::visit(ForStmt& node) {
    emitIndent();
    std::string var = node.var;
    std::string start_val = emitExpr(*node.start);
    std::string end_val = emitExpr(*node.end);
    std::string by_val = node.by ? emitExpr(*node.by) : "1";

    if (node.downto) {
        out_ << "for (" << var << " = " << start_val << "; "
             << var << " >= " << end_val << "; "
             << var << " -= " << by_val << ") {\n";
    } else {
        out_ << "for (" << var << " = " << start_val << "; "
             << var << " <= " << end_val << "; "
             << var << " += " << by_val << ") {\n";
    }
    indent_++;
    emitStatements(node.body);
    indent_--;
    emitIndent();
    out_ << "}\n";
}

void CodeGen::visit(SelectStmt& node) {
    if (node.subject) {
        // SELECT operand: evaluated once, as on IBM i, so a WHEN-IS that
        // changes what the operand reads still compares the value it had.
        emitIndent();
        out_ << "{\n";
        indent_++;
        emitIndent();
        out_ << "const auto " << node.subject_var << " = " << emitExpr(*node.subject) << ";\n";
        if (node.when_branches.empty() && !node.other_body.empty()) {
            emitStatements(node.other_body);
        } else if (!node.when_branches.empty()) {
            std::unique_ptr<Expression> subj = std::move(node.subject);
            visit(node);   // the WHEN chain, with no subject left
            node.subject = std::move(subj);
        }
        indent_--;
        emitIndent();
        out_ << "}\n";
        return;
    }
    for (size_t i = 0; i < node.when_branches.size(); i++) {
        emitIndent();
        if (i == 0) {
            out_ << "if (" << stripOuterParens(emitExpr(*node.when_branches[i].condition)) << ") {\n";
        } else {
            out_ << "} else if (" << stripOuterParens(emitExpr(*node.when_branches[i].condition)) << ") {\n";
        }
        indent_++;
        emitStatements(node.when_branches[i].body);
        indent_--;
    }
    if (!node.other_body.empty()) {
        emitIndent();
        out_ << "} else {\n";
        indent_++;
        emitStatements(node.other_body);
        indent_--;
    }
    emitIndent();
    out_ << "}\n";
}

void CodeGen::visit(IterStmt&) {
    emitIndent();
    out_ << "continue;\n";
}

void CodeGen::visit(LeaveStmt&) {
    emitIndent();
    out_ << "break;\n";
}

std::string CodeGen::fieldTypeDefault(RPGType type, int length) {
    switch (type) {
        case RPGType::INT10: return "0";
        case RPGType::CHAR: return "std::string(" + std::to_string(length) + ", ' ')";
        case RPGType::VARCHAR: return "\"\"";
        case RPGType::PACKED:
        case RPGType::ZONED: return "0.0";
        case RPGType::IND: return "false";
        case RPGType::DATE: return "RpgDate{}";
        case RPGType::TIME: return "RpgTime{}";
        case RPGType::TIMESTAMP: return "RpgTimestamp{}";
        case RPGType::POINTER: return "nullptr";
        case RPGType::UNS: return "0u";
        case RPGType::FLOAT4: return "0.0f";
        case RPGType::FLOAT8: return "0.0";
        case RPGType::BINDEC: return "0";
        case RPGType::UCS2: return "\"\"";
        case RPGType::OBJECT: return "nullptr";
    }
    return "0";
}

// A subfield's length in bytes in the data structure: its declared type's
// size on IBM i, times its DIM. 0 when it cannot be worked out here.
static int subfieldBytes(const DSField& f) {
    int n = 0;
    switch (f.type) {
        case RPGType::CHAR:     n = f.length; break;
        case RPGType::VARCHAR:  n = f.length + 2; break;
        case RPGType::UCS2:     n = f.length * 2; break;
        case RPGType::ZONED:    n = f.digits; break;
        case RPGType::PACKED:   n = f.digits / 2 + 1; break;
        case RPGType::INT10: case RPGType::UNS:
            n = f.digits <= 3 ? 1 : f.digits <= 5 ? 2 : f.digits <= 10 ? 4 : 8; break;
        case RPGType::BINDEC:   n = f.digits <= 4 ? 2 : f.digits <= 9 ? 4 : 8; break;
        case RPGType::FLOAT4:   n = 4; break;
        case RPGType::FLOAT8:   n = 8; break;
        case RPGType::IND:      n = 1; break;
        case RPGType::DATE:     n = 10; break;
        case RPGType::TIME:     n = 8; break;
        case RPGType::TIMESTAMP: n = 26; break;
        case RPGType::POINTER:  n = 16; break;
        default: return 0;
    }
    return n * (f.dim > 0 ? f.dim : 1);
}

void CodeGen::visit(DclDS& node) {
    // BASED with LIKEDS: the layout is the parent's, laid over the bytes at
    // the pointer, so the subfields are copied in and it is emitted as a
    // BASED data structure of its own (always qualified, as LIKEDS is).
    if (!node.based_ptr.empty() && !node.like_ds.empty()) {
        if (const DclDS* parent = resolveDsDef(node.like_ds)) {
            node.fields = parent->fields;
            node.qualified = true;
            node.like_ds.clear();
        } else {
            report_semantic_error(node.line, "LIKEDS(" + node.like_ds + ") on " + node.name +
                ": no data structure of that name is declared (IBM: RNF7030)");
            return;
        }
    }
    // A subfield has a place in the structure's bytes, so a length.
    for (const auto& f : node.fields)
        if (f.type == RPGType::VARCHAR && f.length == 0 && f.overlay_field.empty())
            report_semantic_error(f.line > 0 ? f.line : node.line, "Subfield " + f.name +
                " needs a length: CHAR with no length is a standalone field, parameter or "
                "return value, not part of a data structure");
    // Store for LIKEDS lookup
    ds_defs_[node.name] = &node;
    // Without QUALIFIED, RPG names a subfield by its bare name. It lives
    // inside the DS's struct, so a bare reference resolves to DS.field (see
    // visit(Identifier) and attrsOf). An array DS or a TEMPLATE has no
    // single instance for a bare name to mean.
    if (!node.qualified && node.dim == 0 && !node.is_template && node.like_ds.empty()) {
        for (auto& f : node.fields) {
            std::string fname = f.name;
            if (!node.prefix.empty()) {
                fname = (node.prefix_nbr > 0 && static_cast<int>(fname.size()) > node.prefix_nbr)
                    ? node.prefix + fname.substr(node.prefix_nbr) : node.prefix + fname;
            }
            unqualified_subfields_[fname] = node.name;
        }
    }
    if (node.dim > 0) array_vars_.insert(node.name);

    if (!node.like_ds.empty()) {
        // LIKEDS: no struct to emit, just store reference
        if (in_procedure_) emitLocalDsInstance(node);
        return;
    }

    if (!node.extname.empty()) {
        // EXTNAME: externally described DS (stub)
        out_ << "struct " << node.name << "_t { /* EXTNAME(" << node.extname << ") - fields from file */\n"
             << "    std::string rpg_chars() const { return std::string(); }\n"
             << "    void rpg_set_chars(const std::string&) {}\n};\n";
        return;
    }

    // PREFIX renames the subfields an external description brings in; a
    // data structure whose subfields are written out has none to rename, and
    // IBM i rejects the keyword there (RNF3529).
    if (!node.prefix.empty() && node.extname.empty())
        report_semantic_error(node.line, "PREFIX is not allowed on data structure " + node.name +
            ", which is program-described; it applies only with EXTNAME or LIKEREC (IBM: RNF3529)");

    // Apply PREFIX to field names
    if (!node.prefix.empty()) {
        for (auto& f : node.fields) {
            if (node.prefix_nbr > 0 && static_cast<int>(f.name.size()) > node.prefix_nbr) {
                f.name = node.prefix + f.name.substr(node.prefix_nbr);
            } else {
                f.name = node.prefix + f.name;
            }
        }
    }

    if (!node.based_ptr.empty()) { emitBasedDs(node); return; }

    // A subfield placed by position (fixed-form From/To, free-form POS)
    // inside the bytes of an earlier character subfield shares those bytes,
    // just as OVERLAY would: on IBM i `TEXT 1 3A` and `NUM 1 3S 0` are two
    // views of bytes 1-3. Each subfield here is its own member, so such a
    // subfield becomes an overlay of the character one. Character and zoned
    // subfields only: their bytes are their characters, which is what
    // RpgCharOverlay/RpgNumOverlay read and write.
    //
    // img_from records where each subfield starts (0: not known until run
    // time), for rpg_chars() below.
    std::map<std::string, int> img_from;
    {
        auto bytesOf = subfieldBytes;
        struct Span { std::string name; int from, to; };
        std::vector<Span> charSpans;
        int next = 1;           // where a subfield without a position starts
        bool known = true;      // false once a size can't be worked out
        for (auto& f : node.fields) {
            if (!f.overlay_field.empty()) continue;  // adds no storage
            int bytes = (f.likeds.empty() && f.like_var.empty()) ? bytesOf(f) : 0;
            int from = f.pos > 0 ? f.pos : (known ? next : 0);
            img_from[f.name] = from;
            if (f.pos > 0 && bytes > 0 && f.dim == 0 &&
                (f.type == RPGType::CHAR || f.type == RPGType::ZONED)) {
                const Span* in = nullptr;
                for (auto& s : charSpans)
                    if (from >= s.from && from + bytes - 1 <= s.to) { in = &s; break; }
                if (in) {
                    f.overlay_field = in->name;
                    f.overlay_pos = from - in->from + 1;
                    continue;
                }
            }
            if (bytes == 0) { known = false; continue; }
            if (from > 0) {
                if (f.type == RPGType::CHAR && f.dim == 0)
                    charSpans.push_back({f.name, from, from + bytes - 1});
                next = std::max(next, from + bytes);
                if (f.pos > 0) known = true;
            }
        }
    }

    // Collect overlay fields (fields that overlay other fields)
    std::set<std::string> overlay_fields;
    for (auto& f : node.fields) {
        if (!f.overlay_field.empty()) {
            overlay_fields.insert(f.name);
        }
    }

    // Emit struct definition at file scope
    out_ << "struct " << node.name << "_t {\n";
    // Per-subfield LIKE(other) resolves against fields already declared
    // earlier in this same DS — the reliable, tested case. The var_types_/
    // var_lengths_ fallback (an outer standalone field) only helps when
    // that field's own DclS has already been visited by this point; at
    // top/main-line scope it usually hasn't, since visit(Program) emits
    // *every* DS struct definition before *any* standalone field (DS
    // structs are needed for procedure params — see visit(Program)'s
    // ds_stmts pass), regardless of the two statements' textual order.
    // Inside a DCL-PROC body, where declarations emit in textual order,
    // the fallback does apply. Unresolved LIKE falls back to the field's
    // own placeholder type, same as top-level DclS's LIKE handling above.
    std::map<std::string, std::pair<RPGType, int>> ds_local_types;
    // A subfield starts with the same value a standalone field of its type
    // does: CHAR(n) as n blanks, numerics as zero. Emitted as a default
    // member initializer, so every element of a DS array and every LIKEDS
    // copy of the struct starts that way too. A CHAR subfield used to be
    // an empty string, which is not a value RPG can produce.
    auto zeroFor = [](RPGType t, int len) -> std::string {
        if (t == RPGType::CHAR && len > 0) return " = std::string(" + std::to_string(len) + ", ' ')";
        if (t == RPGType::INT10 || t == RPGType::UNS || t == RPGType::BINDEC) return " = 0";
        if (t == RPGType::PACKED || t == RPGType::ZONED ||
            t == RPGType::FLOAT4 || t == RPGType::FLOAT8) return " = 0.0";
        if (t == RPGType::IND) return " = false";
        if (t == RPGType::POINTER) return " = nullptr";
        return "";  // class types (dates, strings) construct themselves
    };
    // ...except that on IBM i a data structure without INZ starts as BLANKS,
    // and a subfield reads as whatever blank bytes decode to: an INT(10)
    // x'40404040' = 1077952576, a PACKED or ZONED no valid decimal data
    // (runtime/rpg_runtime.h, "Blank storage"). Verified on PUB400: test23
    // displayed 1077952576, test249 ended in a decimal data error. So the
    // struct's members start blank, and INZ -- on the DS or a subfield --
    // is applied where each instance is declared (emitDsInit). The PSDS is
    // filled in by the system and keeps its zeros. Dates, times, VARCHARs
    // and indicators have no blank state here and keep their defaults;
    // a pointer is *NULL on IBM i too.
    auto blankFor = [&](RPGType t, int len, int digits = 0) -> std::string {
        if (node.is_psds) return zeroFor(t, len);
        if (t == RPGType::INT10 || t == RPGType::UNS || t == RPGType::BINDEC) {
            int n = digits > 0 ? digits : len;
            int bytes = t == RPGType::BINDEC ? (n <= 4 ? 2 : 4)
                      : n == 3 ? 1 : n == 5 ? 2 : 4;
            return bytes == 1 ? " = 64" : bytes == 2 ? " = 16448" : " = 1077952576";
        }
        if (t == RPGType::PACKED || t == RPGType::ZONED) return " = rpg_blank_dec()";
        if (t == RPGType::FLOAT4) return " = rpg_blank_float4()";
        if (t == RPGType::FLOAT8) return " = rpg_blank_float8()";
        return zeroFor(t, len);
    };
    auto initFor = blankFor;
    // A DIM(n) subfield: an array within the DS, each element starting as
    // a field of its type does.
    auto emitDimSubfield = [&](const DSField& f, RPGType type, int length, int digits) {
        out_ << "    std::array<" << typeToString(type, length, digits) << ", " << f.dim
             << "> " << f.name;
        std::string blank = initFor(type, length, digits);
        if (type == RPGType::CHAR && length > 0)
            out_ << " = rpg_filled_array<std::string, " << f.dim << ">(std::string("
                 << length << ", ' '))";
        else if (!blank.empty() && blank != " = 0" && blank != " = 0.0" &&
                 blank != " = false" && blank != " = nullptr")
            out_ << " = rpg_filled_array<" << typeToString(type, length, digits) << ", " << f.dim
                 << ">(" << blank.substr(3) << ")";
        else
            out_ << "{}"; // numeric elements zero, not indeterminate
    };
    // subfield name -> (ultimate base subfield, 1-based position in it)
    std::map<std::string, std::pair<std::string, int>> ds_overlay_bases;
    for (auto& f : node.fields) {
        if (!f.overlay_field.empty()) {
            // OVERLAY redefines bytes that belong to another subfield; it
            // does not add storage. Emitting it as an independent member
            // (which is what used to happen) meant writing either field
            // left the other untouched -- exactly the opposite of what
            // the keyword means -- so the subfield becomes a view instead.
            //
            // Resolve to the ultimate base, so an overlay of an overlay
            // accumulates its offset rather than pointing at a view.
            std::string base = f.overlay_field;
            int absPos = (f.overlay_pos > 0) ? f.overlay_pos : 1;
            for (int guard = 0; guard < 32; ++guard) {
                auto bit = ds_overlay_bases.find(base);
                if (bit == ds_overlay_bases.end()) break;
                absPos += bit->second.second - 1;
                base = bit->second.first;
            }

            auto bt = ds_local_types.find(base);
            int width = (f.length > 0) ? f.length : f.digits;
            bool baseIsChar = bt != ds_local_types.end() &&
                              (bt->second.first == RPGType::CHAR ||
                               bt->second.first == RPGType::VARCHAR);
            bool ovlNumeric = (f.type == RPGType::PACKED || f.type == RPGType::ZONED ||
                               f.type == RPGType::INT10  || f.type == RPGType::UNS);
            bool ovlChar = (f.type == RPGType::CHAR || f.type == RPGType::VARCHAR);

            if (bt == ds_local_types.end()) {
                report_semantic_error(0, "OVERLAY(" + f.overlay_field + ") on subfield '" +
                    f.name + "': no subfield named '" + base +
                    "' is declared earlier in this data structure");
            } else if (!baseIsChar) {
                // A numeric subfield is a double here, with no byte layout
                // to lay anything over. Saying so beats silently sharing
                // nothing, which is the bug this change exists to fix.
                report_semantic_error(0, "OVERLAY(" + f.overlay_field + ") on subfield '" +
                    f.name + "': the overlaid field must be character; this compiler "
                    "gives a numeric subfield no byte-level representation to redefine");
            } else if (!ovlChar && !ovlNumeric) {
                report_semantic_error(0, "OVERLAY(" + f.overlay_field + ") on subfield '" +
                    f.name + "': only character and numeric subfields can overlay another field");
            } else if (ovlChar) {
                out_ << "    RpgCharOverlay " << f.name << "() { return RpgCharOverlay("
                     << base << ", " << absPos << ", " << width << "); }"
                     << " // OVERLAY(" << f.overlay_field;
                if (f.overlay_pos > 0) out_ << ":" << f.overlay_pos;
                out_ << ")\n";
            } else {
                out_ << "    RpgNumOverlay " << f.name << "() { return RpgNumOverlay("
                     << base << ", " << absPos << ", " << width << ", " << f.decimals << "); }"
                     << " // OVERLAY(" << f.overlay_field;
                if (f.overlay_pos > 0) out_ << ":" << f.overlay_pos;
                out_ << ")\n";
            }
            ds_overlay_bases[f.name] = {base, absPos};
            overlay_subfields_[node.name].insert(f.name);
            ds_local_types[f.name] = {f.type, f.length};
        } else if (!f.likeds.empty()) {
            // LIKEDS subfield: emit nested struct type, an array of it with DIM
            if (f.dim > 0)
                out_ << "    std::array<" << f.likeds << "_t, " << f.dim << "> " << f.name
                     << "; // DIM(" << f.dim << ")\n";
            else
                out_ << "    " << f.likeds << "_t " << f.name << ";\n";
        } else if (!f.like_var.empty()) {
            // Per-subfield LIKE(other): resolve type/length from an earlier
            // subfield in this DS, else an outer standalone field. In a
            // QUALIFIED DS the subfields are not names of their own, so a
            // sibling is LIKE(ds.field); LIKE(field) alone is RNF7030.
            std::string like = f.like_var;
            size_t dot = like.find('.');
            if (dot != std::string::npos && like.substr(0, dot) == node.name)
                like = like.substr(dot + 1);
            else if (dot == std::string::npos && node.qualified && ds_local_types.count(like) &&
                     !var_types_.count(like))
                report_semantic_error(f.line ? f.line : node.line, "LIKE(" + like + ") on subfield " + f.name +
                    ": " + like + " is a subfield of the QUALIFIED data structure " + node.name +
                    ", so it is not defined on its own; write LIKE(" + node.name + "." + like +
                    ") (IBM: RNF7030)");
            RPGType rtype = f.type;
            int rlen = f.length;
            auto lit = ds_local_types.find(like);
            if (lit != ds_local_types.end()) {
                rtype = lit->second.first;
                rlen = lit->second.second;
            } else {
                auto git = var_types_.find(like);
                if (git != var_types_.end()) {
                    rtype = git->second;
                    rlen = var_lengths_[like];
                } else if (like.find('.') != std::string::npos) {
                    // A subfield of another data structure, at any depth.
                    FieldAttrs a = attrsOfName(like);
                    if (a.known) { rtype = a.type; rlen = a.length; }
                    else report_semantic_error(f.line ? f.line : node.line, "LIKE(" + like +
                        ") on subfield " + f.name + ": " + like +
                        " is not a subfield of a data structure (IBM: RNF7030)");
                }
            }
            if (f.dim > 0) {
                emitDimSubfield(f, rtype, rlen, 0);
                out_ << "; // LIKE(" << f.like_var << ") DIM(" << f.dim << ")\n";
            } else {
                out_ << "    " << typeToString(rtype, rlen) << " " << f.name << initFor(rtype, rlen)
                     << "; // LIKE(" << f.like_var << ")\n";
            }
            ds_local_types[f.name] = {rtype, rlen};
        } else if (f.dim > 0) {
            // Per-subfield DIM(n): the subfield itself is an array within the DS.
            emitDimSubfield(f, f.type, f.length, f.digits);
            out_ << "; // DIM(" << f.dim << ")\n";
            ds_local_types[f.name] = {f.type, f.length};
        } else if (f.pos > 0) {
            // POS field: emit with comment showing position
            out_ << "    " << typeToString(f.type, f.length, f.digits) << " " << f.name
                 << initFor(f.type, f.length, f.digits) << "; // POS(" << f.pos << ")\n";
            ds_local_types[f.name] = {f.type, f.length};
        } else {
            out_ << "    " << typeToString(f.type, f.length, f.digits) << " " << f.name
                 << initFor(f.type, f.length, f.digits) << ";\n";
            ds_local_types[f.name] = {f.type, f.length};
        }
    }
    // The data structure as a character value of its whole length.
    out_ << "    std::string rpg_chars() const {\n"
         << "        std::string __s; size_t __n = 0;\n";
    // ...and back: the subfields from those bytes (rpg_set_chars), when the
    // data structure is passed to a program that may change it.
    std::ostringstream setc;
    setc << "    void rpg_set_chars(const std::string& __s) {\n"
         << "        size_t __n = 0; (void)__s; (void)__n;\n";
    for (auto& f : node.fields) {
        if (!f.overlay_field.empty()) continue;
        std::string img;
        auto imageOf = [&](const std::string& v, RPGType t, int len, int digits, int dec) -> std::string {
            switch (t) {
                case RPGType::CHAR:    return "rpg_img_char(" + v + ", " + std::to_string(len) + ")";
                case RPGType::UCS2:    return "rpg_img_char(" + v + ", " + std::to_string(len * 2) + ")";
                case RPGType::VARCHAR: return "rpg_img_varchar(" + v + ", " + std::to_string(len) + ")";
                case RPGType::ZONED:
                    return "rpg_img_zoned(" + v + ", " + std::to_string(digits) + ", " + std::to_string(dec) + ")";
                case RPGType::PACKED:
                    return "rpg_img_packed(" + v + ", " + std::to_string(digits) + ", " + std::to_string(dec) + ")";
                case RPGType::INT10: case RPGType::UNS:
                    return "rpg_img_int(static_cast<long long>(" + v + "), " +
                           std::to_string(digits <= 3 ? 1 : digits <= 5 ? 2 : digits <= 10 ? 4 : 8) + ")";
                case RPGType::BINDEC:
                    return "rpg_img_int(static_cast<long long>(" + v + "), " +
                           std::to_string(digits <= 4 ? 2 : digits <= 9 ? 4 : 8) + ")";
                case RPGType::FLOAT4:  return "rpg_img_float(" + v + ", 4)";
                case RPGType::FLOAT8:  return "rpg_img_float(" + v + ", 8)";
                case RPGType::IND:     return "std::string(1, " + v + " ? '1' : '0')";
                case RPGType::DATE: case RPGType::TIME: case RPGType::TIMESTAMP:
                    return "rpg_to_char(" + v + ")";
                default:               return "std::string(16, '\\0')";
            }
        };
        RPGType t = f.type;
        int len = f.length, digits = f.digits, dec = f.decimals;
        if (!f.like_var.empty()) {
            std::string like = f.like_var;
            size_t dot = like.find('.');
            // LIKE(thisds.field) is a sibling; LIKE(otherds.field), at any
            // depth, is resolved through that data structure.
            bool other = dot != std::string::npos && like.substr(0, dot) != node.name;
            if (dot != std::string::npos && !other) like = like.substr(dot + 1);
            bool found = false;
            if (other) {
                FieldAttrs a = attrsOfName(like);
                if (a.known) {
                    t = a.type; len = a.length; digits = a.digits; dec = a.decimals; found = true;
                }
            }
            for (auto& g : node.fields)
                if (!found && g.name == like && &g != &f) {
                    t = g.type; len = g.length; digits = g.digits; dec = g.decimals; found = true; break;
                }
            if (!found && var_types_.count(like)) {
                t = var_types_[like]; len = var_lengths_[like];
                digits = var_digits_[like]; dec = var_decimals_[like];
            }
            if (digits == 0) digits = len;
        }
        std::string from = std::to_string(img_from.count(f.name) ? img_from[f.name] : 0);
        // The value back from a subfield's bytes __b.
        auto valueOf = [&](const std::string& v) -> std::string {
            switch (t) {
                case RPGType::CHAR: case RPGType::UCS2: return "__b";
                case RPGType::VARCHAR: return "rpg_unimg_varchar(__b, " + std::to_string(len) + ")";
                case RPGType::ZONED:   return "rpg_unimg_zoned(__b, " + std::to_string(dec) + ")";
                case RPGType::PACKED:  return "rpg_unimg_packed(__b, " + std::to_string(dec) + ")";
                case RPGType::INT10: case RPGType::BINDEC:
                    return "static_cast<std::decay_t<decltype(" + v + ")>>(rpg_unimg_int(__b))";
                case RPGType::UNS:
                    return "static_cast<std::decay_t<decltype(" + v + ")>>(rpg_unimg_uns(__b))";
                case RPGType::FLOAT4: case RPGType::FLOAT8:
                    return "static_cast<std::decay_t<decltype(" + v + ")>>(rpg_unimg_float(__b))";
                case RPGType::IND:     return "(__b[0] == '1')";
                case RPGType::DATE: case RPGType::TIMESTAMP:
                    return "std::decay_t<decltype(" + v + ")>(__b)";
                case RPGType::TIME:    // *ISO is hh.mm.ss; a time is held as hh:mm:ss
                    return "RpgTime([&] { std::string t = __b; for (auto& c : t) if (c == '.') c = ':'; return t; }())";
                default: return "";
            }
        };
        if (!f.likeds.empty()) {
            if (f.dim > 0)
                setc << "        { int __k = 0; for (auto& __e : " << f.name << ") { std::string __b = "
                     << "rpg_img_take(__s, __n, __k++ == 0 ? " << from << " : 0, __e.rpg_chars().size()); "
                     << "__e.rpg_set_chars(__b); } }\n";
            else
                setc << "        { std::string __b = rpg_img_take(__s, __n, " << from << ", " << f.name
                     << ".rpg_chars().size()); " << f.name << ".rpg_set_chars(__b); }\n";
        } else if (!valueOf("x").empty()) {
            if (f.dim > 0)
                setc << "        { int __k = 0; for (auto& __e : " << f.name << ") { std::string __b = "
                     << "rpg_img_take(__s, __n, __k++ == 0 ? " << from << " : 0, ("
                     << imageOf("__e", t, len, digits, dec) << ").size()); __e = " << valueOf("__e") << "; } }\n";
            else
                setc << "        { std::string __b = rpg_img_take(__s, __n, " << from << ", ("
                     << imageOf(f.name, t, len, digits, dec) << ").size()); " << f.name << " = "
                     << valueOf(f.name) << "; }\n";
        } else {
            // A pointer has no character form to come back from.
            setc << "        { std::string __b = rpg_img_take(__s, __n, " << from << ", ("
                 << imageOf(f.name, t, len, digits, dec) << ").size()); (void)__b; }\n";
        }
        if (!f.likeds.empty()) {
            if (f.dim > 0)
                out_ << "        { std::string __a; for (const auto& __e : " << f.name
                     << ") __a += __e.rpg_chars(); rpg_img_put(__s, __n, " << from << ", __a); }\n";
            else
                out_ << "        rpg_img_put(__s, __n, " << from << ", " << f.name << ".rpg_chars());\n";
        } else if (f.dim > 0) {
            out_ << "        { std::string __a; for (const auto& __e : " << f.name << ") __a += "
                 << imageOf("__e", t, len, digits, dec) << "; rpg_img_put(__s, __n, " << from << ", __a); }\n";
        } else {
            out_ << "        rpg_img_put(__s, __n, " << from << ", " << imageOf(f.name, t, len, digits, dec) << ");\n";
        }
    }
    out_ << "        return __s;\n    }\n";
    out_ << setc.str() << "    }\n";
    out_ << "};\n";
    if (in_procedure_) emitLocalDsInstance(node);
}

// A data structure declared in a procedure: its storage is local, so the
// instance is declared (and initialized) where the declaration is. Program
// level ones are declared with the module globals (visit(Program)).
// A data structure BASED(ptr): a struct of views onto the bytes at ptr,
// one accessor per subfield (as OVERLAY subfields are), in IBM i's byte
// formats, so it reads and writes whatever the pointer addresses -- *IN
// through %ADDR(*IN), or storage from %ALLOC. The instance holds the
// pointer's address and follows it as it changes (emitBasedDsInstance).
void CodeGen::emitBasedDs(DclDS& node) {
    based_ds_len_[node.name] = emitViewStruct(node, true);
    if (in_procedure_) { emitBasedDsInstance(node); emitDebugAlias(node.name); }
}

// The view struct for a BASED data structure (root: its bytes are at the
// pointer) or for a LIKEDS subfield inside one (its bytes are at an
// address the enclosing view gives it). A LIKEDS subfield's layout is
// copied into a synthetic data structure of its own, emitted first, so
// that ds.sub.field finds accessors all the way down. Returns the length.
int CodeGen::emitViewStruct(DclDS& node, bool root) {
    // LIKE takes the declaration it names; LIKEDS a view type of its own.
    for (auto& f : node.fields) {
        int line = f.line ? f.line : node.line;
        if (!f.like_var.empty()) {
            std::string like = f.like_var;
            size_t dot = like.find('.');
            if (dot != std::string::npos && like.substr(0, dot) == node.name) like = like.substr(dot + 1);
            bool found = false;
            for (auto& g : node.fields)
                if (&g != &f && g.name == like && g.like_var.empty() && g.likeds.empty()) {
                    f.type = g.type; f.length = g.length; f.digits = g.digits; f.decimals = g.decimals;
                    found = true;
                    break;
                }
            if (!found) {
                FieldAttrs a = attrsOfName(like);
                if (!a.known && var_types_.count(like)) {
                    a.known = true;
                    a.type = var_types_[like];
                    a.length = var_lengths_.count(like) ? var_lengths_[like] : 0;
                    a.digits = var_digits_.count(like) ? var_digits_[like] : 0;
                    a.decimals = var_decimals_.count(like) ? var_decimals_[like] : 0;
                } else if (!a.known && global_dcls_.count(like)) {
                    // A main-section field, declared after the data
                    // structures are emitted.
                    const DclS* d = global_dcls_[like];
                    if (d->like_var.empty()) {
                        a.known = true;
                        a.type = d->type; a.length = d->length; a.digits = d->digits; a.decimals = d->decimals;
                    }
                }
                if (!a.known) {
                    report_semantic_error(line, "LIKE(" + f.like_var + ") on subfield " + f.name +
                        ": no field of that name is declared before it (IBM: RNF7030)");
                    continue;
                }
                f.type = a.type; f.length = a.length; f.digits = a.digits; f.decimals = a.decimals;
            }
            f.like_var.clear();
        }
        if (!f.likeds.empty() && !based_view_names_.count(f.likeds)) {
            const DclDS* parent = resolveDsDef(f.likeds);
            if (!parent) {
                report_semantic_error(line, "LIKEDS(" + f.likeds + ") on subfield " + f.name +
                    ": no data structure of that name is declared (IBM: RNF7030)");
                continue;
            }
            auto view = std::make_unique<DclDS>(node.name + "__" + f.name);
            view->fields = parent->fields;
            view->qualified = true;
            view->based_ptr = "*VIEW";
            view->line = node.line;
            DclDS* v = view.get();
            synthetic_ds_.push_back(std::move(view));
            ds_defs_[v->name] = v;
            based_view_names_.insert(v->name);
            based_ds_len_[v->name] = emitViewStruct(*v, false);
            f.likeds = v->name;
        }
    }

    std::map<std::string, int> from_of;
    int next = 1, extent = 0;
    std::ostringstream body;
    for (auto& f : node.fields) {
        int line = f.line ? f.line : node.line;
        DSField elem = f;
        elem.dim = 0;
        int one = !f.likeds.empty() ? based_ds_len_[f.likeds] : subfieldBytes(elem);
        if (one == 0) continue;   // reported above, or a type with no size
        int bytes = one * (f.dim > 0 ? f.dim : 1);
        int from;
        if (f.overlay_field == node.name) {
            // OVERLAY(ds:pos): at that position of the data structure itself.
            from = f.overlay_pos > 0 ? f.overlay_pos : 1;
        } else if (!f.overlay_field.empty()) {
            auto b = from_of.find(f.overlay_field);
            if (b == from_of.end()) {
                report_semantic_error(line, "OVERLAY(" + f.overlay_field + ") on subfield " + f.name +
                    ": no earlier subfield of that name");
                continue;
            }
            from = b->second + (f.overlay_pos > 0 ? f.overlay_pos : 1) - 1;
        } else {
            from = f.pos > 0 ? f.pos : next;
            next = std::max(next, from + bytes);
        }
        from_of[f.name] = from;
        extent = std::max(extent, from + bytes - 1);

        // The view of one element at address p, and its C++ type.
        std::string type, make;
        char kind = 0;
        if (!f.likeds.empty()) {
            type = f.likeds + "_t";
            make = type + "{p}";
        } else switch (f.type) {
            case RPGType::CHAR:
                type = "RpgCharOverlay";
                make = "RpgCharOverlay(p, 1, " + std::to_string(one) + ")";
                break;
            case RPGType::IND:
                type = "RpgIndView";
                make = "RpgIndView(p)";
                break;
            case RPGType::INT10: case RPGType::UNS:
                type = "RpgImgInt";
                make = "RpgImgInt(p, " + std::to_string(one) + ", " +
                       (f.type == RPGType::UNS ? "true" : "false") + ")";
                break;
            case RPGType::ZONED:  kind = 'Z'; break;
            case RPGType::PACKED: kind = 'P'; break;
            case RPGType::BINDEC: kind = 'B'; break;
            case RPGType::FLOAT4: case RPGType::FLOAT8: kind = 'F'; break;
            default:
                report_semantic_error(line, "Subfield " + f.name + " of BASED data structure " + node.name +
                    ": only character, indicator and numeric subfields, and data structures "
                    "of them, are supported in a BASED data structure yet");
                continue;
        }
        if (kind) {
            type = "RpgImgNum";
            make = "RpgImgNum(p, " + std::to_string(one) + ", '" + kind + "', " +
                   std::to_string(f.digits) + ", " + std::to_string(f.decimals) + ")";
        }
        std::string at = "__at() + " + std::to_string(from - 1);
        if (f.dim > 0)
            body << "    auto " << f.name << "() const { return rpg_view_array<" << type << ">(" << at
                 << ", " << one << ", " << f.dim << ", [](char* p) { return " << make << "; }); }\n";
        else
            body << "    " << type << " " << f.name << "() const { char* p = " << at << "; return "
                 << make << "; }\n";
        overlay_subfields_[node.name].insert(f.name);
    }
    int len = node.len > 0 ? node.len : extent;
    if (node.len > 0 && extent > node.len)
        report_semantic_error(node.line, "Data structure " + node.name + " is LEN(" + std::to_string(node.len) +
            "), but its subfields reach position " + std::to_string(extent) + " (IBM: RNF3577)");

    out_ << "struct " << node.name << "_t {   // " << (root ? "BASED(" + node.based_ptr + ")" : std::string("a view")) << "\n";
    if (root) {
        out_ << "    void** __pp = nullptr;\n";
        out_ << "    char* __at() const { return rpg_based_at(__pp ? *__pp : nullptr); }\n";
    } else {
        out_ << "    char* __b = nullptr;\n";
        out_ << "    char* __at() const { return __b; }\n";
    }
    out_ << body.str();
    out_ << "    std::string rpg_chars() const { return std::string(__at(), " << len << "); }\n";
    out_ << "    void rpg_set_chars(const std::string& s) const { rpg_based_put(__at(), s, " << len << "); }\n";
    out_ << "};\n";
    return len;
}

// Whether a pointer of this name is declared where a BASED data structure
// in the current scope can see it: in the procedure being emitted, or in
// the main source section.
bool CodeGen::pointerDeclared(const std::string& name) const {
    if (in_procedure_ && current_proc_node_) {
        for (auto& p : current_proc_node_->interface.params)
            if (p.name == name) return true;
        for (auto& st : current_proc_node_->body)
            if (auto* d = dynamic_cast<const DclS*>(st.get()); d && d->name == name) return true;
    }
    return global_decl_names_.count(name) > 0;
}

// The instance of a BASED data structure, bound to its pointer. A pointer
// declared nowhere is declared here, as IBM i declares it implicitly.
void CodeGen::emitBasedDsInstance(const DclDS& node) {
    const std::string& p = node.based_ptr;
    if (!pointerDeclared(p) && !var_types_.count(p)) {
        emitIndent();
        out_ << "void* " << p << " = nullptr;   // declared by BASED(" << p << ")\n";
        var_types_[p] = RPGType::POINTER;
    }
    emitIndent();
    out_ << node.name << "_t " << node.name << "{reinterpret_cast<void**>(&" << p << ")};\n";
}

void CodeGen::emitLocalDsInstance(const DclDS& node) {
    if (node.is_template) return;
    if (!node.based_ptr.empty()) return;   // emitBasedDs declares it
    std::string type_name = node.like_ds.empty() ? node.name + "_t" : node.like_ds + "_t";
    emitIndent();
    if (node.dim > 0 && (node.dim_type == 1 || node.dim_type == 2))
        out_ << "std::vector<" << type_name << "> " << node.name << ";\n";
    else if (node.dim > 0)
        out_ << "std::array<" << type_name << ", " << node.dim << "> " << node.name << ";\n";
    else
        out_ << type_name << " " << node.name << ";\n";
    bool dft = false, subf = false;
    if (const DclDS* layout = dsInitPlan(node, dft, subf))
        if (!(node.dim > 0 && node.dim_type != 0))
            emitDsInit(node.name, node.like_ds.empty() ? node.name : node.like_ds, *layout,
                       dft, subf, node.dim > 0);
    emitDebugAlias(node.name);
}

const DclDS* CodeGen::dsInitPlan(const DclDS& ds, bool& dft, bool& subf) const {
    dft = subf = false;
    if (ds.is_psds || ds.is_template || !ds.extname.empty() || !ds.based_ptr.empty()) return nullptr;
    if (ds.like_ds.empty()) {
        dft = !ds.inz.empty();
        subf = true;
        return &ds;
    }
    // LIKEDS copies the layout, not the initialization: without INZ the
    // copy is blank, INZ gives it defaults, INZ(*LIKEDS) the parent's own.
    const DclDS* parent = resolveDsDef(ds.like_ds);
    if (!parent) return nullptr;
    if (ds.inz == "*DFT") dft = true;
    else if (ds.inz == "*LIKEDS") { dft = !parent->inz.empty(); subf = true; }
    return parent;
}

void CodeGen::emitDsInit(const std::string& target, const std::string& decl, const DclDS& layout,
                         bool dft, bool subf, bool isArray) {
    bool anySubf = false;
    if (subf)
        for (const auto& f : layout.fields)
            if (f.overlay_field.empty() && (f.inz_value || f.inz_default)) anySubf = true;
    if (!dft && !anySubf) return;
    std::string elem = target;
    if (isArray) {
        elem = "__inz";
        emitIndent();
        out_ << "for (auto& " << elem << " : " << target << ") {\n";
        indent_++;
    }
    if (dft) emitClearDs(elem, decl, layout, false, 1);
    if (anySubf) {
        for (const auto& f : layout.fields) {
            if (!f.overlay_field.empty() || !(f.inz_value || f.inz_default)) continue;
            RPGType t = f.type;
            int len = f.length, dec = f.decimals;
            FieldAttrs a = attrsOfName(decl + "." + f.name);
            if (a.known) { t = a.type; len = a.length; dec = a.decimals; }
            std::string v;
            if (!f.inz_value) {
                v = fieldTypeDefault(t, len);
            } else {
                auto* id = dynamic_cast<const Identifier*>(f.inz_value.get());
                if (id) v = figConstValueLen(id->name, t, len);
                if (v.empty()) {
                    v = emitExpr(*f.inz_value);
                    if (t == RPGType::DATE) v = "RpgDate(" + v + ")";
                    else if (t == RPGType::TIME) v = "RpgTime(" + v + ")";
                    else if (t == RPGType::TIMESTAMP) v = "RpgTimestamp(" + v + ")";
                    else v = fitValue(t, len, dec, v);
                }
            }
            emitIndent();
            std::string ft = elem + "." + f.name;
            if (f.dim > 0) out_ << "for (auto& __e : " << ft << ") __e = " << v << ";\n";
            else out_ << ft << " = " << v << ";\n";
        }
    }
    if (isArray) {
        indent_--;
        emitIndent();
        out_ << "}\n";
    }
}

void CodeGen::visit(DclEnum& node) {
    // Each constant is typed from its value, as a DCL-C is: IBM allows
    // character values ('O') as well as numeric ones.
    auto constDecl = [&](const EnumConstant& c) {
        std::string type = "int";
        if (dynamic_cast<StringLiteral*>(c.value.get())) type = "std::string";
        else if (dynamic_cast<FloatLiteral*>(c.value.get())) type = "double";
        return "const " + type + " " + c.name + " = " + emitExpr(*c.value) + ";\n";
    };
    // `x IN enum` tests x against every constant.
    std::vector<std::string>& members = enum_members_[node.name];
    members.clear();
    for (const auto& c : node.constants) {
        members.push_back(node.qualified ? node.name + "." + c.name : c.name);
        const_cats_[members.back()] = argCategory(*c.value);
    }

    // For QUALIFIED enums, we need RPG's dot-access (COLORS.RED) to work.
    // C++ enum class uses ::, so we register as a "DS-like" to make DotExpr
    // emit the right field access. We use a simple struct with non-static members
    // and create an instance.
    if (node.qualified) {
        // Emit a local struct + instance to support dot-qualified access
        emitIndent();
        out_ << "struct " << node.name << "_t {\n";
        indent_++;
        for (const auto& c : node.constants) { emitIndent(); out_ << constDecl(c); }
        indent_--;
        emitIndent();
        out_ << "};\n";
        emitIndent();
        out_ << node.name << "_t " << node.name << ";\n";
    } else {
        // Non-qualified: emit as plain constants
        for (const auto& c : node.constants) { emitIndent(); out_ << constDecl(c); }
    }
}

void CodeGen::checkQualifiedRef(const std::string& ds, const std::string& field) {
    auto it = ds_defs_.find(ds);
    if (it == ds_defs_.end()) return;
    const DclDS* d = it->second;
    // LIKEDS makes a DS qualified implicitly.
    if (d->qualified || !d->like_ds.empty()) return;
    if (!reported_unqual_refs_.insert(ds + "." + field).second) return;
    report_semantic_error(cur_stmt_line_, "data structure " + ds + " is not QUALIFIED, so its "
        "subfield is named " + field + " alone, not " + ds + "." + field +
        "; add QUALIFIED to the DS to use the qualified form (IBM: RNF7030)");
}

void CodeGen::visit(DotExpr& node) {
    if (auto* obj = dynamic_cast<Identifier*>(node.object.get()); obj && !in_bare_subfield_)
        checkQualifiedRef(obj->name, node.field);
    // An OVERLAY subfield is a view built on demand, not a data member, so
    // it is reached by calling its accessor. Whether it is one depends on
    // the layout the object has, which a LIKEDS data structure, parameter
    // or subfield takes from its parent.
    std::function<const DclDS*(const Expression&)> layoutOf = [&](const Expression& e) -> const DclDS* {
        if (auto* id = dynamic_cast<const Identifier*>(&e)) {
            auto lp = likeds_params_.find(id->name);
            if (lp != likeds_params_.end()) return resolveDsDef(lp->second);
        }
        if (auto* dot = dynamic_cast<const DotExpr*>(&e)) {
            const DclDS* parent = layoutOf(*dot->object);
            if (!parent) return nullptr;
            for (auto& f : parent->fields)
                if (f.name == dot->field && !f.likeds.empty()) return resolveDsDef(f.likeds);
            return nullptr;
        }
        return dsOfExpr(e);
    };
    auto isOverlay = [&](const std::string& dsName) {
        auto it = overlay_subfields_.find(dsName);
        if (it != overlay_subfields_.end() && it->second.count(node.field) > 0) return true;
        const DclDS* layout = layoutOf(*node.object);
        if (!layout) return false;
        it = overlay_subfields_.find(layout->name);
        return it != overlay_subfields_.end() && it->second.count(node.field) > 0;
    };

    // Check if object is a FuncCall — treat as array(idx).field
    auto* fc = dynamic_cast<FuncCall*>(node.object.get());
    if (fc && fc->args.size() == 1) {
        expr_ << elemRef(fc->name, subExpr(*fc->args[0])) << "." << node.field;
        if (isOverlay(fc->name)) expr_ << "()";
    } else {
        node.object->accept(*this);
        expr_ << "." << node.field;
        auto* obj = dynamic_cast<Identifier*>(node.object.get());
        if (isOverlay(obj ? obj->name : std::string())) expr_ << "()";
    }
}

void CodeGen::visit(ArrayAccess& node) {
    // "DS.FIELD" is an element of a DIM'd subfield; the DS must be QUALIFIED.
    size_t dot = node.name.find('.');
    if (dot != std::string::npos && node.name.find('.', dot + 1) == std::string::npos)
        checkQualifiedRef(node.name.substr(0, dot), node.name.substr(dot + 1));
    // A table -- an array whose name begins with TAB -- is not indexed: its
    // name stands for the element %TLOOKUP last found (RNF0752).
    if (array_sort_.count(node.name)) {
        std::string up = node.name;
        for (auto& c : up) c = toupper((unsigned char)c);
        if (up.rfind("TAB", 0) == 0)
            report_semantic_error(cur_stmt_line_, "The name of table " + node.name +
                " begins with TAB, so an index is not allowed; fill a table from "
                "compile-time data (CTDATA), and search it with %TLOOKUP (IBM: RNF0752)");
    }
    // arr(*NEXT): the element after the last, which a DIM(*AUTO) array
    // grows to hold when it is assigned -- as on IBM i.
    if (auto* nx = dynamic_cast<Identifier*>(node.index.get()); nx && nx->name == "*NEXT") {
        if (!auto_arrays_.count(node.name))
            report_semantic_error(cur_stmt_line_, node.name + "(*NEXT): *NEXT is the index of "
                "a new element, so it is for an array declared DIM(*AUTO : max)");
        expr_ << elemRef(node.name, "(static_cast<int>(" + node.name + ".size()) + 1)");
        return;
    }
    if (node.name.find('.') == std::string::npos) {
        std::string q = unqualArray(node.name);
        if (!q.empty()) { expr_ << elemRef(accessorPath(q), subExpr(*node.index)); return; }
    }
    expr_ << elemRef(accessorPath(node.name), subExpr(*node.index));
}

// A bare name that is a DIM subfield of a data structure without
// QUALIFIED, as "DS.NAME"; "" for any other name. Its elements are
// written NAME(i), with no data structure name.
std::string CodeGen::unqualArray(const std::string& name) const {
    if (var_types_.count(name) || array_vars_.count(name)) return "";
    auto uq = unqualified_subfields_.find(name);
    if (uq == unqualified_subfields_.end()) return "";
    const DclDS* ds = resolveDsDef(uq->second);
    if (!ds) return "";
    for (auto& f : ds->fields)
        if (f.name == name && f.dim > 0) return uq->second + "." + name;
    return "";
}

// A qualified name as C++ spells it: a subfield that is an accessor (an
// OVERLAY subfield, or any subfield of a BASED data structure) is called,
// DS.SUB().FLD(), at each step of the chain.
std::string CodeGen::accessorPath(const std::string& qname) const {
    size_t dot = qname.find('.');
    if (dot == std::string::npos) return qname;
    std::string out = qname.substr(0, dot);
    const DclDS* cur = resolveDsDef(out);
    while (dot != std::string::npos) {
        size_t next = qname.find('.', dot + 1);
        std::string field = qname.substr(dot + 1, next == std::string::npos ? std::string::npos : next - dot - 1);
        out += "." + field;
        const DclDS* inner = nullptr;
        if (cur) {
            auto ov = overlay_subfields_.find(cur->name);
            if (ov != overlay_subfields_.end() && ov->second.count(field)) out += "()";
            for (auto& f : cur->fields)
                if (f.name == field && !f.likeds.empty()) inner = resolveDsDef(f.likeds);
        }
        cur = inner;
        dot = next;
    }
    return out;
}

// RPG indexes from 1, and an index outside the array is an error (status
// 121), not a read or write of whatever lies beyond it. A DIM(*AUTO)
// array grows to the index instead, up to its maximum.
std::string CodeGen::elemRef(const std::string& arr, const std::string& index) const {
    auto a = auto_arrays_.find(arr);
    if (a != auto_arrays_.end()) {
        auto f = vector_fill_.find(arr);
        return "rpg_elem_auto(" + arr + ", " + index + ", " + std::to_string(a->second) +
               (f != vector_fill_.end() ? ", " + f->second : std::string()) + ")";
    }
    return "rpg_elem(" + arr + ", " + index + ")";
}

void CodeGen::visit(MonitorStmt& node) {
    emitIndent();
    out_ << "try {\n";
    indent_++;
    emitStatements(node.try_body);
    indent_--;
    emitIndent();
    out_ << "} catch (const RpgCallerEscape&) { throw; } catch (...) {\n";
    indent_++;
    if (uses_psds_) { emitIndent(); out_ << "rpg_psds_sync(); rpg_psds_fill();\n"; }
    // The first ON-ERROR that lists the error's status handles it. One
    // that lists none, or *ALL, handles everything; *PROGRAM is status
    // 100-999, *FILE 1000-9999. An error no clause lists is not handled
    // here: it goes on up, as if there were no MONITOR (IBM i).
    bool catchAll = false;
    emitIndent();
    out_ << "const int __mon_st = rpg_caught_status();\n";
    for (size_t i = 0; i < node.clauses.size() && !catchAll; i++) {
        auto& c = node.clauses[i];
        std::vector<std::string> tests;
        bool all = c.codes.empty() && c.special.empty();
        for (auto& s : c.special) {
            if (s == "*ALL") all = true;
            else if (s == "*PROGRAM") tests.push_back("(__mon_st >= 100 && __mon_st <= 999)");
            else if (s == "*FILE") tests.push_back("(__mon_st >= 1000 && __mon_st <= 9999)");
        }
        for (auto& e : c.codes) tests.push_back("__mon_st == " + emitExpr(*e));
        emitIndent();
        if (all) {
            out_ << (i == 0 ? "{\n" : "else {\n");
            catchAll = true;
        } else {
            std::string cond;
            for (auto& s : tests) cond += (cond.empty() ? "" : " || ") + s;
            out_ << (i == 0 ? "if (" : "else if (") << cond << ") {\n";
        }
        indent_++;
        emitStatements(c.body);
        indent_--;
        emitIndent();
        out_ << "}\n";
    }
    if (!catchAll) {
        emitIndent();
        out_ << "else throw;\n";
    }
    indent_--;
    emitIndent();
    out_ << "}\n";
}

static std::string sanitizeSRName(const std::string& name) {
    std::string result;
    for (char c : name) {
        result += (c == '*') ? '_' : c;
    }
    return result;
}

void CodeGen::visit(BegSR& node) {
    // The mainline's subroutines are file-scope functions, forward-declared
    // as a group, so EXSR resolves in either direction and two subroutines
    // may call each other — RPG imposes no ordering on them. They were
    // lambdas because they needed [&] to reach main()'s locals; the module
    // globals live at file scope now, so there is nothing left to capture.
    //
    // A subroutine inside a DCL-PROC is a different thing — scoped to that
    // procedure, and needing its locals — so that case keeps the lambda.
    if (sr_at_file_scope_) {
        out_ << "static void sr_" << sanitizeSRName(node.name) << "() {\n";
        int saved_indent = indent_;
        bool saved_void = void_return_;
        // The function returns void, so a RETURN in it cannot end main()
        // directly: it sets rpg_sr_returned and leaves the subroutine, and
        // the EXSR that called it returns from the program (visit(ExSR)).
        indent_ = 1;
        emitGlobalDebugAliases();
        void_return_ = true;
        bool saved_in_sr = in_subroutine_;
        in_subroutine_ = true;
        emitStatements(node.body);
        in_subroutine_ = saved_in_sr;
        void_return_ = saved_void;
        indent_ = saved_indent;
        out_ << "}\n";
        return;
    }
    // Emit as a lambda that can be called by EXSR
    emitIndent();
    out_ << (sr_predeclared_ ? "sr_" : "auto sr_") << sanitizeSRName(node.name) << " = [&]() {\n";
    indent_++;
    bool saved_in_sr = in_subroutine_;
    in_subroutine_ = true;
    emitStatements(node.body);
    in_subroutine_ = saved_in_sr;
    indent_--;
    emitIndent();
    out_ << "};\n";
}

void CodeGen::visit(ExSR& node) {
    emitIndent();
    out_ << "sr_" << sanitizeSRName(node.name) << "(); " << afterSubroutine() << "\n";
}

// What follows a call to a subroutine: if a RETURN ran inside it, return
// from here too -- out of the enclosing subroutine, the procedure (with the
// value RETURN gave), or the program.
std::string CodeGen::afterSubroutine() const {
    if (in_subroutine_) return in_procedure_ ? "if (__sr_ret) return;" : "if (rpg_sr_returned) return;";
    if (in_procedure_) return void_return_ ? "if (__sr_ret) return;" : "if (__sr_ret) return __sr_val;";
    // An *ENTRY PLIST mainline is a void function.
    return void_return_ ? "if (rpg_sr_returned) return;"
                        : "if (rpg_sr_returned) return " + mainEnd() + ";";
}

void CodeGen::visit(GotoStmt& node) {
    emitIndent();
    out_ << "goto rpg_label_" << node.label << ";\n";
}

void CodeGen::visit(TagStmt& node) {
    emitIndent();
    out_ << "rpg_label_" << node.label << ":;\n";
}

// The numeric types MOVE/MOVEL can align digit-by-digit. Float is absent
// deliberately: "MOVE and MOVEL are not allowed for float fields or
// literals" (SC09-2508 p.633), and a float has no declared digit count to
// align against anyway.
static bool isMoveNumeric(RPGType t) {
    return t == RPGType::PACKED || t == RPGType::ZONED ||
           t == RPGType::INT10  || t == RPGType::UNS   ||
           t == RPGType::BINDEC;
}

// The declared digit count of a numeric field. Fixed-format D-specs put
// the digit count in `digits` and leave `length` 0, but a free-format
// DCL-S can land it in either, so fall back the same way %SIZE does.
int CodeGen::declaredDigits(const std::string& name) const {
    auto d = var_digits_.find(name);
    if (d != var_digits_.end() && d->second > 0) return d->second;
    auto l = var_lengths_.find(name);
    if (l != var_lengths_.end() && l->second > 0) return l->second;
    return 0;
}

// The declared format of a date, time or timestamp field: its own
// DATFMT/TIMFMT if it has one, else the program-wide default from CTL-OPT
// or the H-spec, else *ISO. This is what a MOVE/MOVEL with a blank factor
// 1 uses — "If factor 1 is blank, the format of the Date, Time, or
// Timestamp field is used" (SC09-2508 p.405). A timestamp has only one
// format, so it never consults either map.
std::string CodeGen::declaredDtFormat(const std::string& name, RPGType type) const {
    if (type == RPGType::TIMESTAMP) return "*ISO";
    if (type == RPGType::TIME) {
        auto it = var_timfmt_.find(name);
        if (it != var_timfmt_.end() && !it->second.empty()) return it->second;
        return timfmt_.empty() ? "*ISO" : timfmt_;
    }
    auto it = var_datfmt_.find(name);
    if (it != var_datfmt_.end() && !it->second.empty()) return it->second;
    return datfmt_.empty() ? "*ISO" : datfmt_;
}

static bool isMoveDt(RPGType t) {
    return t == RPGType::DATE || t == RPGType::TIME || t == RPGType::TIMESTAMP;
}
// Characters a date/time/timestamp takes in format f: its digits, plus a
// separator between groups unless sep is '\0' (the *MDY0 form) -- the
// compile-time twin of the runtime's rpg_dt_width.
static int moveDtWidth(int kind, const std::string& f, char sep) {
    if (kind == 1 && f == "*USA") return 8;          // hh:mm AM
    int digits, seps;
    if (kind == 2) { digits = 20; seps = 6; }         // yyyy-mm-dd-hh.mm.ss.mmmmmm
    else if (kind == 1) { digits = 6; seps = 2; }     // hh.mm.ss
    else if (f == "*JUL") { digits = 5; seps = 1; }
    else if (f == "*LONGJUL") { digits = 7; seps = 1; }
    else if (f == "*CYMD" || f == "*CMDY" || f == "*CDMY") { digits = 7; seps = 2; }
    else if (f == "*ISO" || f == "*JIS" || f == "*USA" || f == "*EUR") { digits = 8; seps = 2; }
    else { digits = 6; seps = 2; }                    // *MDY, *DMY, *YMD
    return digits + (sep ? seps : 0);
}

static int moveDtKind(RPGType t) {
    return t == RPGType::DATE ? 0 : (t == RPGType::TIME ? 1 : 2);
}
static const char* moveDtTypeName(RPGType t) {
    return t == RPGType::DATE ? "date" : (t == RPGType::TIME ? "time" : "timestamp");
}

// The separators SC09-2508 allows after a format in factor 1, by operand
// kind (0 date, 1 time, 2 timestamp) — Tables 13, 15 and 16. The FIRST
// character of each set is that format's default separator, which is what
// a factor 1 that names no separator of its own means, so the default
// needs no second table. A format absent from a kind is not valid for it
// (*MDY against a time field, say); returning nullptr is what turns a
// mismatched factor 1 into a compile error instead of a runtime surprise.
static const char* moveDtSeps(int kind, const std::string& f) {
    if (kind == 2) return (f == "*ISO") ? "-" : nullptr; // timestamps are *ISO only
    if (kind == 1) {
        if (f == "*HMS") return ":.,&";
        if (f == "*ISO" || f == "*EUR") return ".";
        if (f == "*JIS" || f == "*USA") return ":";
        return nullptr;
    }
    if (f == "*MDY" || f == "*DMY" || f == "*YMD" || f == "*JUL" ||
        f == "*CYMD" || f == "*CMDY" || f == "*CDMY" || f == "*LONGJUL") return "/-.,&";
    if (f == "*ISO" || f == "*JIS") return "-";
    if (f == "*USA") return "/";
    if (f == "*EUR") return ".";
    return nullptr;
}

// Split a factor 1 entry into its format name and the separator the
// character operand carries: a trailing 0 means none at all (*MDY0, "the
// character field does not contain separators"), a trailing separator
// character overrides the default (*MDY/), and a bare format takes the
// default. `sep` comes back 0 for "no separators".
static bool moveDtSplitFmt(const std::string& f1, int kind, const std::string& op,
                           std::string& name, char& sep, std::string& err) {
    name = f1;
    sep = 0;
    if (name == "*JOBRUN") {
        err = op + ": factor 1 *JOBRUN takes its format and separator from the runtime job "
              "attributes (DATFMT/DATSEP/TIMSEP), which this compiler has no equivalent of — "
              "name the format explicitly instead";
        return false;
    }
    bool noSep = false;
    char explicitSep = 0;
    if (name.size() > 1) {
        char last = name.back();
        if (last == '0') { noSep = true; name.pop_back(); }
        else if (!isalnum((unsigned char)last)) { explicitSep = last; name.pop_back(); }
    }
    const char* seps = moveDtSeps(kind, name);
    if (!seps) {
        err = op + ": factor 1 '" + f1 + "' is not a format this compiler accepts for a " +
              (kind == 0 ? "date" : (kind == 1 ? "time" : "timestamp")) + " operand" +
              (kind == 2 ? " (a timestamp is always *ISO)" : "");
        return false;
    }
    if (noSep) {
        // *USA time is "hh:mm AM" — a 12-hour clock with a suffix, not a
        // run of digit groups — so it has no separator-free form to ask for.
        if (kind == 1 && name == "*USA") {
            err = op + ": factor 1 '" + f1 + "' is not valid — time format *USA is a 12-hour "
                  "clock with an AM/PM suffix and has no separator-free form";
            return false;
        }
        sep = 0;
    } else if (explicitSep) {
        if (std::string(seps).find(explicitSep) == std::string::npos) {
            err = op + ": factor 1 '" + f1 + "' uses a separator that " + name +
                  " does not allow (valid separators: " + seps + ")";
            return false;
        }
        sep = explicitSep;
    } else {
        sep = seps[0];
    }
    return true;
}

// A C++ character literal for a separator, with 0 meaning "none".
static std::string moveDtSepLiteral(char sep) {
    return sep ? (std::string("'") + sep + "'") : std::string("'\\0'");
}

// MOVE/MOVEL. The fixed-format transpiler that emits these has no symbol
// table, so this is the first point that can see the operands' declared
// types. Character-to-character is a positional CHARACTER move; anything
// with a numeric operand is a positional DIGIT move against declared
// digit counts, with both operands' decimal positions ignored; and a
// date, time or timestamp operand converts through the factor 1 format
// first and then runs the very same positional move on the text that
// conversion produces — see the rpg_move_num and rpg_move_dt families in
// rpg_runtime.h for the rules and their citations.
void CodeGen::visit(MoveStmt& node) {
    auto tit = var_types_.find(node.target);
    const std::string op = node.left ? "MOVEL" : "MOVE";
    if (tit == var_types_.end()) {
        report_semantic_error(node.line, op + ": result field '" + node.target +
            "' is not a declared standalone field — this compiler's " + op +
            " works on declared character, numeric and date/time fields only");
        return;
    }
    const RPGType tt = tit->second;
    if (tt == RPGType::FLOAT4 || tt == RPGType::FLOAT8) {
        report_semantic_error(node.line, op + ": result field '" + node.target +
            "' is a float field — " + op + " is not allowed for float fields");
        return;
    }

    // --- Classify factor 2 up front: the date/time combination table is
    // decided by BOTH operands' types, so the source has to be resolved
    // before the result field can be judged.
    auto* srcId  = dynamic_cast<Identifier*>(node.source.get());
    auto* srcInt = dynamic_cast<IntLiteral*>(node.source.get());
    bool srcTyped = false;              // factor 2 is a field with a known type
    RPGType st = RPGType::CHAR;         // ...and this is it
    if (srcId) {
        auto sit = var_types_.find(srcId->name);
        if (sit != var_types_.end()) { srcTyped = true; st = sit->second; }
    }
    if (srcTyped && (st == RPGType::FLOAT4 || st == RPGType::FLOAT8)) {
        report_semantic_error(node.line, op + ": factor 2 '" + srcId->name +
            "' is a float field — " + op + " is not allowed for float fields");
        return;
    }
    if (dynamic_cast<FloatLiteral*>(node.source.get())) {
        // A decimal literal is stored here as a double, which has lost the
        // trailing zeros that decide its digit count — and the digit count
        // is the whole basis of the alignment. Refused rather than guessed
        // at: '1.00' and '1.0' move differently and are indistinguishable
        // by the time they reach codegen.
        report_semantic_error(node.line, op +
            ": factor 2 is a decimal literal — its declared digit count, which " + op +
            " aligns against, is not recoverable here; move a declared field instead");
        return;
    }

    const bool tgtDt = isMoveDt(tt);
    const bool srcDt = srcTyped && isMoveDt(st);

    // ---------------------------------------------------------------
    // Date/time/timestamp moves (SC09-2508 "Moving Date-Time Data" p.405)
    // ---------------------------------------------------------------
    if (tgtDt || srcDt) {
        if (tgtDt && srcDt) {
            // "Factor 1 must be blank if both the source and the target of
            // the move are Date, Time or Timestamp fields."
            if (!node.fmt.empty()) {
                report_semantic_error(node.line, op + ": factor 1 must be blank when both "
                    "operands are date/time fields — a format describes the character or "
                    "numeric operand, and there is none here");
                return;
            }
            // The seven allowed same-family pairings. Date and time are
            // disjoint calendars, so the manual allows neither direction
            // between them; only the timestamp bridges the two.
            const bool ok =
                (tt == RPGType::DATE      && (st == RPGType::DATE || st == RPGType::TIMESTAMP)) ||
                (tt == RPGType::TIME      && (st == RPGType::TIME || st == RPGType::TIMESTAMP)) ||
                (tt == RPGType::TIMESTAMP);
            if (!ok) {
                report_semantic_error(node.line, op + ": moving a " + moveDtTypeName(st) +
                    " field to a " + moveDtTypeName(tt) + " field is not one of the "
                    "combinations RPG allows — go through a timestamp, which carries both");
                return;
            }
            emitIndent();
            out_ << "rpg_move_dt(" << node.target << ", " << emitExpr(*node.source);
            // Only a date result can fail: its declared format decides how
            // many year digits it has, and a 2- or 3-digit year cannot
            // represent every date.
            if (tt == RPGType::DATE)
                out_ << ", \"" << declaredDtFormat(node.target, tt) << "\"";
            out_ << ");";
            if (node.line > 0) out_ << " // line " << node.line;
            out_ << "\n";
            return;
        }

        // One operand is date/time, the other character or numeric. Factor
        // 1 describes the character/numeric side; blank means the date/time
        // field's own declared format.
        const RPGType dtType = tgtDt ? tt : st;
        const std::string dtName = tgtDt ? node.target : srcId->name;
        const int kind = moveDtKind(dtType);
        std::string fmtName;
        char sep = 0;
        std::string err;
        const std::string f1 = node.fmt.empty() ? declaredDtFormat(dtName, dtType) : node.fmt;
        if (!moveDtSplitFmt(f1, kind, op, fmtName, sep, err)) {
            report_semantic_error(node.line, err);
            return;
        }

        if (srcDt) {
            // --- Date/time/timestamp -> character or numeric ---
            if (isMoveNumeric(tt)) {
                const int dstDigits = declaredDigits(node.target);
                if (dstDigits <= 0) {
                    report_semantic_error(node.line, op + ": result field '" + node.target +
                        "' has no known declared digit count, which " + op +
                        " needs to align against");
                    return;
                }
                if (kind == 1 && fmtName == "*USA") {
                    report_semantic_error(node.line, op + ": time format *USA is not allowed "
                        "for movement between a time field and a numeric field — its AM/PM "
                        "suffix is not a digit");
                    return;
                }
                // Too small for every digit of the format: IBM rejects the
                // move when it compiles (RNF7512).
                if (dstDigits < moveDtWidth(kind, fmtName, 0)) {
                    report_semantic_error(node.line, op + ": the result field " + node.target +
                        " is too small to contain a complete " + fmtName + " " +
                        moveDtTypeName(st) + ", which has " +
                        std::to_string(moveDtWidth(kind, fmtName, 0)) + " digits (IBM: RNF7512)");
                    return;
                }
                const int dstDec = var_decimals_.count(node.target)
                                   ? var_decimals_.at(node.target) : 0;
                emitIndent();
                out_ << "rpg_move_dt_num(" << node.target << ", " << dstDigits << ", " << dstDec
                     << ", " << emitExpr(*node.source) << ", \"" << fmtName << "\", "
                     << (node.pad ? "true" : "false") << ", "
                     << (node.left ? "true" : "false") << ");";
            } else if (tt == RPGType::CHAR) {
                const int dstLen = var_lengths_.count(node.target)
                                   ? var_lengths_.at(node.target) : 0;
                if (dstLen <= 0) {
                    report_semantic_error(node.line, op + ": result field '" + node.target +
                        "' has no known declared length, which " + op +
                        " needs to align against");
                    return;
                }
                if (dstLen < moveDtWidth(kind, fmtName, sep)) {
                    report_semantic_error(node.line, op + ": the result field " + node.target +
                        " is too small to contain a complete " + fmtName + " " +
                        moveDtTypeName(st) + ", which takes " +
                        std::to_string(moveDtWidth(kind, fmtName, sep)) + " characters "
                        "(IBM: RNF7512)");
                    return;
                }
                emitIndent();
                out_ << "rpg_move_dt_char(" << node.target << ", " << dstLen << ", "
                     << emitExpr(*node.source) << ", \"" << fmtName << "\", "
                     << moveDtSepLiteral(sep) << ", "
                     << (node.pad ? "true" : "false") << ", "
                     << (node.left ? "true" : "false") << ");";
            } else {
                report_semantic_error(node.line, op + ": result field '" + node.target +
                    "' is neither a fixed-length character field nor a numeric one — a " +
                    moveDtTypeName(st) + " can only be moved into those two (or into another "
                    "date/time field)");
                return;
            }
            if (node.line > 0) out_ << " // line " << node.line;
            out_ << "\n";
            return;
        }

        // --- Character or numeric -> date/time/timestamp ---
        // The operand is reduced to text at its DECLARED width, and only
        // as much of it as the format needs is used: "if character or
        // numeric data is longer than required, only the leftmost data
        // (rightmost for the MOVE operation) is used."
        std::string text;
        if (srcTyped && isMoveNumeric(st)) {
            const int sd = declaredDigits(srcId->name);
            if (sd <= 0) {
                report_semantic_error(node.line, op + ": factor 2 '" + srcId->name +
                    "' has no known declared digit count, which " + op +
                    " needs to align against");
                return;
            }
            if (sd < moveDtWidth(kind, fmtName, 0)) {
                report_semantic_error(node.line, op + ": factor 2 " + srcId->name + " is too "
                    "small to contain a complete " + fmtName + " " + moveDtTypeName(tt) +
                    ", which has " + std::to_string(moveDtWidth(kind, fmtName, 0)) +
                    " digits (IBM: RNF7510)");
                return;
            }
            const int sdec = var_decimals_.count(srcId->name)
                             ? var_decimals_.at(srcId->name) : 0;
            text = "rpg_num_digits(" + emitExpr(*node.source) + ", " +
                   std::to_string(sd) + ", " + std::to_string(sdec) + ")";
            sep = 0; // a numeric operand never carries separators
        } else if (srcInt) {
            long long v = srcInt->value;
            text = "std::string(\"" + std::to_string(v < 0 ? -v : v) + "\")";
            sep = 0;
        } else if (srcTyped && st == RPGType::CHAR) {
            const int sl = var_lengths_.count(srcId->name) ? var_lengths_.at(srcId->name) : 0;
            if (sl > 0 && sl < moveDtWidth(kind, fmtName, sep)) {
                report_semantic_error(node.line, op + ": factor 2 " + srcId->name + " is too "
                    "small to contain a complete " + fmtName + " " + moveDtTypeName(tt) +
                    ", which takes " + std::to_string(moveDtWidth(kind, fmtName, sep)) +
                    " characters (IBM: RNF7510)");
                return;
            }
            text = sl > 0 ? ("rpg_fixed_len(" + emitExpr(*node.source) + ", " +
                             std::to_string(sl) + ")")
                          : emitExpr(*node.source);
        } else {
            // A literal, a VARCHAR field or a computed expression: its own
            // current length is its length, exactly as it is for the
            // character move.
            text = emitExpr(*node.source);
        }
        emitIndent();
        out_ << "rpg_move_text_dt(" << node.target << ", " << text << ", \"" << fmtName
             << "\", " << moveDtSepLiteral(sep) << ", " << (node.left ? "true" : "false")
             << ", \"" << declaredDtFormat(node.target, tt) << "\");";
        if (node.line > 0) out_ << " // line " << node.line;
        out_ << "\n";
        return;
    }

    // ---------------------------------------------------------------
    // Character and numeric moves
    // ---------------------------------------------------------------
    if (!node.fmt.empty()) {
        report_semantic_error(node.line, op + ": factor 1 '" + node.fmt +
            "' is a date/time format, but neither operand is a date, time or timestamp "
            "field — factor 1 is blank on a plain character or numeric " + op);
        return;
    }
    const bool targetNumeric = isMoveNumeric(tt);
    if (!targetNumeric && tt != RPGType::CHAR) {
        report_semantic_error(node.line, op + ": result field '" + node.target +
            "' is not a fixed-length character or numeric field — varying-length " + op +
            " targets are not supported; see TODO.md");
        return;
    }
    // Both paths align against a DECLARED width the result field must have:
    // characters for a character result, digits for a numeric one.
    const int dstWidth = targetNumeric ? declaredDigits(node.target)
                                       : (var_lengths_.count(node.target)
                                          ? var_lengths_.at(node.target) : 0);
    if (dstWidth <= 0) {
        report_semantic_error(node.line, op + ": result field '" + node.target +
            "' has no known declared " + (targetNumeric ? "digit count" : "length") +
            ", which " + op + " needs to align against");
        return;
    }
    const int dstDec = (targetNumeric && var_decimals_.count(node.target))
                       ? var_decimals_.at(node.target) : 0;

    // An identifier resolves through the symbol table; a numeric literal
    // carries its own digits; anything else (a BIF, a computed expression)
    // is taken at its word as producing a string, which %CHAR/%TRIM/%SUBST
    // and friends all do.
    bool srcNumeric = false;      // factor 2 moves as digits, not characters
    std::string srcDigitsExpr;    // an RpgDigits expression, when srcNumeric
    std::string srcCharExpr;      // a std::string expression, otherwise

    if (srcId && srcTyped && isMoveNumeric(st)) {
        const int sd = declaredDigits(srcId->name);
        if (sd <= 0) {
            report_semantic_error(node.line, op + ": factor 2 '" + srcId->name +
                "' has no known declared digit count, which " + op + " needs to align "
                "against");
            return;
        }
        const int sdec = var_decimals_.count(srcId->name) ? var_decimals_.at(srcId->name) : 0;
        srcNumeric = true;
        srcDigitsExpr = "rpg_digits_of(" + emitExpr(*node.source) + ", " +
                        std::to_string(sd) + ", " + std::to_string(sdec) + ")";
    } else if (srcId && srcTyped && st == RPGType::CHAR) {
        // A fixed-length factor 2 must be aligned against its DECLARED
        // length, not whatever shorter string a plain assignment left
        // in it. VARCHAR is genuinely its current length, so it is
        // left be.
        auto sln = var_lengths_.find(srcId->name);
        if (sln != var_lengths_.end() && sln->second > 0) {
            srcCharExpr = "rpg_fixed_len(" + emitExpr(*node.source) + ", " +
                          std::to_string(sln->second) + ")";
        }
    } else if (srcInt) {
        // An integer literal's digit count is exactly the digits written,
        // so it can align without a declaration behind it.
        long long v = srcInt->value;
        std::string digits = std::to_string(v < 0 ? -v : v);
        srcNumeric = true;
        srcDigitsExpr = "RpgDigits{\"" + digits + "\", " + (v < 0 ? "true" : "false") + "}";
    }

    emitIndent();
    if (targetNumeric) {
        if (!srcNumeric) {
            if (srcCharExpr.empty()) srcCharExpr = emitExpr(*node.source);
            srcDigitsExpr = "rpg_digits_of_char(" + srcCharExpr + ")";
        }
        out_ << (node.left ? "rpg_movel_num(" : "rpg_move_num(") << node.target << ", "
             << dstWidth << ", " << dstDec << ", " << srcDigitsExpr << ", "
             << (node.pad ? "true" : "false") << ");";
    } else {
        // Numeric factor 2 into a character result moves the digits, with
        // a negative sign in the zone of the rightmost one (rpg_digits_text).
        std::string src = srcNumeric
            ? "rpg_digits_text(" + srcDigitsExpr + ")"
            : (srcCharExpr.empty() ? emitExpr(*node.source) : srcCharExpr);
        out_ << (node.left ? "rpg_movel(" : "rpg_move(") << node.target << ", "
             << src << ", " << dstWidth << ", "
             << (node.pad ? "true" : "false") << ");";
    }
    if (node.line > 0) out_ << " // line " << node.line;
    out_ << "\n";
}

// CALL — a traditional program call has no prototype, so the callee's
// C++ signature is synthesized here from the PARM operands' declared
// types. RPG passes by reference, so every parameter is a T&, matching
// what a DCL-PI in the called member generates for a non-VALUE parameter.
// The declaration is emitted at block scope (legal C++, and it declares
// the name with external linkage) so no hoisting pass is needed.
void CodeGen::visit(CallStmt& node) {
    // The program is found when the CALL runs (rpg_call_program); each PARM
    // field goes to it by reference, in IBM i's format.
    std::string nameExpr;
    if (node.program_is_var) {
        if (!var_types_.count(node.program) && !unqualified_subfields_.count(node.program)) {
            report_semantic_error(node.line, "CALL: " + node.program + " is not a declared field; "
                "Factor 2 is the program's name, quoted, or a field holding it");
            return;
        }
        Identifier id(node.program);
        nameExpr = "std::string(" + subExpr(id) + ")";
    } else {
        nameExpr = "std::string(\"" + cppEscape(node.program) + "\")";
    }
    std::vector<std::pair<std::string, FieldAttrs>> args;
    std::vector<std::string> likeds;
    std::vector<bool> back;
    for (const auto& pname : node.parms) {
        const DclDS* ds = resolveDsDef(pname);
        FieldAttrs a = attrsOfName(pname);
        if (!ds && !a.known) {
            report_semantic_error(node.line, "CALL: PARM '" + pname + "' is not a declared field");
            return;
        }
        Identifier id(pname);
        args.push_back({subExpr(id), a});
        likeds.push_back(ds ? ds->name : std::string());
        back.push_back(true);
    }
    emitIndent();
    out_ << programCall(nameExpr, args, likeds, back) << ";";
    if (node.line > 0) out_ << " // CALL, line " << node.line;
    out_ << "\n";
}

// RESET restores the value a variable started with: its INZ, or else its
// type's default. A data structure starts as its struct's member
// initializers, so assigning {} restores each subfield, in every element of
// a DS array too. A varying-dimension array starts empty. A parameter has
// no starting value of its own -- it is the caller's -- so IBM refuses it.
void CodeGen::visit(ResetStmt& node) {
    const std::string& name = node.var_name;
    if (proc_params_.count(name) || entry_params_.count(name)) {
        report_semantic_error(node.line, "RESET is not allowed for a parameter: '" + name +
            "' holds the caller's value and has no initial value of its own (IBM: RNF7544)");
        return;
    }
    Identifier id(name);
    std::string target = emitExpr(id);
    if (ds_defs_.count(name)) {
        // Back to the state it was declared with: blank storage, then
        // whatever INZ it has.
        const DclDS* ds = ds_defs_[name];
        emitIndent();
        if (ds->dim > 0) out_ << "for (auto& __r : " << target << ") __r = {};\n";
        else out_ << target << " = {};\n";
        bool dft = false, subf = false;
        if (const DclDS* layout = dsInitPlan(*ds, dft, subf))
            emitDsInit(target, ds->like_ds.empty() ? ds->name : ds->like_ds, *layout,
                       dft, subf, ds->dim > 0);
        return;
    }
    if (has_inz_.count(name)) {
        emitIndent();
        out_ << target << " = _init_" << name << ";\n";
        return;
    }
    FieldAttrs a = attrsOf(id);
    if (!a.known) {
        report_semantic_error(node.line, "RESET: '" + name + "' is not a declared variable");
        return;
    }
    std::string def = fieldTypeDefault(a.type, a.length);
    emitIndent();
    if (varying_arrays_.count(name)) out_ << target << ".clear();\n";
    else if (array_vars_.count(name)) out_ << "for (auto& __e : " << target << ") __e = " << def << ";\n";
    else out_ << target << " = " << def << ";\n";
}

// CLEAR sets a variable to its type's default -- blanks, zeros, *OFF --
// whatever its INZ; RESET is the one that restores INZ. A whole array
// clears every element, a data structure every subfield.
void CodeGen::visit(ClearStmt& node) {
    if (node.target) {
        // A subfield or element. A DIM subfield named whole, ds.sub, clears
        // every element; a data structure clears subfield by subfield, and
        // a field takes its type's default.
        Expression& e = *node.target;
        if (auto* ind = dynamic_cast<IndicatorExpr*>(&e)) {
            // CLEAR *IN turns all 99 off; CLEAR *INnn or *IN(i), one.
            uses_indicators_ = true;
            emitIndent();
            if (ind->number == IndicatorExpr::ARRAY && !ind->index)
                out_ << "for (int __i = 1; __i <= 99; ++__i) rpg_indicators[__i] = false;\n";
            else
                out_ << emitExpr(e) << " = false;\n";
            return;
        }
        std::string target = emitExpr(e);
        bool whole = false;
        if (auto* dot = dynamic_cast<const DotExpr*>(&e))
            if (const DclDS* parent = dsOfExpr(*dot->object))
                for (auto& f : parent->fields)
                    if (f.name == dot->field) whole = f.dim > 0;
        if (const DclDS* layout = dsOfExpr(e)) {
            emitClearDs(target, layout->name, *layout, whole, 0);
            return;
        }
        FieldAttrs a;
        if (whole) {
            // One element's declaration, by the subfield's RPG name.
            std::function<std::string(const Expression&)> qname = [&](const Expression& x) -> std::string {
                if (auto* id = dynamic_cast<const Identifier*>(&x)) return id->name;
                if (auto* d = dynamic_cast<const DotExpr*>(&x)) {
                    std::string b = qname(*d->object);
                    return b.empty() ? "" : b + "." + d->field;
                }
                return "";
            };
            std::string q = qname(e);
            ArrayAccess elem(q.empty() ? target : q, std::make_unique<IntLiteral>(1));
            a = attrsOf(elem);
        } else {
            a = attrsOf(e);
        }
        if (!a.known) {
            report_semantic_error(node.line, "CLEAR: '" + target + "' is not a declared variable");
            return;
        }
        std::string def = fieldTypeDefault(a.type, a.length);
        emitIndent();
        if (whole) out_ << "for (auto&& __e : " << target << ") __e = " << def << ";\n";
        else out_ << target << " = " << def << ";\n";
        return;
    }
    // A bare DIM subfield of a data structure without QUALIFIED is that
    // subfield, every element of it.
    if (std::string q = unqualArray(node.var_name); !q.empty()) {
        node.target = std::make_unique<DotExpr>(std::make_unique<Identifier>(q.substr(0, q.find('.'))),
                                                node.var_name);
        node.var_name.clear();
        bool saved = in_bare_subfield_;
        in_bare_subfield_ = true;   // written bare, which is right without QUALIFIED
        visit(node);
        in_bare_subfield_ = saved;
        return;
    }
    const std::string& name = node.var_name;
    Identifier id(name);
    std::string target = emitExpr(id);
    auto dit = ds_defs_.find(name);
    if (dit != ds_defs_.end()) {
        const DclDS* layout = resolveDsDef(name);
        if (layout) emitClearDs(target, name, *layout, dit->second->dim > 0, 0);
        return;
    }
    auto lp = likeds_params_.find(name);
    if (lp != likeds_params_.end()) {
        if (const DclDS* layout = resolveDsDef(lp->second))
            emitClearDs(target, lp->second, *layout, false, 0);
        return;
    }
    FieldAttrs a = attrsOf(id);
    if (!a.known) {
        report_semantic_error(node.line, "CLEAR: '" + name + "' is not a declared variable");
        return;
    }
    std::string def = fieldTypeDefault(a.type, a.length);
    emitIndent();
    if (array_vars_.count(name)) out_ << "for (auto& __e : " << target << ") __e = " << def << ";\n";
    else out_ << target << " = " << def << ";\n";
}

// Clears each subfield of `target`, a DS laid out as `layout` and declared
// as `decl`; `isArray` loops over the elements of a DS array first.
void CodeGen::emitClearDs(const std::string& target, const std::string& decl,
                          const DclDS& layout, bool isArray, int depth) {
    std::string elem = target;
    if (isArray) {
        elem = "__c" + std::to_string(depth);
        emitIndent();
        out_ << "for (auto&& " << elem << " : " << target << ") {\n";
        indent_++;
    }
    // CLEAR of a BASED data structure first blanks all its bytes, those no
    // subfield covers too, then gives each subfield its default in turn, as
    // IBM i does.
    if (!layout.based_ptr.empty()) {
        emitIndent();
        out_ << elem << ".rpg_set_chars(std::string());\n";
    }
    for (const auto& f : layout.fields) {
        if (!layout.based_ptr.empty()) {
            // Every subfield of a BASED data structure is a view, an
            // OVERLAY one too, and each gets its default in turn.
            std::string ft = elem + "." + f.name + "()";
            if (!f.likeds.empty()) {
                if (const DclDS* sub = resolveDsDef(f.likeds))
                    emitClearDs(ft, f.likeds, *sub, f.dim > 0, depth + 1);
                continue;
            }
            emitIndent();
            if (f.dim > 0) out_ << "for (auto&& __e : " << ft << ") __e = " << fieldTypeDefault(f.type, f.length) << ";\n";
            else out_ << ft << " = " << fieldTypeDefault(f.type, f.length) << ";\n";
            continue;
        }
        if (!f.overlay_field.empty()) continue;   // a view onto a subfield cleared here
        std::string ft = elem + "." + f.name;
        if (!f.likeds.empty()) {
            if (const DclDS* sub = resolveDsDef(f.likeds))
                emitClearDs(ft, f.likeds, *sub, f.dim > 0, depth + 1);
            continue;
        }
        RPGType t = f.type;
        int len = f.length;
        if (!f.like_var.empty()) {
            FieldAttrs a = attrsOfName(decl + "." + f.name);
            if (!a.known) a = attrsOfName(f.like_var);  // the field LIKE names
            if (a.known) { t = a.type; len = a.length; }
        }
        std::string def = fieldTypeDefault(t, len);
        emitIndent();
        if (f.dim > 0) out_ << "for (auto& __e : " << ft << ") __e = " << def << ";\n";
        else out_ << ft << " = " << def << ";\n";
    }
    if (isArray) {
        indent_--;
        emitIndent();
        out_ << "}\n";
    }
}

void CodeGen::visit(DumpStmt& node) {
    // As on IBM i, DUMP writes a dump only when the program is compiled
    // with CTL-OPT DEBUG(*YES) (or *DUMP), or when it is DUMP(A); otherwise
    // it does nothing.
    if (!node.always_ && !debug_dump_) return;
    emitIndent();
    out_ << "{\n";
    indent_++;
    emitIndent();
    out_ << "std::cout << \"** DUMP **\\n\";\n";
    for (auto& [vname, vtype] : var_types_) {
        if (array_vars_.count(vname)) continue;
        emitIndent();
        switch (vtype) {
            case RPGType::CHAR:
            case RPGType::VARCHAR:
            case RPGType::UCS2:
                out_ << "std::cout << \"   " << vname << " = '\" << " << vname << " << \"'\\n\";\n";
                break;
            case RPGType::DATE:
                out_ << "std::cout << \"   " << vname << " = '\" << " << vname << ".value << \"'\\n\";\n";
                break;
            case RPGType::TIME:
                out_ << "std::cout << \"   " << vname << " = '\" << " << vname << ".value << \"'\\n\";\n";
                break;
            case RPGType::TIMESTAMP:
                out_ << "std::cout << \"   " << vname << " = '\" << " << vname << ".value << \"'\\n\";\n";
                break;
            case RPGType::IND:
                out_ << "std::cout << \"   " << vname << " = '\" << (" << vname << " ? '1' : '0') << \"'\\n\";\n";
                break;
            case RPGType::PACKED:
            case RPGType::ZONED: {
                int dec = var_decimals_.count(vname) ? var_decimals_.at(vname) : 0;
                out_ << "{ auto __df = std::cout.flags(); auto __dp = std::cout.precision();\n";
                emitIndent();
                out_ << "  std::cout << \"   " << vname << " = \" << std::fixed << std::setprecision(" << dec << ") << " << vname << " << \"\\n\";\n";
                emitIndent();
                out_ << "  std::cout.flags(__df); std::cout.precision(__dp); }\n";
                break;
            }
            case RPGType::POINTER:
            case RPGType::OBJECT:
                out_ << "std::cout << \"   " << vname << " = \" << static_cast<void*>(" << vname << ") << \"\\n\";\n";
                break;
            default:
                out_ << "std::cout << \"   " << vname << " = \" << " << vname << " << \"\\n\";\n";
                break;
        }
    }
    indent_--;
    emitIndent();
    out_ << "}\n";
}

void CodeGen::visit(IndicatorExpr& node) {
    uses_indicators_ = true;
    if (node.number == IndicatorExpr::ARRAY) {
        // *IN(i): indicator i, checked to be one of 01-99 (status 121).
        // *IN on its own is all 99, which only an assignment or CLEAR
        // takes (visit(EvalStmt), visit(ClearStmt)).
        if (!node.index) {
            report_semantic_error(cur_stmt_line_, "*IN as a whole can be assigned (*IN = *OFF) or "
                "cleared (CLEAR *IN); use *IN(i) for one indicator");
            expr_ << "false";
            return;
        }
        expr_ << "rpg_indicators[rpg_ind_index(";
        node.index->accept(*this);
        expr_ << ")]";
        return;
    }
    if (node.number == IndicatorExpr::LR) { expr_ << "rpg_inlr"; return; }
    if (node.number >= IndicatorExpr::H1) {
        expr_ << "rpg_halt_indicators()[" << (node.number - IndicatorExpr::H1 + 1) << "]";
        return;
    }
    expr_ << "rpg_indicators[" << node.number << "]";
}

void CodeGen::visit(Identifier& node) {
    // *USER figurative constant. IBM i allows it only as an initial value,
    // INZ(*USER), which emitInzValue handles; in an expression it is a type
    // mismatch (RNF7416, or RNF7421 as an operand).
    if (node.name == "RPG_USER") {
        report_semantic_error(cur_stmt_line_, "*USER is only valid as an initial value, "
            "INZ(*USER); declare a CHAR(10) field with INZ(*USER) and use that (IBM: RNF7416)");
        uses_psds_ = true;
        expr_ << "rpg_psds_field_str(91)";
        return;
    }

    // Map SQL diagnostic variables
    if (uses_sql_) {
        if (node.name == "SQLCOD" || node.name == "SQLCODE") {
            expr_ << "__sql_env.sqlcode";
            return;
        }
        if (node.name == "SQLSTT" || node.name == "SQLSTATE") {
            expr_ << "__sql_env.sqlstate";
            return;
        }
        // The SQLCA's message fields: SQLERRMC, CHAR(70), and its length.
        if (node.name == "SQLERRMC" || node.name == "SQLERM") {
            expr_ << "__sql_env.sqlerrmc()";
            return;
        }
        if (node.name == "SQLERRML" || node.name == "SQLERL") {
            expr_ << "__sql_env.sqlerml()";
            return;
        }
    }

    // Check if this identifier is an *OMIT parameter (pointer type) — dereference it
    if (!current_proc_name_.empty()) {
        auto pit = nopass_proc_params_.find(current_proc_name_);
        if (pit != nopass_proc_params_.end()) {
            for (auto& p : pit->second) {
                if (p.name == node.name && p.omit) {
                    expr_ << "(*" << node.name << ")";
                    return;
                }
            }
        }
    }
    // A bare subfield name of an unqualified DS, not shadowed by a field of
    // its own: it is DS.field.
    if (!var_types_.count(node.name)) {
        auto uq = unqualified_subfields_.find(node.name);
        if (uq != unqualified_subfields_.end()) {
            // Emitted as DS.field, but written bare — which is the correct
            // form for an unqualified DS — so the qualified-reference check
            // in visit(DotExpr) must not see this synthetic reference.
            DotExpr dot(std::make_unique<Identifier>(uq->second), node.name);
            bool saved = in_bare_subfield_;
            in_bare_subfield_ = true;
            dot.accept(*this);
            in_bare_subfield_ = saved;
            return;
        }
    }
    expr_ << node.name;
}

void CodeGen::visit(IntLiteral& node) {
    expr_ << node.value;
}

void CodeGen::visit(FloatLiteral& node) {
    // Use enough precision to preserve the literal value
    std::ostringstream tmp;
    tmp << std::fixed << std::setprecision(10) << node.value;
    std::string s = tmp.str();
    // Trim trailing zeros but keep at least one decimal
    auto dot = s.find('.');
    if (dot != std::string::npos) {
        auto last = s.find_last_not_of('0');
        if (last == dot) last++; // keep at least one digit after dot
        s = s.substr(0, last + 1);
    }
    expr_ << s;
}

void CodeGen::visit(StringLiteral& node) {
    // std::string(const char*) stops at the first NUL, so a literal that
    // contains one is emitted with its length.
    bool hasNul = node.value.find('\0') != std::string::npos;
    expr_ << "std::string(\"";
    for (unsigned char c : node.value) {
        if (c == '"')       expr_ << "\\\"";
        else if (c == '\\') expr_ << "\\\\";
        else if (c == '\n') expr_ << "\\n";
        else if (c == '\r') expr_ << "\\r";
        else if (c == '\t') expr_ << "\\t";
        else if (c < 0x20 || c >= 0x7f) {
            // Octal, not \xNN: a hex escape is greedy, so \x00 followed by
            // the byte 'A' read as \x00A (0x0A) — any control byte before a
            // hex-digit character was corrupted. An octal escape stops at
            // three digits. High bytes are escaped too rather than written
            // raw into the generated source.
            char esc[5];
            std::snprintf(esc, sizeof esc, "\\%03o", static_cast<unsigned>(c));
            expr_ << esc;
        }
        else                expr_ << static_cast<char>(c);
    }
    expr_ << "\"";
    if (hasNul) expr_ << ", " << node.value.size();
    expr_ << ")";
}

void CodeGen::visit(BinaryExpr& node) {
    if (node.op == BinOp::ADD || node.op == BinOp::EQ || node.op == BinOp::NE ||
        node.op == BinOp::LT || node.op == BinOp::GT || node.op == BinOp::LE || node.op == BinOp::GE) {
        ArgCat l = argCategory(*node.left), r = argCategory(*node.right);
        if (l == ArgCat::DS && (r == ArgCat::Char || r == ArgCat::DS)) dsAsChars(node.left);
        if (r == ArgCat::DS && (l == ArgCat::Char || l == ArgCat::DS)) dsAsChars(node.right);
    }
    if (node.op == BinOp::ADD) {
        ArgCat l = argCategory(*node.left), r = argCategory(*node.right);
        if (l == ArgCat::Ind && r == ArgCat::Char) indAsChars(node.left);
        if (r == ArgCat::Ind && l == ArgCat::Char) indAsChars(node.right);
    }
    if (node.op == BinOp::POWER) {
        expr_ << "std::pow(";
        node.left->accept(*this);
        expr_ << ", ";
        node.right->accept(*this);
        expr_ << ")";
        return;
    }
    if (node.op == BinOp::DIV) {
        // RPG division always produces a decimal result -- SC09-2508 defines
        // the quotient's precision independently of the operands', so 10 / 3
        // is 3.3333..., truncated or half-adjusted only when it lands in the
        // result field. Emitting a bare C++ "/" made two integer operands do
        // integer division, so 10 / 3 silently became 3. Forcing the left
        // operand to double keeps the quotient decimal; %DIV() remains the
        // way to ask for integer division.
        // rpg_div also raises status 102 for a zero divisor, which a bare
        // double division turned into inf.
        expr_ << "rpg_div(";
        node.left->accept(*this);
        expr_ << ", ";
        node.right->accept(*this);
        expr_ << ")";
        return;
    }
    // Relational operators go through the runtime's rpg_eq ... rpg_ge, which
    // compare two character operands as RPG does — the shorter padded with
    // blanks — and expand a figurative-constant operand to the other side's
    // length. A bare C++ == made `IF fld = ' '` false for any blank CHAR(n)
    // with n > 1, and left *BLANKS in a comparison naming an undeclared
    // identifier.
    const char* cmpFn = nullptr;
    switch (node.op) {
        case BinOp::EQ: cmpFn = "rpg_eq"; break;
        case BinOp::NE: cmpFn = "rpg_ne"; break;
        case BinOp::LT: cmpFn = "rpg_lt"; break;
        case BinOp::GT: cmpFn = "rpg_gt"; break;
        case BinOp::LE: cmpFn = "rpg_le"; break;
        case BinOp::GE: cmpFn = "rpg_ge"; break;
        default: break;
    }
    if (cmpFn) {
        expr_ << cmpFn << "(";
        node.left->accept(*this);
        expr_ << ", ";
        node.right->accept(*this);
        expr_ << ")";
        return;
    }
    expr_ << "(";
    node.left->accept(*this);
    switch (node.op) {
        case BinOp::ADD: expr_ << " + "; break;
        case BinOp::SUB: expr_ << " - "; break;
        case BinOp::MUL: expr_ << " * "; break;
        case BinOp::DIV: expr_ << " / "; break;
        case BinOp::EQ:  expr_ << " == "; break;
        case BinOp::NE:  expr_ << " != "; break;
        case BinOp::LT:  expr_ << " < "; break;
        case BinOp::GT:  expr_ << " > "; break;
        case BinOp::LE:  expr_ << " <= "; break;
        case BinOp::GE:  expr_ << " >= "; break;
        case BinOp::AND: expr_ << " && "; break;
        case BinOp::OR:  expr_ << " || "; break;
        case BinOp::POWER: break; // handled above
    }
    node.right->accept(*this);
    expr_ << ")";
}

void CodeGen::visit(NotExpr& node) {
    // NOT takes an indicator: a field of type IND, *INnn, a comparison, a
    // logical expression, or a built-in like %FOUND. IBM i rejects it on a
    // number or a string (RNF7421). NOT binds tighter than the comparisons,
    // so this is what `NOT x = 0` reaches with a numeric x — IBM reads it
    // as (NOT x) = 0, and so does rpgc now.
    bool notIndicator = false;
    Expression* op = node.operand.get();
    if (dynamic_cast<IntLiteral*>(op) || dynamic_cast<FloatLiteral*>(op) ||
        dynamic_cast<StringLiteral*>(op)) {
        notIndicator = true;
    } else if (auto* be = dynamic_cast<BinaryExpr*>(op)) {
        notIndicator = be->op == BinOp::ADD || be->op == BinOp::SUB || be->op == BinOp::MUL ||
                       be->op == BinOp::DIV || be->op == BinOp::POWER;
    } else {
        FieldAttrs fa = attrsOf(*op);
        notIndicator = fa.known && fa.type != RPGType::IND;
    }
    if (notIndicator)
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
            "Operands are not compatible with the type of "
            "operator: NOT applies to an indicator, and binds tighter than a comparison — "
            "write NOT (a = b) to negate a comparison (IBM: RNF7421)");
    expr_ << "!(";
    node.operand->accept(*this);
    expr_ << ")";
}

CodeGen::ArgCat CodeGen::typeCategory(RPGType t) {
    switch (t) {
        case RPGType::CHAR: case RPGType::VARCHAR: return ArgCat::Char;
        case RPGType::INT10: case RPGType::UNS: case RPGType::PACKED: case RPGType::ZONED:
        case RPGType::FLOAT4: case RPGType::FLOAT8: case RPGType::BINDEC: return ArgCat::Numeric;
        case RPGType::DATE: return ArgCat::Date;
        case RPGType::TIME: return ArgCat::Time;
        case RPGType::TIMESTAMP: return ArgCat::Timestamp;
        case RPGType::IND: return ArgCat::Ind;
        case RPGType::POINTER: return ArgCat::Pointer;
        default: return ArgCat::Unknown;
    }
}

// The type family of an argument, as far as codegen can tell.
// A data structure used as a character value -- displayed, concatenated,
// compared with or assigned to character data, or given to a string
// built-in -- is the character image of its subfields (rpg_chars()).
void CodeGen::dsAsChars(std::unique_ptr<Expression>& e) {
    if (!e || argCategory(*e) != ArgCat::DS) return;
    if (auto* id = dynamic_cast<Identifier*>(e.get()); id && array_vars_.count(id->name)) return;
    std::vector<std::unique_ptr<Expression>> args;
    args.push_back(std::move(e));
    e = std::make_unique<BIFCall>("__DSCHARS", std::move(args));
}

// %SUBST's operands, checked as IBM i checks them when it compiles: the
// first must be a character field (or, in an expression, a character
// value), and a start or length written as a number must fit the field's
// declared length -- %SUBST(s : 9 : 5) of a CHAR(10) is RNF0365. A value
// known only at run time is checked then (status 100). Returns false when
// the %SUBST is not valid.
bool CodeGen::checkSubstOperands(BIFCall& bif, bool target, int line) {
    if (bif.args.size() < 2 || bif.args.size() > 3) {
        report_semantic_error(line, "%SUBST takes a string, a start and an optional length");
        return false;
    }
    Expression* fld = bif.args[0].get();
    FieldAttrs fa = attrsOf(*fld);
    bool lvalue = dynamic_cast<Identifier*>(fld) || dynamic_cast<DotExpr*>(fld) ||
                  dynamic_cast<ArrayAccess*>(fld) ||
                  (dynamic_cast<FuncCall*>(fld) && array_vars_.count(static_cast<FuncCall*>(fld)->name));
    bool isChar = !fa.known || fa.type == RPGType::CHAR || fa.type == RPGType::VARCHAR;
    if ((target && !lvalue) || !isChar) {
        std::string what = dynamic_cast<Identifier*>(fld) ? static_cast<Identifier*>(fld)->name + " " : "";
        report_semantic_error(line, "The first parameter " + what + "for %SUBST is not valid: it "
            "must be a character " + std::string(target ? "field" : "value") + " (IBM: RNF0361)");
        return false;
    }
    if (!fa.known || fa.length <= 0) return true;
    auto* st = dynamic_cast<IntLiteral*>(bif.args[1].get());
    auto* ln = bif.args.size() == 3 ? dynamic_cast<IntLiteral*>(bif.args[2].get()) : nullptr;
    if (st && (st->value < 1 || st->value > fa.length)) {
        report_semantic_error(line, "The second parameter " + std::to_string(st->value) +
            " for %SUBST is outside the " + std::to_string(fa.length) +
            " characters of the field (IBM: RNF0364)");
        return false;
    }
    if (ln && !nolenchk_ && (ln->value < 0 || (st ? st->value : 1) - 1 + ln->value > fa.length)) {
        report_semantic_error(line, "The third parameter " + std::to_string(ln->value) +
            " for %SUBST is too big: it runs past the " + std::to_string(fa.length) +
            " characters of the field (IBM: RNF0365)");
        return false;
    }
    return true;
}

// An indicator met by a character value is its character, '1' or '0'.
void CodeGen::indAsChars(std::unique_ptr<Expression>& e) {
    if (!e || argCategory(*e) != ArgCat::Ind) return;
    if (auto* id = dynamic_cast<Identifier*>(e.get()); id && array_vars_.count(id->name)) return;
    std::vector<std::unique_ptr<Expression>> args;
    args.push_back(std::move(e));
    e = std::make_unique<BIFCall>("__INDCHARS", std::move(args));
}

CodeGen::ArgCat CodeGen::argCategory(const Expression& e) const {
    if (auto* il = dynamic_cast<const IntLiteral*>(&e)) return il->indicator ? ArgCat::Ind : ArgCat::Numeric;
    if (dynamic_cast<const FloatLiteral*>(&e)) return ArgCat::Numeric;
    if (dynamic_cast<const StringLiteral*>(&e)) return ArgCat::Char;
    if (dynamic_cast<const IndicatorExpr*>(&e) || dynamic_cast<const NotExpr*>(&e) ||
        dynamic_cast<const InExpr*>(&e)) return ArgCat::Ind;
    if (auto* b = dynamic_cast<const BinaryExpr*>(&e)) {
        switch (b->op) {
            case BinOp::ADD: {
                ArgCat l = argCategory(*b->left), r = argCategory(*b->right);
                if (l == ArgCat::Char || r == ArgCat::Char) return ArgCat::Char;
                if (l == ArgCat::DS && r == ArgCat::DS) return ArgCat::Char;
                if (l == ArgCat::Numeric && r == ArgCat::Numeric) return ArgCat::Numeric;
                return ArgCat::Unknown;   // date + duration, or unknown operands
            }
            case BinOp::SUB: {
                ArgCat l = argCategory(*b->left), r = argCategory(*b->right);
                if (l == ArgCat::Numeric && r == ArgCat::Numeric) return ArgCat::Numeric;
                return ArgCat::Unknown;
            }
            case BinOp::MUL: case BinOp::DIV: case BinOp::POWER: return ArgCat::Numeric;
            default: return ArgCat::Ind;   // comparisons, AND, OR
        }
    }
    if (auto* bif = dynamic_cast<const BIFCall*>(&e)) {
        static const std::set<std::string> chr = {"CHAR", "TRIM", "TRIML", "TRIMR", "SUBST", "UPPER",
            "LOWER", "XLATE", "SCANRPL", "REPLACE", "EDITC", "EDITW", "STR", "EDITFLT", "__DSCHARS", "__INDCHARS",
            "REPEAT", "PROGNAME", "TOHEX", "FROMHEX"};
        static const std::set<std::string> num = {"INT", "INTH", "DEC", "DECH", "FLOAT", "UNS", "UNSH",
            "LEN", "SCAN", "SCANR", "CHECK", "CHECKR", "ELEM", "ABS", "DIV", "REM", "SIZE", "DIFF",
            "SUBDT", "FKEY", "FIND", "COUNTMATCHES", "LOOKUP", "LOOKUPLT", "LOOKUPLE", "LOOKUPGT", "LOOKUPGE", "STATUS", "PARMS",
            "SQRT"};
        if (chr.count(bif->name)) return ArgCat::Char;
        if (num.count(bif->name)) return ArgCat::Numeric;
        if (bif->name.rfind("TLOOKUP", 0) == 0) return ArgCat::Ind;
        // %MAX and %MIN return their operands' type
        if ((bif->name == "MAX" || bif->name == "MIN") && !bif->args.empty())
            return argCategory(*bif->args[0]);
        // ds(*).subfield: its subfield's type
        if (bif->name == "__DSCOL" && bif->args.size() == 2) {
            auto* ds = static_cast<const Identifier*>(bif->args[0].get());
            auto* f = static_cast<const StringLiteral*>(bif->args[1].get());
            auto c = const_cats_.find(ds->name + "." + f->value);
            if (c != const_cats_.end()) return c->second;
            return ArgCat::Unknown;
        }
        // %IF returns its values' type
        if (bif->name == "IF" && bif->args.size() == 3) {
            ArgCat a = argCategory(*bif->args[1]);
            return a != ArgCat::Unknown ? a : argCategory(*bif->args[2]);
        }
        if (bif->name == "DATE") return ArgCat::Date;
        if (bif->name == "TIME") return ArgCat::Time;
        if (bif->name == "TIMESTAMP") return ArgCat::Timestamp;
        if (bif->name == "FOUND" || bif->name == "EOF" || bif->name == "EQUAL" ||
            bif->name == "ERROR" || bif->name == "OPEN" || bif->name == "PASSED" ||
            bif->name == "OMITTED" || bif->name == "NULLIND" || bif->name == "MATCHES" ||
            bif->name == "COMPCORR") return ArgCat::Ind;
        if (bif->name == "ADDR" || bif->name == "ALLOC" || bif->name == "REALLOC" ||
            bif->name == "PADDR") return ArgCat::Pointer;
        return ArgCat::Unknown;
    }
    if (auto* id = dynamic_cast<const Identifier*>(&e)) {
        if (id->name == "nullptr") return ArgCat::Omit;   // *OMIT and *NULL
        if (id->name == "RPG_BLANKS") return ArgCat::Char;
        if (id->name == "RPG_ZEROS" || id->name == "RPG_HIVAL" || id->name == "RPG_LOVAL")
            return ArgCat::Unknown;   // fit any type
        if (ds_defs_.count(id->name)) return ArgCat::DS;
        auto c = const_cats_.find(id->name);
        if (c != const_cats_.end()) return c->second;
    }
    if (auto* dot = dynamic_cast<const DotExpr*>(&e)) {
        if (auto* obj = dynamic_cast<const Identifier*>(dot->object.get())) {
            auto c = const_cats_.find(obj->name + "." + dot->field);
            if (c != const_cats_.end()) return c->second;
        }
    }
    if (auto* fc = dynamic_cast<const FuncCall*>(&e)) {
        if (!array_vars_.count(fc->name)) {
            auto sig = proc_sigs_.find(fc->name);
            if (sig == proc_sigs_.end()) return ArgCat::Unknown;
            return sig->second.has_return ? typeCategory(sig->second.return_type) : ArgCat::Unknown;
        }
    }
    if (dsOfExpr(e)) return ArgCat::DS;
    FieldAttrs a = attrsOf(e);
    return a.known ? typeCategory(a.type) : ArgCat::Unknown;
}

// Whether a call's arguments fit one OVERLOAD candidate, by IBM i's rules:
// the argument count is within the candidate's (OPTIONS(*NOPASS) makes the
// trailing parameters optional); a VALUE or CONST parameter takes any
// argument of its type family (a number for any numeric type, a string for
// CHAR or VARCHAR); a parameter passed by reference takes only a variable of
// exactly its type.
CodeGen::Fit CodeGen::candidateFit(const ProcInterface& sig,
                                   const std::vector<std::unique_ptr<Expression>>& args) const {
    size_t required = 0;
    while (required < sig.params.size() && !sig.params[required].nopass) required++;
    if (args.size() < required || args.size() > sig.params.size()) return Fit::No;
    Fit fit = Fit::Yes;
    for (size_t i = 0; i < args.size(); i++) {
        const ParamDecl& p = sig.params[i];
        const Expression& a = *args[i];
        ArgCat ac = argCategory(a);
        if (ac == ArgCat::Omit) {
            if (!p.omit && p.type != RPGType::POINTER) return Fit::No;
            continue;
        }
        ArgCat pc = p.likeds.empty() ? typeCategory(p.type) : ArgCat::DS;
        if (ac == ArgCat::Unknown || pc == ArgCat::Unknown) { fit = Fit::Maybe; continue; }
        if (ac != pc) return Fit::No;
        if (!p.by_value && !p.is_const && pc != ArgCat::DS) {
            // By reference: a variable of exactly the parameter's type.
            FieldAttrs fa = attrsOf(a);
            if (!fa.known) return Fit::No;   // an expression or literal
            if (fa.type != p.type) return Fit::No;
        }
    }
    return fit;
}

// rpgc -shared: the exported C function a caller finds (see
// rpg_call_runtime.h). It takes the program's parameters as pointers to
// their bytes in IBM i's format, runs the program with them, writes the
// changed values back, and returns 0, or -1 if the program ended in error.
void CodeGen::emitProgramExport(const Program& node) {
    struct Parm { std::string target; FieldAttrs a; std::string likeds; };
    std::vector<Parm> parms;
    std::string call = "rpg_program_main()";
    std::string locals;
    if (!node.entry_params.empty()) {
        // *ENTRY PLIST: the mainline takes the fields by reference.
        call = "rpg_program_entry(";
        for (size_t i = 0; i < node.entry_params.size(); i++) {
            const std::string& n = node.entry_params[i].name;
            FieldAttrs a{};
            a.known = true;
            a.type = var_types_.count(n) ? var_types_[n] : RPGType::CHAR;
            a.length = var_lengths_[n]; a.digits = var_digits_[n]; a.decimals = var_decimals_[n];
            std::string local = "__a" + std::to_string(i);
            locals += "        " + typeToString(a.type, a.length, a.digits) + " " + local + "{};\n";
            parms.push_back({local, a, ""});
            call += (i ? ", " : "") + local;
        }
        call += ")";
    } else {
        // DCL-PI *N: the parameters are program fields.
        for (const auto& p : node.main_pi) {
            FieldAttrs a{};
            a.known = true; a.type = p.type; a.length = p.length;
            a.digits = p.digits; a.decimals = p.decimals;
            parms.push_back({p.name, a, p.likeds});
        }
    }
    out_ << "\nRPG_PROGRAM_EXPORT int " << shared_program_ << "(";
    for (size_t i = 0; i < parms.size(); i++) out_ << (i ? ", " : "") << "void* __p" << i;
    out_ << ") {\n    try {\n" << locals;
    for (size_t i = 0; i < parms.size(); i++)
        out_ << "        if (__p" << i << ") "
             << abiStore(parms[i].target, "static_cast<const char*>(__p" + std::to_string(i) + ")",
                         parms[i].a, parms[i].likeds) << "\n";
    out_ << "        int __rc = 0;\n";
    if (node.entry_params.empty()) out_ << "        __rc = " << call << ";\n";
    else out_ << "        " << call << ";\n";
    for (size_t i = 0; i < parms.size(); i++)
        out_ << "        rpg_abi_put(__p" << i << ", "
             << abiEncode(parms[i].target, parms[i].a, parms[i].likeds) << ");\n";
    out_ << "        std::cout.flush();\n"
         << "        if (rpg_called_program_failed()) return -2;  // a halt indicator on: 231\n"
         << "        return __rc != 0 ? -1 : 0;\n"
         << "    } catch (...) {\n"
         << "        std::cout.flush();\n"
         << "        rpg_called_program_failed();\n"
         << "        return -1;\n"
         << "    }\n}\n";
}

// --- Program calls ---------------------------------------------------------
// A program is called through rpg_call_program (rpg_call_runtime.h), which
// finds it at run time and passes each parameter as a pointer to its bytes
// in IBM i's format, so the called program can be RPG, C or COBOL.

static int abiIntBytes(RPGType t, int digits, int length) {
    int d = digits > 0 ? digits : length;
    if (t == RPGType::BINDEC) return d <= 4 ? 2 : d <= 9 ? 4 : 8;
    return d == 0 ? 4 : d <= 3 ? 1 : d <= 5 ? 2 : d <= 10 ? 4 : 8;
}

// The parameter's bytes, from the C++ value v.
std::string CodeGen::abiEncode(const std::string& v, const FieldAttrs& a, const std::string& likeds) const {
    if (!likeds.empty()) return "(" + v + ").rpg_chars()";
    int digits = a.digits > 0 ? a.digits : a.length;
    auto n = [](int x) { return std::to_string(x); };
    switch (a.type) {
        case RPGType::CHAR:    return "rpg_abi_char(" + v + ", " + n(a.length) + ")";
        case RPGType::UCS2:    return "rpg_abi_char(" + v + ", " + n(a.length * 2) + ")";
        case RPGType::VARCHAR: return "rpg_abi_varchar(" + v + ", " + n(a.length) + ")";
        case RPGType::ZONED:
            return "rpg_abi_zoned(static_cast<double>(" + v + "), " + n(digits) + ", " + n(a.decimals) + ")";
        case RPGType::PACKED:
            return "rpg_abi_packed(static_cast<double>(" + v + "), " + n(digits) + ", " + n(a.decimals) + ")";
        case RPGType::INT10: case RPGType::UNS: case RPGType::BINDEC:
            return "rpg_abi_int(static_cast<long long>(" + v + "), " + n(abiIntBytes(a.type, a.digits, a.length)) + ")";
        case RPGType::FLOAT4:  return "rpg_abi_float(static_cast<double>(" + v + "), 4)";
        case RPGType::FLOAT8:  return "rpg_abi_float(static_cast<double>(" + v + "), 8)";
        case RPGType::IND:     return "rpg_abi_ind(" + v + ")";
        case RPGType::DATE:    return "rpg_abi_char(rpg_to_char(" + v + "), 10)";
        case RPGType::TIME:    return "rpg_abi_char(rpg_to_char(" + v + "), 8)";
        case RPGType::TIMESTAMP: return "rpg_abi_char(rpg_to_char(" + v + "), 26)";
        case RPGType::POINTER: case RPGType::OBJECT: return "rpg_abi_ptr(" + v + ")";
    }
    return "std::string()";
}

// A statement setting target from the parameter bytes at ptr (a const char*).
std::string CodeGen::abiStore(const std::string& target, const std::string& ptr, const FieldAttrs& a,
                              const std::string& likeds) const {
    if (!likeds.empty())
        return target + ".rpg_set_chars(std::string(" + ptr + ", " + target + ".rpg_chars().size()));";
    int digits = a.digits > 0 ? a.digits : a.length;
    auto n = [](int x) { return std::to_string(x); };
    std::string cast = "static_cast<std::decay_t<decltype(" + target + ")>>";
    switch (a.type) {
        case RPGType::CHAR:    return target + " = rpg_abi_get_char(" + ptr + ", " + n(a.length) + ");";
        case RPGType::UCS2:    return target + " = rpg_abi_get_char(" + ptr + ", " + n(a.length * 2) + ");";
        case RPGType::VARCHAR: return target + " = rpg_abi_get_varchar(" + ptr + ", " + n(a.length) + ");";
        case RPGType::ZONED:
            return target + " = rpg_abi_get_zoned(" + ptr + ", " + n(digits) + ", " + n(a.decimals) + ");";
        case RPGType::PACKED:
            return target + " = rpg_abi_get_packed(" + ptr + ", " + n(digits) + ", " + n(a.decimals) + ");";
        case RPGType::INT10: case RPGType::BINDEC:
            return target + " = " + cast + "(rpg_abi_get_int(" + ptr + ", " + n(abiIntBytes(a.type, a.digits, a.length)) + "));";
        case RPGType::UNS:
            return target + " = " + cast + "(rpg_abi_get_uns(" + ptr + ", " + n(abiIntBytes(a.type, a.digits, a.length)) + "));";
        case RPGType::FLOAT4:  return target + " = " + cast + "(rpg_abi_get_float(" + ptr + ", 4));";
        case RPGType::FLOAT8:  return target + " = " + cast + "(rpg_abi_get_float(" + ptr + ", 8));";
        case RPGType::IND:     return target + " = rpg_abi_get_ind(" + ptr + ");";
        case RPGType::DATE:
            return target + " = RpgDate(rpg_abi_get_char(" + ptr + ", 10));";
        case RPGType::TIMESTAMP:
            return target + " = RpgTimestamp(rpg_abi_get_char(" + ptr + ", 26));";
        case RPGType::TIME:   // *ISO is hh.mm.ss; a time is held as hh:mm:ss
            return "{ std::string __t = rpg_abi_get_char(" + ptr + ", 8); for (auto& __c : __t) "
                   "if (__c == '.') __c = ':'; " + target + " = RpgTime(__t); }";
        case RPGType::POINTER: case RPGType::OBJECT:
            return target + " = rpg_abi_get_ptr(" + ptr + ");";
    }
    return "";
}

// A call of the program nameExpr names, as an expression: each argument
// into its bytes, the call, and the changed values back into the
// arguments passed by reference.
std::string CodeGen::programCall(const std::string& nameExpr,
                                 const std::vector<std::pair<std::string, FieldAttrs>>& args,
                                 const std::vector<std::string>& likeds,
                                 const std::vector<bool>& writeBack) {
    uses_pgm_calls_ = true;
    std::string s = "[&]() { std::vector<std::string> __pa;";
    for (size_t i = 0; i < args.size(); i++)
        s += " __pa.push_back(" + abiEncode(args[i].first, args[i].second, likeds[i]) + ");";
    s += " rpg_call_program(" + nameExpr + ", __pa);";
    for (size_t i = 0; i < args.size(); i++)
        if (writeBack[i])
            s += " " + abiStore(args[i].first, "__pa[" + std::to_string(i) + "].data()",
                                args[i].second, likeds[i]);
    return s + " }()";
}

// A call's arguments against the prototype, as IBM i checks them when it
// compiles the call: an argument of another type family (a string for a
// number), or -- for a parameter passed by reference, which the procedure
// can change -- anything but a variable of exactly the parameter's type,
// is RNF7535. Only what can be told for certain here is reported.
void CodeGen::checkCallArgs(const std::string& proc, const ProcInterface& sig,
                            const std::vector<std::unique_ptr<Expression>>& args, int line) {
    auto catName = [](ArgCat c) -> std::string {
        switch (c) {
            case ArgCat::Numeric: return "numeric";
            case ArgCat::Char: return "character";
            case ArgCat::Date: return "date";
            case ArgCat::Time: return "time";
            case ArgCat::Timestamp: return "timestamp";
            case ArgCat::Ind: return "indicator";
            case ArgCat::Pointer: return "pointer";
            case ArgCat::DS: return "data structure";
            default: return "unknown";
        }
    };
    for (size_t i = 0; i < args.size() && i < sig.params.size(); i++) {
        const ParamDecl& p = sig.params[i];
        const Expression& a = *args[i];
        ArgCat ac = argCategory(a);
        ArgCat pc = p.likeds.empty() ? typeCategory(p.type) : ArgCat::DS;
        if (ac == ArgCat::Omit || ac == ArgCat::Unknown || pc == ArgCat::Unknown) continue;
        // A data structure is also character data; whether one fits a
        // character parameter isn't decided here.
        if (ac == ArgCat::DS && pc == ArgCat::Char) continue;
        std::string which = "parameter " + std::to_string(i + 1) +
                            (p.name.empty() ? std::string() : " (" + p.name + ")") + " of " + proc;
        if (ac != pc) {
            report_semantic_error(line, "The " + catName(ac) + " argument passed as " + which +
                " does not match the prototype, which declares it " + catName(pc) +
                " (IBM: RNF7535)");
            continue;
        }
        if (p.by_value || p.is_const || pc == ArgCat::DS || p.varsize) continue;
        bool notVariable = dynamic_cast<const IntLiteral*>(&a) || dynamic_cast<const FloatLiteral*>(&a) ||
                           dynamic_cast<const StringLiteral*>(&a) || dynamic_cast<const BinaryExpr*>(&a) ||
                           dynamic_cast<const BIFCall*>(&a);
        if (notVariable) {
            report_semantic_error(line, "The argument for " + which + " is not a variable, but the "
                "parameter is passed by reference, so the procedure could change it; pass a "
                "variable, or declare the parameter CONST or VALUE (IBM: RNF7535)");
            continue;
        }
        FieldAttrs fa = attrsOf(a);
        if (!fa.known || pc != ArgCat::Numeric) continue;
        int ad = fa.digits > 0 ? fa.digits : fa.length, pd = p.digits > 0 ? p.digits : p.length;
        bool intLike = fa.type == RPGType::INT10 || fa.type == RPGType::UNS;
        bool sameType = fa.type == p.type && (ad == 0 || pd == 0 || ad == pd) &&
                        (intLike || fa.decimals == p.decimals);
        if (!sameType)
            report_semantic_error(line, "The variable passed as " + which + " is not of the "
                "parameter's type and size; a parameter passed by reference takes only a "
                "variable declared exactly like it, unless it is CONST or VALUE (IBM: RNF7535)");
    }
}

std::string CodeGen::resolveOverload(const FuncCall& call) {
    const auto& cands = overloads_[call.name];
    std::vector<std::string> fits, maybes;
    for (const auto& c : cands) {
        auto sig = proc_sigs_.find(c);
        if (sig == proc_sigs_.end()) continue;
        Fit f = candidateFit(sig->second, call.args);
        if (f == Fit::Yes) fits.push_back(c);
        else if (f == Fit::Maybe) maybes.push_back(c);
    }
    int line = call.line > 0 ? call.line : cur_stmt_line_;
    if (fits.size() == 1 && maybes.empty()) return fits[0];
    if (fits.size() > 1) {
        report_semantic_error(line, "Prototypes " + fits[0] + " and " + fits[1] +
            " both match the call of " + call.name + "; overloaded candidates must differ so "
            "that only one fits, e.g. in type family (number, character, date) or number of "
            "parameters (IBM: RNF3246)");
        return fits[0];
    }
    if (fits.empty() && maybes.empty()) {
        report_semantic_error(line, "No prototype in the OVERLOAD keyword of " + call.name +
            " matches the call (IBM: RNF3245)");
        return call.name;
    }
    // An argument's type is unknown here: let C++ choose among the wrappers.
    return call.name;
}

// name => value arguments (an OpenRPG extension): each goes to the place of
// the parameter it names, as if the call had been written by position. A
// parameter left out takes *OMIT if it allows that, and *NOPASS ones after
// the last given are not passed; any other left out is an error, as is a
// name the procedure has no parameter of, or one given twice.
bool CodeGen::placeNamedArgs(FuncCall& call) {
    if (call.arg_names.empty()) return true;
    int line = call.line > 0 ? call.line : cur_stmt_line_;
    std::vector<std::string> names = std::move(call.arg_names);
    call.arg_names.clear();
    const ProcInterface* sig = nullptr;
    auto pit = proc_sigs_.find(call.name);
    if (overloads_.count(call.name)) {
        report_semantic_error(line, "Procedure " + call.name + " is overloaded; call it with its "
            "arguments by position, so that they say which procedure is meant");
        return false;
    }
    if (pit != proc_sigs_.end()) sig = &pit->second;
    else if (auto pg = pgm_protos_.find(call.name); pg != pgm_protos_.end()) sig = &pg->second->interface;
    if (!sig) return true;   // reported as not defined, by visit(FuncCall)
    const auto& params = sig->params;
    std::vector<std::unique_ptr<Expression>> placed(params.size());
    int last = -1;
    for (size_t i = 0; i < call.args.size(); i++) {
        size_t slot = i;
        if (!names[i].empty()) {
            slot = params.size();
            for (size_t k = 0; k < params.size(); k++)
                if (params[k].name == names[i]) { slot = k; break; }
            if (slot == params.size()) {
                report_semantic_error(line, "Procedure " + call.name + " has no parameter named " +
                    names[i]);
                return false;
            }
        }
        if (slot >= params.size()) {
            report_semantic_error(line, "Procedure " + call.name + " takes " +
                std::to_string(params.size()) + " parameters; this call gives more");
            return false;
        }
        if (placed[slot]) {
            report_semantic_error(line, "Parameter " + params[slot].name + " of " + call.name +
                " is given twice");
            return false;
        }
        placed[slot] = std::move(call.args[i]);
        last = std::max(last, static_cast<int>(slot));
    }
    std::vector<std::unique_ptr<Expression>> out;
    for (int k = 0; k <= last; k++) {
        if (!placed[k]) {
            if (!params[k].omit) {
                report_semantic_error(line, "Parameter " + params[k].name + " of " + call.name +
                    " has no value: before a parameter that is given, it can be left out only "
                    "with OPTIONS(*OMIT)");
                return false;
            }
            placed[k] = std::make_unique<Identifier>("nullptr");   // *OMIT
        }
        out.push_back(std::move(placed[k]));
    }
    // After the last one given: a *NOPASS parameter, and so every one after
    // it, is not passed; one before that must be, as *OMIT if it allows it.
    for (size_t k = last + 1; k < params.size() && !params[k].nopass; k++) {
        if (!params[k].omit) {
            report_semantic_error(line, "Parameter " + params[k].name + " of " + call.name +
                " has no value: it can be left out only with OPTIONS(*OMIT) or OPTIONS(*NOPASS)");
            return false;
        }
        out.push_back(std::make_unique<Identifier>("nullptr"));   // *OMIT
    }
    call.args = std::move(out);
    return true;
}

void CodeGen::visit(FuncCall& node) {
    // A call whose arguments could not be placed has already been
    // reported, and some of its arguments were moved out on the way: there
    // is nothing left to emit it from. Compilation stops after codegen.
    if (!placeNamedArgs(node)) {
        expr_ << "0";
        return;
    }
    // Check if this is actually an array access
    if (array_vars_.count(node.name) && node.args.size() == 1) {
        expr_ << elemRef(node.name, subExpr(*node.args[0]));
        return;
    }
    if (node.args.size() == 1 && !proc_sigs_.count(node.name)) {
        std::string q = unqualArray(node.name);
        if (!q.empty()) { expr_ << elemRef(accessorPath(q), subExpr(*node.args[0])); return; }
    }
    // An overloaded name calls the one candidate the arguments fit.
    const std::string target = overloads_.count(node.name) ? resolveOverload(node) : node.name;
    if (nested_proc_names_.count(node.name) && !proc_sigs_.count(node.name))
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "Procedure " + node.name +
            " is inside another procedure, and can be called only from inside that one");
    else if (!overloads_.count(node.name) && !proc_sigs_.count(target) &&
             !pgm_protos_.count(node.name) && !extproc_map_.count(target) &&
             !ds_defs_.count(node.name) && !var_types_.count(node.name))
        // Neither a procedure (DCL-PROC or DCL-PR) nor an array: the C++
        // compiler used to be the one to say so.
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "The name " + node.name +
            " is not defined: no procedure or prototype of that name, and no array (IBM: RNF7030)");
    if (!overloads_.count(node.name)) {
        auto sig = proc_sigs_.find(target);
        if (sig != proc_sigs_.end())
            checkCallArgs(target, sig->second, node.args, node.line > 0 ? node.line : cur_stmt_line_);
        // DEPRECATED: the call still compiles, with a warning.
        if (sig != proc_sigs_.end() && sig->second.deprecated)
            report_semantic_warning(node.line > 0 ? node.line : cur_stmt_line_, "Procedure " +
                target + " is deprecated" + (sig->second.deprecated_msg.empty() ? std::string() :
                ": " + sig->second.deprecated_msg));
    }
    // A program (EXTPGM): called through the loader, its parameters in
    // IBM i's formats. EXTPGM(var) names it at run time.
    auto pgm = pgm_protos_.find(node.name);
    if (pgm != pgm_protos_.end()) {
        const DclPR& pr = *pgm->second;
        std::string nameExpr = pr.extpgm_var ? "std::string(" + pr.extpgm + ")"
                                             : "std::string(\"" + cppEscape(pr.extpgm) + "\")";
        std::vector<std::pair<std::string, FieldAttrs>> args;
        std::vector<std::string> likeds;
        std::vector<bool> back;
        for (size_t i = 0; i < node.args.size() && i < pr.interface.params.size(); i++) {
            const ParamDecl& p = pr.interface.params[i];
            FieldAttrs a;
            a.known = true; a.type = p.type; a.length = p.length;
            a.digits = p.digits; a.decimals = p.decimals;
            args.push_back({subExpr(*node.args[i]), a});
            likeds.push_back(p.likeds);
            // An argument passed by reference gets the program's changes;
            // a CONST or VALUE one, or an expression, does not.
            bool lvalue = dynamic_cast<Identifier*>(node.args[i].get()) ||
                          dynamic_cast<DotExpr*>(node.args[i].get()) ||
                          dynamic_cast<ArrayAccess*>(node.args[i].get()) ||
                          (dynamic_cast<FuncCall*>(node.args[i].get()) &&
                           array_vars_.count(static_cast<FuncCall*>(node.args[i].get())->name));
            back.push_back(!p.is_const && !p.by_value && lvalue);
        }
        expr_ << programCall(nameExpr, args, likeds, back);
        return;
    }
    // Resolve EXTPROC/EXTPGM name mapping
    std::string callName = target;
    auto eit = extproc_map_.find(target);
    if (eit != extproc_map_.end()) callName = eit->second;
    expr_ << callName << "(";
    const ProcInterface* csig = nullptr;
    if (auto cs = proc_sigs_.find(target); cs != proc_sigs_.end()) csig = &cs->second;
    for (size_t i = 0; i < node.args.size(); i++) {
        if (i > 0) expr_ << ", ";
        // An OPTIONS(*OMIT) parameter is a pointer, null for *OMIT. A field
        // passed for it goes by its address; a literal or calculation, for a
        // CONST or VALUE one, by a temporary's, which lasts for the call.
        const ParamDecl* p = csig && i < csig->params.size() ? &csig->params[i] : nullptr;
        if (p && p->omit && argCategory(*node.args[i]) != ArgCat::Omit) {
            Expression* a = node.args[i].get();
            bool lvalue = dynamic_cast<Identifier*>(a) || dynamic_cast<DotExpr*>(a) ||
                          dynamic_cast<ArrayAccess*>(a) ||
                          (dynamic_cast<FuncCall*>(a) && array_vars_.count(static_cast<FuncCall*>(a)->name));
            std::string base = p->likeds.empty() ? typeToString(p->type, p->length, p->digits)
                                                 : p->likeds + "_t";
            FieldAttrs aa = attrsOf(*a);
            bool sameType = aa.known && aa.type == p->type && p->likeds.empty();
            if (lvalue && (sameType || !p->likeds.empty())) {
                expr_ << "&(";
                a->accept(*this);
                expr_ << ")";
            } else if (p->is_const || p->by_value) {
                expr_ << "rpg_omit_tmp<" << base << ">(" << base << "(";
                a->accept(*this);
                expr_ << "))";
            } else {
                report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
                    "Parameter " + p->name + " of " + target + " is passed by reference, so its "
                    "argument must be a field of its type, or *OMIT (IBM: RNF7535)");
                a->accept(*this);
            }
            continue;
        }
        node.args[i]->accept(*this);
    }
    // If this function has NOPASS params, fill defaults for skipped params and append parm count
    if (nopass_procs_.count(target)) {
        auto it = nopass_proc_params_.find(target);
        if (it != nopass_proc_params_.end()) {
            // No leading comma when no argument was written: a call with
            // every parameter omitted, M(), came out as M(, 0, 0).
            for (size_t i = node.args.size(); i < it->second.size(); i++) {
                if (i > 0) expr_ << ", ";
                expr_ << paramTypeDefault(it->second[i]);
            }
        }
        if (!node.args.empty() || (it != nopass_proc_params_.end() && !it->second.empty()))
            expr_ << ", ";
        expr_ << node.args.size();
    }
    expr_ << ")";
}

void CodeGen::visit(BIFCall& node) {
    checkLookupArray(node);
    static const std::set<std::string> strBifs = {"TRIM", "TRIML", "TRIMR", "SUBST", "UPPER",
        "LOWER", "XLATE", "SCANRPL", "REPLACE", "SCAN", "SCANR", "CHECK", "CHECKR", "LEN"};
    if (strBifs.count(node.name))
        for (auto& a : node.args) dsAsChars(a);
    if (node.name == "__DSCOL") {
        // ds(*).subfield: the subfield's value in each element, in order.
        auto* ds = static_cast<Identifier*>(node.args[0].get());
        auto* f = static_cast<StringLiteral*>(node.args[1].get());
        if (!ds_defs_.count(ds->name) || !array_vars_.count(ds->name))
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, ds->name +
                "(*)." + f->value + ": " + ds->name + " is not a data structure array, so it "
                "takes no index (IBM: RNF0528)");
        expr_ << "rpg_ds_column(" << ds->name << ", [](const auto& __e) { return __e."
              << f->value << "; })";
        return;
    }
    if (node.name == "__INDCHARS" || node.name == "__CHARSIND") {
        expr_ << (node.name == "__INDCHARS" ? "rpg_ind_chars(" : "rpg_chars_ind(");
        node.args[0]->accept(*this);
        expr_ << ")";
        return;
    }
    if (node.name == "__DSCHARS") {
        expr_ << "(";
        node.args[0]->accept(*this);
        expr_ << ").rpg_chars()";
        return;
    }
    // The first operand of a numeric conversion, which can be character
    // (%DEC('42':9:0), %INT(%GETENV(...))): converted by IBM's rules.
    auto numArg = [&](bool is_float = false) {
        if (!node.args.empty() && argCategory(*node.args[0]) == ArgCat::Char) {
            expr_ << "rpg_char_num(";
            node.args[0]->accept(*this);
            expr_ << (is_float ? ", true)" : ")");
        } else {
            node.args[0]->accept(*this);
        }
    };
    if (node.name == "CHAR") {
        // Check if arg is a date/time variable and DATFMT/TIMFMT is set
        FieldAttrs aa = attrsOf(*node.args[0]);
        // %CHAR(number : *ZEROSUPPRESS | *NOZEROSUPPRESS), an OpenRPG
        // extension. *ZEROSUPPRESS is plain %CHAR; *NOZEROSUPPRESS keeps
        // the leading zeros of the field's declared digits.
        auto* zs = node.args.size() == 2 ? dynamic_cast<Identifier*>(node.args[1].get()) : nullptr;
        if (zs && zs->name == "*NOZEROSUPPRESS") {
            int digits = 0, decs = 0;
            if (aa.known && (aa.type == RPGType::PACKED || aa.type == RPGType::ZONED ||
                             aa.type == RPGType::BINDEC)) {
                digits = aa.digits; decs = aa.decimals;
            } else if (aa.known && (aa.type == RPGType::INT10 || aa.type == RPGType::UNS)) {
                digits = aa.digits;
            }
            if (digits <= 0) {
                report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
                    "%CHAR(... : *NOZEROSUPPRESS) needs a numeric field declared with its digits "
                    "(PACKED, ZONED, INT or UNS); it shows every one of them");
                expr_ << "std::string()";
                return;
            }
            expr_ << "rpg_char_nozero(static_cast<long double>(";
            node.args[0]->accept(*this);
            expr_ << "), " << digits << ", " << decs << ")";
            return;
        }
        if (zs && zs->name == "*ZEROSUPPRESS") node.args.pop_back();
        bool is_date_var = aa.known && aa.type == RPGType::DATE;
        bool is_time_var = aa.known && aa.type == RPGType::TIME;
        if (is_date_var && !datfmt_.empty()) {
            expr_ << "rpg_to_char(";
            node.args[0]->accept(*this);
            expr_ << ", RPG_DATFMT)";
        } else if (is_time_var && !timfmt_.empty()) {
            expr_ << "rpg_to_char(";
            node.args[0]->accept(*this);
            expr_ << ", RPG_TIMFMT)";
        } else {
            // For PACKED/ZONED variables, emit the scale so formatting matches
            // the RPG declaration (e.g. PACKED(9:2) → "91000.00", not "91000.000000")
            bool is_packed = aa.known &&
                (aa.type == RPGType::PACKED || aa.type == RPGType::ZONED);
            int dec_places = is_packed ? aa.decimals : 0;
            // An expression has the scale IBM gives its result: 12.50 +
            // 100 of two PACKED(10:2)s is "112.50", not "112.500000".
            bool decimal = false;
            if (!aa.known && decimalScale(*node.args[0], dec_places, decimal) && decimal)
                is_packed = true;
            if (aa.known && (aa.type == RPGType::FLOAT4 || aa.type == RPGType::FLOAT8)) {
                expr_ << "rpg_float_text(";
                node.args[0]->accept(*this);
                expr_ << ", " << (aa.type == RPGType::FLOAT4 ? "true" : "false") << ")";
            } else if (is_packed) {
                expr_ << "rpg_to_char_packed(";
                node.args[0]->accept(*this);
                expr_ << ", " << dec_places << ")";
            } else {
                expr_ << "rpg_to_char(";
                node.args[0]->accept(*this);
                expr_ << ")";
            }
        }
    } else if (node.name == "TRIM") {
        expr_ << "rpg_trim(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "TRIML") {
        expr_ << "rpg_triml(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "TRIMR") {
        expr_ << "rpg_trimr(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "LEN") {
        expr_ << "static_cast<int>(";
        node.args[0]->accept(*this);
        expr_ << ".size())";
    } else if (node.name == "SUBST") {
        // %SUBST(string : start {: length}), range-checked (rpg_subst), or
        // with OPTION(*NOLENCHK) a length past the end giving the rest.
        checkSubstOperands(node, false, node.line > 0 ? node.line : cur_stmt_line_);
        expr_ << (nolenchk_ ? "rpg_subst_nolenchk(" : "rpg_subst(");
        node.args[0]->accept(*this);
        for (size_t i = 1; i < node.args.size() && i < 3; i++) {
            expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "SCAN") {
        // %SCAN(search : source {: start {: length}})
        expr_ << "rpg_scan(";
        for (size_t i = 0; i < node.args.size() && i < 4; i++) {
            if (i) expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "SCANRPL") {
        // %SCANRPL(scan : replacement : source {: start {: length}}
        //          {: *FIRST | *LAST}) -- the last an OpenRPG extension.
        int which = 0;
        size_t n = node.args.size();
        if (n > 3) {
            if (auto* id = dynamic_cast<Identifier*>(node.args[n - 1].get());
                id && (id->name == "*FIRST" || id->name == "*LAST")) {
                which = id->name == "*FIRST" ? 1 : 2;
                n--;
            }
        }
        if (n < 3 || n > 5) {
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "%SCANRPL takes a "
                "scan string, a replacement, a source, and an optional start and length");
            expr_ << "std::string()";
            return;
        }
        expr_ << "rpg_scanrpl(";
        for (size_t i = 0; i < n; i++) {
            if (i) expr_ << ", ";
            node.args[i]->accept(*this);
        }
        if (which) {
            if (n < 4) expr_ << ", 1";
            if (n < 5) expr_ << ", RPG_SCANRPL_TO_END";
            expr_ << ", " << which;
        }
        expr_ << ")";
    } else if (node.name == "XLATE") {
        // %XLATE(from : to : string)
        expr_ << "rpg_xlate(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ", ";
        node.args[2]->accept(*this);
        expr_ << ")";
    } else if (node.name == "DEC") {
        // %DEC(expr) → convert to double
        expr_ << "static_cast<double>(";
        numArg();
        expr_ << ")";
    } else if (node.name == "INT") {
        // %INT(expr) → convert to int
        expr_ << "static_cast<int>(";
        numArg();
        expr_ << ")";
    } else if (node.name == "ELEM") {
        // %ELEM(array) → size; %ELEM(array:*ALLOC) → capacity
        bool is_alloc = node.args.size() >= 2 &&
            [&]{ auto* id = dynamic_cast<rpg::Identifier*>(node.args[1].get());
                 return id && id->name == "__ALLOC"; }();
        expr_ << "static_cast<int>(";
        node.args[0]->accept(*this);
        expr_ << (is_alloc ? ".capacity())" : ".size())");
    } else if (node.name == "MAX") {
        if (node.args.size() == 2) {
            expr_ << "std::max(";
            node.args[0]->accept(*this);
            expr_ << ", ";
            node.args[1]->accept(*this);
            expr_ << ")";
        } else {
            expr_ << "std::max({";
            for (size_t i = 0; i < node.args.size(); i++) {
                if (i > 0) expr_ << ", ";
                node.args[i]->accept(*this);
            }
            expr_ << "})";
        }
    } else if (node.name == "MIN") {
        if (node.args.size() == 2) {
            expr_ << "std::min(";
            node.args[0]->accept(*this);
            expr_ << ", ";
            node.args[1]->accept(*this);
            expr_ << ")";
        } else {
            expr_ << "std::min({";
            for (size_t i = 0; i < node.args.size(); i++) {
                if (i > 0) expr_ << ", ";
                node.args[i]->accept(*this);
            }
            expr_ << "})";
        }
    } else if (node.name == "STATUS") {
        expr_ << "rpg_status()";
    } else if (node.name == "ERROR") {
        expr_ << "rpg_error()";
    } else if (node.name == "PARMS") {
        if (has_nopass_params_) {
            expr_ << "_rpg_parms";
        } else {
            expr_ << current_proc_parm_count_;
        }
    } else if (node.name == "SIZE") {
        // Return RPG-declared size, not C++ sizeof (which varies by platform/stdlib).
        // CHAR(N)/VARCHAR(N) → N bytes; PACKED(N:D) → ceil((N+1)/2); others → sizeof.
        bool emitted = false;
        FieldAttrs sa = attrsOf(*node.args[0]);
        if (sa.known) {
            if (sa.type == RPGType::CHAR || sa.type == RPGType::VARCHAR ||
                sa.type == RPGType::UCS2) {
                expr_ << sa.length;
                emitted = true;
            } else if (sa.type == RPGType::PACKED || sa.type == RPGType::ZONED) {
                int digits = sa.digits > 0 ? sa.digits : sa.length;
                expr_ << ((digits + 1) / 2);
                emitted = true;
            }
        }
        if (!emitted) {
            if (const DclDS* ds = dsOfExpr(*node.args[0])) {
                // A BASED data structure's length is known here, and reading
                // it must not need the pointer; a TEMPLATE has no instance,
                // so a temporary of its type is measured.
                auto bl = based_ds_len_.find(ds->name);
                auto* id = dynamic_cast<Identifier*>(node.args[0].get());
                if (bl != based_ds_len_.end()) {
                    expr_ << bl->second;
                } else if (id && ds->is_template && id->name == ds->name) {
                    expr_ << "rpg_ds_size(" << ds->name << "_t{})";
                } else {
                    expr_ << "rpg_ds_size(";
                    node.args[0]->accept(*this);
                    expr_ << ")";
                }
                emitted = true;
            }
        }
        if (!emitted) {
            expr_ << "static_cast<int>(sizeof(";
            node.args[0]->accept(*this);
            expr_ << "))";
        }
    } else if (node.name == "ADDR" && !node.args.empty() &&
               dynamic_cast<IndicatorExpr*>(node.args[0].get()) &&
               static_cast<IndicatorExpr*>(node.args[0].get())->number == IndicatorExpr::ARRAY &&
               !static_cast<IndicatorExpr*>(node.args[0].get())->index) {
        // %ADDR(*IN): the 99 indicator bytes, *IN01 first.
        uses_indicators_ = true;
        expr_ << "static_cast<void*>(&rpg_indicators[1])";
    } else if (node.name == "ADDR") {
        expr_ << "static_cast<void*>(&";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "ABS") {
        expr_ << "std::abs(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if ((node.name == "DIV" || node.name == "REM") && node.args.size() >= 2 &&
               [&] {
                   if (auto* il = dynamic_cast<IntLiteral*>(node.args[1].get())) return il->value == 0;
                   if (auto* fl = dynamic_cast<FloatLiteral*>(node.args[1].get())) return fl->value == 0.0;
                   return false;
               }()) {
        // A divisor that is the constant 0 is a compile-time error on IBM i
        // (RNF0552), not a runtime status 102 — that is for a divisor whose
        // value is only known when the program runs.
        report_semantic_error(cur_stmt_line_, "The second parameter 0 for %" + node.name +
            " is not valid; %" + node.name + " cannot divide by zero (IBM: RNF0552)");
        expr_ << "0";
    } else if (node.name == "DIV") {
        // Integer quotient; a zero divisor raises status 102 rather than
        // crashing the process with SIGFPE.
        expr_ << "rpg_int_div(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "REM") {
        expr_ << "rpg_int_rem(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "DATE") {
        if (node.args.empty()) {
            expr_ << "rpg_current_date()";
        } else {
            // %DATE(value {: format}): a character or numeric value in a
            // format, or another date/time type
            expr_ << "rpg_make_date(";
            node.args[0]->accept(*this);
            if (node.args.size() > 1) expr_ << ", " << formatArg(*node.args[1]);
            else if (isTextOrNumber(*node.args[0]))
                expr_ << ", std::string(\"*ISO\")";
            expr_ << ")";
        }
    } else if (node.name == "TIME") {
        if (node.args.empty()) {
            expr_ << "rpg_current_time()";
        } else {
            // %TIME(value {: format}): a character or numeric value in a
            // format, or another date/time type
            expr_ << "rpg_make_time(";
            node.args[0]->accept(*this);
            if (node.args.size() > 1) expr_ << ", " << formatArg(*node.args[1]);
            else if (isTextOrNumber(*node.args[0]))
                expr_ << ", std::string(\"*ISO\")";
            expr_ << ")";
        }
    } else if (node.name == "TIMESTAMP") {
        if (node.args.empty()) {
            expr_ << "rpg_current_timestamp()";
        } else {
            // %TIMESTAMP(value {: format}): a character or numeric value in a
            // format, or another date/time type
            expr_ << "rpg_make_timestamp(";
            node.args[0]->accept(*this);
            if (node.args.size() > 1) expr_ << ", " << formatArg(*node.args[1]);
            else if (isTextOrNumber(*node.args[0]))
                expr_ << ", std::string(\"*ISO\")";
            expr_ << ")";
        }
    } else if (node.name == "DIFF") {
        // args: date1, date2, unit_string
        auto unit = dynamic_cast<StringLiteral*>(node.args[2].get());
        std::string func = "rpg_diff_days";
        if (unit && unit->value == "MONTHS") func = "rpg_diff_months";
        else if (unit && unit->value == "YEARS") func = "rpg_diff_years";
        else if (unit && unit->value == "HOURS") func = "rpg_diff_hours";
        else if (unit && unit->value == "MINUTES") func = "rpg_diff_minutes";
        else if (unit && unit->value == "SECONDS") func = "rpg_diff_seconds";
        expr_ << func << "(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "DAYS") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'D'}";
    } else if (node.name == "MONTHS") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'M'}";
    } else if (node.name == "YEARS") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'Y'}";
    } else if (node.name == "LOWER") {
        expr_ << "rpg_lower(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "UPPER") {
        expr_ << "rpg_upper(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "SUBDT") {
        // %SUBDT(date : unit) — extract part
        auto unit = dynamic_cast<StringLiteral*>(node.args[1].get());
        std::string func = "rpg_subdt_days";
        if (unit && unit->value == "YEARS") func = "rpg_subdt_years";
        else if (unit && unit->value == "MONTHS") func = "rpg_subdt_months";
        else if (unit && unit->value == "HOURS") func = "rpg_subdt_hours";
        else if (unit && unit->value == "MINUTES") func = "rpg_subdt_minutes";
        else if (unit && unit->value == "SECONDS") func = "rpg_subdt_seconds";
        expr_ << func << "(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "FLOAT") {
        expr_ << "static_cast<double>(";
        numArg(true);
        expr_ << ")";
    } else if (node.name == "SQRT") {
        expr_ << "std::sqrt(static_cast<double>(";
        node.args[0]->accept(*this);
        expr_ << "))";
    } else if (node.name == "CHECK") {
        // %CHECK(comparator : base {: start})
        expr_ << "rpg_check(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "CHECKR") {
        // %CHECKR(comparator : base {: start})
        expr_ << "rpg_checkr(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "REPLACE") {
        // %REPLACE(replacement : source {: start {: length}}); the runtime
        // supplies IBM's defaults for what is left out.
        expr_ << "rpg_replace(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        if (node.args.size() > 3) {
            expr_ << ", ";
            node.args[3]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "EDITC") {
        // %EDITC(number : editcode). The edit codes carry no scale of
        // their own, so the operand's declared decimal positions decide
        // how many the result shows. An operand that is a computed
        // expression rather than a declared field has no declaration to
        // consult; two is kept for that case, which is what money --
        // overwhelmingly what %EDITC is handed -- wants.
        // The result is the field's full edited width, so the declared
        // digit count goes along too (0, no padding, for an expression).
        // The edit code is fixed when the program is compiled: a literal
        // or a named constant, never a variable (IBM: RNF0355).
        auto* codeId = dynamic_cast<const Identifier*>(node.args[1].get());
        if (!dynamic_cast<const StringLiteral*>(node.args[1].get()) &&
            !(codeId && const_cats_.count(codeId->name)))
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
                "The second parameter of %EDITC must be a character literal or named "
                "constant: the edit code is fixed when the program is compiled (IBM: RNF0355)");
        FieldAttrs ea = attrsOf(*node.args[0]);
        int dec = ea.known ? ea.decimals : -1;
        bool decimal = false;
        if (dec < 0 && !decimalScale(*node.args[0], dec, decimal)) dec = 2;
        expr_ << "rpg_editc(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ", " << editDigits(ea) << ", " << dec << ")";
    } else if (node.name == "EDITW") {
        // %EDITW(number : editword), at the operand's own scale
        FieldAttrs ea = attrsOf(*node.args[0]);
        int dec = ea.known ? ea.decimals : -1;
        bool decimal = false;
        if (dec < 0 && !decimalScale(*node.args[0], dec, decimal)) dec = 2;
        expr_ << "rpg_editw(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ", " << dec << ")";
    } else if (node.name == "LOOKUP" && node.args.size() >= 2 &&
               dynamic_cast<BIFCall*>(node.args[0].get()) &&
               static_cast<BIFCall*>(node.args[0].get())->name == "KDS") {
        // %LOOKUP(%KDS(key {: n}) : ds(*) {: start {: count}}), an OpenRPG
        // extension: the first element whose subfields equal the key data
        // structure's subfields of the same name -- its first n, with n.
        int line = node.line > 0 ? node.line : cur_stmt_line_;
        auto* kds = static_cast<BIFCall*>(node.args[0].get());
        auto* all = dynamic_cast<BIFCall*>(node.args[1].get());
        auto* key = kds->args.empty() ? nullptr : dynamic_cast<Identifier*>(kds->args[0].get());
        const DclDS* kd = key ? resolveDsDef(key->name) : nullptr;
        std::string arr = all && all->name == "__DSALL" ? static_cast<Identifier*>(all->args[0].get())->name : "";
        const DclDS* ad = arr.empty() ? nullptr : resolveDsDef(arr);
        if (!kd || !ad || !array_vars_.count(arr) || kds->args.size() > 2) {
            report_semantic_error(line, "%LOOKUP(%KDS(key {: n}) : ds(*)) searches a data structure "
                "array, ds(*), for the element matching a key data structure");
            expr_ << "0";
            return;
        }
        long long n = -1;
        if (kds->args.size() == 2) {
            auto* il = dynamic_cast<IntLiteral*>(kds->args[1].get());
            if (!il || il->value < 1) {
                report_semantic_error(line, "The second operand of %KDS is how many key subfields "
                    "to use, written as a whole number of at least 1");
                expr_ << "0";
                return;
            }
            n = il->value;
        }
        std::vector<std::string> tests;
        for (const auto& kf : kd->fields) {
            if (!kf.overlay_field.empty()) continue;
            if (n > 0 && static_cast<long long>(tests.size()) == n) break;
            bool found = false;
            for (const auto& af : ad->fields)
                if (af.name == kf.name) { found = true; break; }
            if (!found) {
                report_semantic_error(line, "%LOOKUP: key subfield " + kf.name + " of " + key->name +
                    " is not a subfield of " + arr);
                expr_ << "0";
                return;
            }
            tests.push_back("rpg_eq(__e." + kf.name + ", " + key->name + "." + kf.name + ")");
        }
        if (n > 0 && static_cast<long long>(tests.size()) < n)
            report_semantic_error(line, "%KDS(" + key->name + " : " + std::to_string(n) + "): " +
                key->name + " has only " + std::to_string(tests.size()) + " subfields");
        expr_ << "rpg_lookup_if(" << arr << ", [&](const auto& __e) { return ";
        for (size_t i = 0; i < tests.size(); i++) expr_ << (i ? " && " : "") << tests[i];
        if (tests.empty()) expr_ << "false";
        expr_ << "; }";
        for (size_t i = 2; i < node.args.size() && i < 4; i++) {
            expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "TOHEX" || node.name == "FROMHEX") {
        // %TOHEX (or %HEX) and %FROMHEX, OpenRPG extensions: what the C
        // functions cvthc and cvtch do -- each byte as two hex digits, and
        // back. The bytes are the host's, so %TOHEX('AB') is '4142' here,
        // where IBM i's EBCDIC gives 'C1C2'.
        int line = node.line > 0 ? node.line : cur_stmt_line_;
        if (node.args.size() != 1) {
            report_semantic_error(line, "%" + node.name + " takes one operand");
            expr_ << "std::string()";
            return;
        }
        ArgCat c = argCategory(*node.args[0]);
        if (c != ArgCat::Char && c != ArgCat::DS && c != ArgCat::Unknown)
            report_semantic_error(line, "The operand of %" + node.name + " must be character; "
                "for a number, convert it with %CHAR or %EDITC first");
        dsAsChars(node.args[0]);
        expr_ << (node.name == "TOHEX" ? "rpg_tohex(std::string(" : "rpg_fromhex(std::string(");
        node.args[0]->accept(*this);
        expr_ << "))";
    } else if (node.name == "PROGNAME") {
        // %PROGNAME, an OpenRPG extension: the running program's name, as
        // the PSDS has it (positions 334-343) -- the executable's name,
        // upper-cased, at most 10 characters.
        expr_ << "rpg_psds().program_name";
    } else if (node.name == "REPEAT") {
        // %REPEAT(string : count), an OpenRPG extension: the string count
        // times over, as SQL's REPEAT. A figurative constant has no length
        // of its own to repeat, so it is not taken, as the request asked.
        int line = node.line > 0 ? node.line : cur_stmt_line_;
        if (node.args.size() != 2) {
            report_semantic_error(line, "%REPEAT takes a string and how many times to repeat it");
            expr_ << "std::string()";
            return;
        }
        if (auto* id = dynamic_cast<Identifier*>(node.args[0].get());
            id && (id->name == "RPG_BLANKS" || id->name == "RPG_ZEROS" || id->name == "RPG_HIVAL" ||
                   id->name == "RPG_LOVAL")) {
            report_semantic_error(line, "%REPEAT repeats a string; a figurative constant such as "
                "*BLANKS has no length of its own -- write the character, as in %REPEAT(' ' : n)");
            expr_ << "std::string()";
            return;
        }
        if (argCategory(*node.args[0]) != ArgCat::Char && argCategory(*node.args[0]) != ArgCat::Unknown)
            report_semantic_error(line, "The first operand of %REPEAT must be character");
        dsAsChars(node.args[0]);
        expr_ << "rpg_repeat(std::string(";
        node.args[0]->accept(*this);
        expr_ << "), static_cast<long long>(";
        node.args[1]->accept(*this);
        expr_ << "))";
    } else if (node.name == "KDS" || node.name == "__DSALL") {
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, node.name == "KDS"
            ? "%KDS is supported as the search argument of %LOOKUP(%KDS(key) : ds(*))"
            : "ds(*) is supported as the array of %LOOKUP(%KDS(key) : ds(*)); for one subfield "
              "of every element, write ds(*).subfield");
        expr_ << "0";
    } else if ((node.name == "LOOKUP" || node.name == "LOOKUPLT" || node.name == "LOOKUPLE" ||
                node.name == "LOOKUPGT" || node.name == "LOOKUPGE") && node.args.size() >= 3 &&
               dynamic_cast<BIFCall*>(node.args.back().get()) &&
               static_cast<BIFCall*>(node.args.back().get())->name == "PADDR") {
        // %LOOKUPxx(arg : array {: start {: count}} : %PADDR(proc)), an
        // OpenRPG extension: searched in the order the procedure gives.
        auto* pa = static_cast<BIFCall*>(node.args.back().get());
        std::string proc;
        if (auto* sl = dynamic_cast<StringLiteral*>(pa->args[0].get())) proc = sl->value;
        else if (auto* id = dynamic_cast<Identifier*>(pa->args[0].get())) proc = id->name;
        for (auto& ch : proc) ch = (char)toupper((unsigned char)ch);
        if (!proc_sigs_.count(proc))
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "%" + node.name +
                ": " + proc + " is not a procedure");
        char mode = node.name == "LOOKUP" ? 'E' : node.name == "LOOKUPLT" ? 'L' :
                    node.name == "LOOKUPLE" ? 'l' : node.name == "LOOKUPGT" ? 'G' : 'g';
        expr_ << "rpg_lookup_cmp(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ", '" << mode << "', ";
        if (node.args.size() >= 4) node.args[2]->accept(*this); else expr_ << "1";
        expr_ << ", ";
        if (node.args.size() >= 5) node.args[3]->accept(*this); else expr_ << "-1";
        expr_ << ", [&](auto __a, auto __b) { return static_cast<int>(" << proc << "(__a, __b)); })";
    } else if ((node.name == "LOOKUP" || node.name == "LOOKUPLT" || node.name == "LOOKUPLE" ||
                node.name == "LOOKUPGT" || node.name == "LOOKUPGE") && node.args.size() >= 2 &&
               dynamic_cast<IndicatorExpr*>(node.args[1].get()) &&
               static_cast<IndicatorExpr*>(node.args[1].get())->number == IndicatorExpr::ARRAY &&
               !static_cast<IndicatorExpr*>(node.args[1].get())->index) {
        // %LOOKUPxx(arg : *IN {: start {: count}}): searched over *IN01-*IN99.
        uses_indicators_ = true;
        char mode = node.name == "LOOKUP" ? 'E' : node.name == "LOOKUPLT" ? 'L' :
                    node.name == "LOOKUPLE" ? 'l' : node.name == "LOOKUPGT" ? 'G' : 'g';
        expr_ << "rpg_lookup_in(";
        node.args[0]->accept(*this);
        expr_ << ", &rpg_indicators[1], 99, '" << mode << "', ";
        if (node.args.size() >= 3) node.args[2]->accept(*this); else expr_ << "1";
        expr_ << ", ";
        if (node.args.size() >= 4) node.args[3]->accept(*this); else expr_ << "-1";
        expr_ << ")";
    } else if (node.name == "LOOKUP" || node.name == "LOOKUPLT" || node.name == "LOOKUPLE" ||
               node.name == "LOOKUPGT" || node.name == "LOOKUPGE") {
        // %LOOKUPxx(arg : array {: start {: count}}) → 1-based index, 0 if not found
        std::string fn = node.name == "LOOKUP" ? "rpg_lookup" : "rpg_lookup_" +
            std::string(1, (char)tolower(node.name[6])) + (char)tolower(node.name[7]);
        expr_ << fn << "(";
        for (size_t i = 0; i < node.args.size() && i < 4; i++) {
            if (i > 0) expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "ALLOC") {
        expr_ << "std::malloc(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "REALLOC") {
        expr_ << "std::realloc(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "XFOOT") {
        expr_ << "rpg_xfoot(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "UNS") {
        expr_ << "static_cast<unsigned int>(";
        numArg();
        expr_ << ")";
    } else if (node.name == "INTH") {
        expr_ << "static_cast<int>(std::round(static_cast<double>(";
        numArg();
        expr_ << ")))";
    } else if (node.name == "DECH") {
        // %DECH(expr:digits:decimals) — round to decimals then cast
        expr_ << "rpg_dech(";
        numArg();
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        } else {
            expr_ << ", 0";
        }
        expr_ << ")";
    } else if (node.name == "DECPOS") {
        // The operand's declared decimal positions, a constant: %DECPOS of a
        // PACKED(7:2) is 2 whatever it holds (IBM i). Only an operand whose
        // scale cannot be worked out here falls back to the value's own.
        int dec = 0;
        bool decimal = false;
        if (decimalScale(*node.args[0], dec, decimal)) {
            expr_ << dec;
        } else {
            expr_ << "rpg_decpos(";
            node.args[0]->accept(*this);
            expr_ << ")";
        }
    } else if (node.name == "SPLIT") {
        expr_ << "rpg_split(";
        node.args[0]->accept(*this);
        if (node.args.size() > 1) {
            expr_ << ", ";
            node.args[1]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "CONCAT") {
        // %CONCAT(separator : str1 : str2 : ...)
        // First arg is separator, rest are strings to join
        expr_ << "rpg_concat(";
        node.args[0]->accept(*this);
        for (size_t i = 1; i < node.args.size(); i++) {
            expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "CONCATARR") {
        expr_ << "rpg_concatarr(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "LEFT") {
        node.args[0]->accept(*this);
        expr_ << ".substr(0, ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "RIGHT") {
        expr_ << "rpg_right(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "STR") {
        expr_ << "rpg_str(";
        node.args[0]->accept(*this);
        if (node.args.size() > 1) {
            expr_ << ", ";
            node.args[1]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "SUBARR") {
        expr_ << "rpg_subarr(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "MAXARR") {
        expr_ << "rpg_maxarr(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "MINARR") {
        expr_ << "rpg_minarr(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "LIST") {
        // %LIST(v1:v2:...) → initializer list — emits as rpg_list(...)
        expr_ << "rpg_list(";
        for (size_t i = 0; i < node.args.size(); i++) {
            if (i > 0) expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "RANGE") {
        expr_ << "rpg_range(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        expr_ << ")";
    } else if (node.name == "TLOOKUP") {
        expr_ << "rpg_tlookup(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "TLOOKUPLT") {
        expr_ << "rpg_tlookup_lt(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "TLOOKUPGT") {
        expr_ << "rpg_tlookup_gt(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "TLOOKUPLE") {
        expr_ << "rpg_tlookup_le(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "TLOOKUPGE") {
        expr_ << "rpg_tlookup_ge(";
        node.args[0]->accept(*this);
        expr_ << ", ";
        node.args[1]->accept(*this);
        if (node.args.size() > 2) {
            expr_ << ", ";
            node.args[2]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "HOURS") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'H'}";
    } else if (node.name == "MINUTES") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'I'}";
    } else if (node.name == "SECONDS") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'S'}";
    } else if (node.name == "MSECONDS") {
        expr_ << "RpgDuration{";
        node.args[0]->accept(*this);
        expr_ << ", 'U'}";
    } else if (node.name == "PADDR") {
        auto* sl = dynamic_cast<StringLiteral*>(node.args[0].get());
        if (sl) {
            expr_ << "reinterpret_cast<void*>(&" << sl->value << ")";
        } else {
            expr_ << "reinterpret_cast<void*>(&";
            node.args[0]->accept(*this);
            expr_ << ")";
        }
    } else if (node.name == "PROC") {
        if (!current_proc_name_.empty()) {
            expr_ << "std::string(\"" << current_proc_name_ << "\")";
        } else {
            expr_ << "std::string(\"main\")";
        }
    } else if (node.name == "ALL") {
        // Will be resolved in EvalStmt context; for now emit rpg_all helper
        expr_ << "rpg_all(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else if (node.name == "PASSED") {
        // %PASSED(parmname) — check if optional param was passed
        auto* arg_id = dynamic_cast<Identifier*>(node.args[0].get());
        if (arg_id && !current_proc_name_.empty()) {
            auto pit = nopass_proc_params_.find(current_proc_name_);
            if (pit != nopass_proc_params_.end()) {
                // Check if param has *OMIT — use nullptr check
                for (size_t i = 0; i < pit->second.size(); i++) {
                    if (pit->second[i].name == arg_id->name) {
                        if (pit->second[i].omit) {
                            expr_ << "(" << arg_id->name << " != nullptr)";
                        } else {
                            expr_ << "(_rpg_parms >= " << (i + 1) << ")";
                        }
                        break;
                    }
                }
            } else {
                expr_ << "true";
            }
        } else {
            expr_ << "true";
        }
    } else if (node.name == "OMITTED") {
        // %OMITTED(parmname) — check if param was omitted
        auto* arg_id = dynamic_cast<Identifier*>(node.args[0].get());
        if (arg_id && !current_proc_name_.empty()) {
            auto pit = nopass_proc_params_.find(current_proc_name_);
            if (pit != nopass_proc_params_.end()) {
                for (size_t i = 0; i < pit->second.size(); i++) {
                    if (pit->second[i].name == arg_id->name) {
                        if (pit->second[i].omit && omit_defaulted_.count(arg_id->name)) {
                            expr_ << "__omitted_" << arg_id->name;
                        } else if (pit->second[i].omit) {
                            expr_ << "(" << arg_id->name << " == nullptr)";
                        } else {
                            expr_ << "(_rpg_parms < " << (i + 1) << ")";
                        }
                        break;
                    }
                }
            } else {
                expr_ << "false";
            }
        } else {
            expr_ << "false";
        }
    } else if (node.name == "FOUND") {
        if (!node.args.empty()) {
            auto* id = dynamic_cast<Identifier*>(node.args[0].get());
            if (id) expr_ << id->name << "_found";
            else expr_ << "rpg_found()";
        } else {
            expr_ << "rpg_found()";
        }
    } else if (node.name == "OPEN") {
        auto* id = node.args.empty() ? nullptr : dynamic_cast<Identifier*>(node.args[0].get());
        if (id && file_defs_.count(id->name)) {
            expr_ << id->name << "_open";
        } else {
            report_semantic_error(cur_stmt_line_, "%OPEN needs the name of a file declared in "
                "this program (IBM: RNF5320)");
            expr_ << "false";
        }
    } else if (node.name == "EOF") {
        if (!node.args.empty()) {
            auto* id = dynamic_cast<Identifier*>(node.args[0].get());
            if (id) expr_ << id->name << "_eof";
            else expr_ << "rpg_eof()";
        } else {
            expr_ << "rpg_eof()";
        }
    } else if (node.name == "BITAND" || node.name == "BITOR" || node.name == "BITXOR" ||
               node.name == "BITNOT") {
        // Character operands work on their bytes (rpg_bits_chars), as on
        // IBM i: the result is as long as the longest, a shorter one padded
        // with the byte that changes nothing -- X'FF' for %BITAND, X'00'
        // for %BITOR and %BITXOR (test423, run on PUB400). %BITAND, %BITOR
        // and %BITXOR take two or more operands.
        bool chars = false;
        for (auto& a : node.args) if (argCategory(*a) == ArgCat::Char) chars = true;
        char op = node.name == "BITAND" ? '&' : node.name == "BITOR" ? '|' :
                  node.name == "BITXOR" ? '^' : '~';
        if (chars) {
            expr_ << "rpg_bits_chars('" << op << "', {";
            for (size_t i = 0; i < node.args.size(); i++) {
                expr_ << (i ? ", " : "") << "std::string(";
                node.args[i]->accept(*this);
                expr_ << ")";
            }
            expr_ << "})";
        } else if (op == '~') {
            expr_ << "(~static_cast<unsigned int>(";
            node.args[0]->accept(*this);
            expr_ << "))";
        } else {
            expr_ << "(";
            for (size_t i = 0; i < node.args.size(); i++) {
                if (i) expr_ << " " << op << " ";
                expr_ << "static_cast<unsigned int>(";
                node.args[i]->accept(*this);
                expr_ << ")";
            }
            expr_ << ")";
        }
    } else if (node.name == "SCANR") {
        // %SCANR(search : source {: start {: length}})
        expr_ << "rpg_scanr(";
        for (size_t i = 0; i < node.args.size() && i < 4; i++) {
            if (i) expr_ << ", ";
            node.args[i]->accept(*this);
        }
        expr_ << ")";
    } else if (node.name == "EDITFLT") {
        FieldAttrs fa = attrsOf(*node.args[0]);
        expr_ << "rpg_editflt(";
        node.args[0]->accept(*this);
        expr_ << ", " << (fa.known && fa.type == RPGType::FLOAT4 ? "true" : "false") << ")";
    } else if (node.name == "UNSH") {
        expr_ << "rpg_unsh(";
        numArg();
        expr_ << ")";
    } else if (node.name == "PARMNUM") {
        // %PARMNUM returns the ordinal position of a parameter (compile-time)
        auto* id = dynamic_cast<Identifier*>(node.args[0].get());
        if (id && !current_proc_name_.empty()) {
            auto pit = nopass_proc_params_.find(current_proc_name_);
            if (pit != nopass_proc_params_.end()) {
                for (size_t i = 0; i < pit->second.size(); i++) {
                    if (pit->second[i].name == id->name) {
                        expr_ << (i + 1);
                        break;
                    }
                }
            } else {
                expr_ << "0 /* %PARMNUM: param not found */";
            }
        } else {
            expr_ << "0 /* %PARMNUM: not in procedure */";
        }
    } else if (node.name == "FKEY") {
        // The function key that ended the last EXFMT or READ of a display
        // file: 1-24 for F1-F24, 0 for Enter. An OpenRPG extension.
        if (!uses_dspf_)
            report_semantic_error(cur_stmt_line_, "%FKEY tells which function key ended the last "
                "EXFMT or READ of a display file; this program declares no WORKSTN file");
        expr_ << "dspf_fkey()";
    } else if (node.name == "COMPCORR") {
        // %COMPCORR(ds1 : ds2 {: n}), an OpenRPG extension: *ON when the
        // subfields of the same name in both -- the ones EVAL-CORR would
        // assign -- are all equal; with n, only the first n of them, in
        // ds1's order. Character subfields compare as RPG compares them,
        // the shorter padded with blanks.
        int line = node.line > 0 ? node.line : cur_stmt_line_;
        auto* a = node.args.size() >= 2 ? dynamic_cast<Identifier*>(node.args[0].get()) : nullptr;
        auto* b = node.args.size() >= 2 ? dynamic_cast<Identifier*>(node.args[1].get()) : nullptr;
        const DclDS* da = a ? resolveDsDef(a->name) : nullptr;
        const DclDS* db = b ? resolveDsDef(b->name) : nullptr;
        if (node.args.size() < 2 || node.args.size() > 3 || !da || !db) {
            report_semantic_error(line, "%COMPCORR takes two data structures, and optionally how "
                "many of their corresponding subfields to compare");
            expr_ << "false";
            return;
        }
        long long limit = -1;
        if (node.args.size() == 3) {
            auto* il = dynamic_cast<IntLiteral*>(node.args[2].get());
            if (!il || il->value < 1) {
                report_semantic_error(line, "The third operand of %COMPCORR is a number of "
                    "subfields, written as a whole number of at least 1");
                expr_ << "false";
                return;
            }
            limit = il->value;
        }
        auto family = [](RPGType t) {
            switch (t) {
                case RPGType::CHAR: case RPGType::VARCHAR: case RPGType::UCS2: case RPGType::IND: return 0;
                case RPGType::DATE: return 2;
                case RPGType::TIME: return 3;
                case RPGType::TIMESTAMP: return 4;
                case RPGType::POINTER: return 5;
                default: return 1;   // numeric
            }
        };
        std::vector<std::string> tests;
        for (const auto& fa : da->fields) {
            if (!fa.overlay_field.empty()) continue;
            for (const auto& fb : db->fields) {
                if (fb.name != fa.name || !fb.overlay_field.empty()) continue;
                if (!fa.likeds.empty() || !fb.likeds.empty()) {
                    report_semantic_error(line, "%COMPCORR: subfield " + fa.name + " is a data "
                        "structure; compare it with a %COMPCORR of its own");
                    break;
                }
                if (family(fa.type) != family(fb.type) || (fa.dim > 0) != (fb.dim > 0)) {
                    report_semantic_error(line, "%COMPCORR: subfield " + fa.name + " has types in "
                        "the two data structures that cannot be compared");
                    break;
                }
                tests.push_back("rpg_compcorr_eq(" + a->name + "." + fa.name + ", " +
                                b->name + "." + fb.name + ")");
                break;
            }
            if (limit > 0 && static_cast<long long>(tests.size()) == limit) break;
        }
        if (tests.empty())
            report_semantic_error(line, "%COMPCORR: " + a->name + " and " + b->name +
                " have no subfields of the same name to compare");
        if (limit > 0 && static_cast<long long>(tests.size()) < limit)
            report_semantic_error(line, "%COMPCORR: " + a->name + " and " + b->name + " have only " +
                std::to_string(tests.size()) + " subfields of the same name, not " + std::to_string(limit));
        expr_ << "(";
        if (tests.empty()) expr_ << "false";
        for (size_t i = 0; i < tests.size(); i++) expr_ << (i ? " && " : "") << tests[i];
        expr_ << ")";
    } else if (node.name == "IF") {
        // %IF(condition : value if true : value if false), an OpenRPG
        // extension in the form IBM suggested for the conditional operator
        // request. Only the value chosen is evaluated, as with C's ?:.
        int line = node.line > 0 ? node.line : cur_stmt_line_;
        if (node.args.size() != 3) {
            report_semantic_error(line, "%IF takes three operands: a condition, the value if it "
                "is true, and the value if it is false");
            expr_ << "0";
            return;
        }
        ArgCat c = argCategory(*node.args[0]);
        if (c != ArgCat::Ind && c != ArgCat::Unknown)
            report_semantic_error(line, "The first operand of %IF must be a condition: an "
                "indicator, a comparison, or AND, OR or NOT of them");
        auto family = [](ArgCat k) { return (k == ArgCat::Ind || k == ArgCat::DS) ? ArgCat::Char : k; };
        ArgCat a = family(argCategory(*node.args[1])), b = family(argCategory(*node.args[2]));
        if (a != ArgCat::Unknown && b != ArgCat::Unknown && a != b)
            report_semantic_error(line, "The two values of %IF must be of the same type: both "
                "character, both numeric, both dates, ...");
        for (int i : {1, 2}) { dsAsChars(node.args[i]); indAsChars(node.args[i]); }
        bool chars = a == ArgCat::Char || b == ArgCat::Char;
        expr_ << "((";
        node.args[0]->accept(*this);
        expr_ << ") ? ";
        if (chars) expr_ << "std::string(";
        node.args[1]->accept(*this);
        expr_ << (chars ? ") : std::string(" : " : ");
        node.args[2]->accept(*this);
        expr_ << (chars ? "))" : ")");
    } else if (node.name == "MATCHES" || node.name == "FIND" || node.name == "COUNTMATCHES") {
        // Regular expressions, an OpenRPG extension. %MATCHES takes the
        // string first, %FIND and %COUNTMATCHES the pattern first, as %SCAN
        // takes what it looks for first -- the forms the IBM Ideas request
        // proposed. A pattern written as a literal is checked here.
        int line = node.line > 0 ? node.line : cur_stmt_line_;
        if (node.args.size() != 2) {
            report_semantic_error(line, "%" + node.name + " takes two operands, " +
                std::string(node.name == "MATCHES" ? "the string and the pattern"
                                                   : "the pattern and the string"));
            expr_ << "0";
            return;
        }
        size_t pat = node.name == "MATCHES" ? 1 : 0;
        if (auto* sl = dynamic_cast<StringLiteral*>(node.args[pat].get())) {
            try { std::regex check(sl->value, std::regex::ECMAScript); }
            catch (const std::regex_error& e) {
                report_semantic_error(line, "%" + node.name + ": '" + sl->value +
                    "' is not a valid regular expression: " + e.what());
            }
        }
        for (auto& a : node.args) dsAsChars(a);
        uses_regex_ = true;
        expr_ << (node.name == "MATCHES" ? "rpg_regex_matches(std::string(" :
                  node.name == "FIND" ? "rpg_regex_find(std::string(" : "rpg_regex_count(std::string(");
        node.args[0]->accept(*this);
        expr_ << "), std::string(";
        node.args[1]->accept(*this);
        expr_ << "))";
    } else if (node.name == "GETENV") {
        expr_ << "rpg_getenv(";
        node.args[0]->accept(*this);
        expr_ << ")";
    } else {
        expr_ << "/* unknown BIF: %" << node.name << " */";
    }
}

void CodeGen::visit(EvalRStmt& node) {
    checkAssignTypes(*node.target, *node.value, node.line > 0 ? node.line : cur_stmt_line_);
    // Right-adjust: pad left with spaces
    emitIndent();
    std::string target = emitExpr(*node.target);
    std::string value = emitExpr(*node.value);
    bool half_adj = node.extenders.find('H') != std::string::npos;
    if (half_adj) {
        // EVALR(H): round numeric value, convert to string, right-adjust
        out_ << target << " = rpg_evalr(" << target << ", std::to_string((long long)std::round(static_cast<double>(" << value << "))));\n";
    } else {
        out_ << target << " = rpg_evalr(" << target << ", " << value << ");\n";
    }
}

void CodeGen::visit(LeaveSRStmt& node) {
    (void)node;
    emitIndent();
    out_ << "return;\n";
}

void CodeGen::visit(EvalCorrStmt& node) {
    // Find both DS definitions and emit assignments for matching field names
    auto tit = ds_defs_.find(node.target);
    auto sit = ds_defs_.find(node.source);
    if (tit != ds_defs_.end() && sit != ds_defs_.end()) {
        DclDS* tds = tit->second;
        DclDS* sds = sit->second;
        for (auto& tf : tds->fields) {
            for (auto& sf : sds->fields) {
                if (tf.name == sf.name) {
                    emitIndent();
                    out_ << node.target << "." << tf.name << " = "
                         << node.source << "." << sf.name << ";\n";
                    break;
                }
            }
        }
    }
}

void CodeGen::visit(SndMsgStmt& node) {
    std::string msg_expr = emitExpr(*node.message);
    if (node.msg_type == "ESCAPE") {
        // To the caller unless %TARGET(*SELF) (rpg_escape_to_caller). A
        // handled escape shows nothing; an unhandled one ends the program
        // with its text, like any other error.
        emitIndent();
        out_ << (node.target == "*SELF" ? "rpg_escape_to_self(" : "rpg_escape_to_caller(")
             << "rpg_trimr(std::string(" << msg_expr << ")));\n";
    } else {
        emitIndent();
        out_ << "std::cerr << \"" << node.msg_type << ": \" << " << msg_expr << " << std::endl;\n";
    }
}

void CodeGen::visit(XmlIntoStmt& node) {
    // Look up target DS definition
    auto it = ds_defs_.find(node.target);
    if (it == ds_defs_.end()) {
        emitIndent();
        out_ << "// XML-INTO: unknown target DS '" << node.target << "'\n";
        return;
    }
    DclDS* ds = it->second;
    const DclDS* layout = resolveDsDef(node.target);
    if (!layout) layout = ds;

    std::string opts_expr = node.options ? emitExpr(*node.options) : "\"\"";
    std::string xml_expr = emitExpr(*node.xml_source);

    // The options decide how the document is matched to the variable, and a
    // mismatch is status 353 (runtime/rpg_xml_runtime.h, "XML-INTO as IBM i
    // does it").
    emitIndent(); out_ << "{\n";
    indent_++;
    emitIndent(); out_ << "RpgXmlDoc __xml_doc = rpg_xml_parse(" << xml_expr << ");\n";
    emitIndent(); out_ << "RpgXmlOpts __xml_o = rpg_xml_opts(" << opts_expr << ");\n";
    emitIndent(); out_ << "auto __xml_sel = rpg_xml_select(__xml_doc, \"" << node.target << "\", __xml_o);\n";

    // An array takes as many elements as it has room for, and any more are
    // ignored -- not an error (verified on PUB400, test88). Room is the
    // dimension of a fixed array, a DIM(*VAR) array's current number of
    // elements (which XML-INTO leaves alone), and a DIM(*AUTO) array's
    // maximum, whose number of elements becomes the number read.
    bool is_array = (ds->dim > 0 || ds->dim_type != 0);
    if (is_array) {
        std::string room = ds->dim_type == 1 ? node.target + ".size()" : std::to_string(ds->dim);
        emitIndent();
        out_ << "size_t __xml_n = std::min(__xml_sel.size(), static_cast<size_t>(" << room << "));\n";
        if (ds->dim_type == 2) { emitIndent(); out_ << node.target << ".assign(__xml_n, {});\n"; }
        emitIndent();
        out_ << "for (size_t __xml_i = 0; __xml_i < __xml_n; __xml_i++) {\n";
        indent_++;
        emitIndent(); out_ << "const RpgXmlNode& __xml_src = *__xml_sel[__xml_i];\n";
        emitIndent(); out_ << "auto& __xml_tgt = " << node.target << "[__xml_i];\n";
        emitXmlFieldAssignments(const_cast<DclDS*>(layout), "__xml_tgt", "__xml_src");
        indent_--;
        emitIndent(); out_ << "}\n";
    } else {
        emitIndent(); out_ << "const RpgXmlNode& __xml_src = *__xml_sel[0];\n";
        emitXmlFieldAssignments(const_cast<DclDS*>(layout), node.target, "__xml_src");
    }
    indent_--;
    emitIndent(); out_ << "}\n";
}

// One data structure's subfields from one element: first the check that the
// element fits the structure (allowmissing, allowextra), then each subfield
// from its element or attribute. A subfield with neither -- allowed only by
// allowmissing=yes -- keeps its value, as on IBM i.
void CodeGen::emitXmlFieldAssignments(DclDS* ds, const std::string& target, const std::string& xml_src) {
    std::string names;
    for (auto& f : ds->fields) {
        if (!f.overlay_field.empty()) continue;
        names += (names.empty() ? "\"" : ", \"") + f.name + "\"";
    }
    emitIndent();
    out_ << "rpg_xml_check(" << xml_src << ", {" << names << "}, __xml_o);\n";
    for (auto& f : ds->fields) {
        if (!f.overlay_field.empty()) continue;
        if (!f.likeds.empty()) {
            auto nested_it = ds_defs_.find(f.likeds);
            if (nested_it == ds_defs_.end()) continue;
            emitIndent();
            out_ << "if (const RpgXmlNode* __nested_" << f.name << " = rpg_xml_child("
                 << xml_src << ", \"" << f.name << "\", __xml_o)) {\n";
            indent_++;
            emitXmlFieldAssignments(nested_it->second, target + "." + f.name, "*__nested_" + f.name);
            indent_--;
            emitIndent(); out_ << "}\n";
            continue;
        }
        std::string conv;
        switch (f.type) {
            case RPGType::INT10: case RPGType::UNS:
                conv = "rpg_xml_to_int(*__v)"; break;
            case RPGType::PACKED: case RPGType::ZONED: case RPGType::FLOAT4: case RPGType::FLOAT8:
                conv = "rpg_xml_to_double(*__v)"; break;
            default:
                conv = "*__v"; break;
        }
        emitIndent();
        out_ << "if (const std::string* __v = rpg_xml_value(" << xml_src << ", \"" << f.name
             << "\", __xml_o)) " << target << "." << f.name << " = "
             << fitValue(f.type, f.length, f.decimals, conv) << ";\n";
    }
}

// IBM i's rules for the array a %LOOKUPxx or %TLOOKUPxx searches. %TLOOKUP
// searches a table, an array whose name begins with TAB (RNF0597). The
// LT/LE/GT/GE forms find the nearest element by the array's order, so the
// array must be declared ASCEND or DESCEND: RNF0592 for %LOOKUPxx, RNF0507
// for %TLOOKUPxx. Only a plain array name is checked; a subfield or a name
// declared elsewhere is left alone.
void CodeGen::checkLookupArray(BIFCall& node) {
    bool lookup = node.name.rfind("LOOKUP", 0) == 0 || node.name.rfind("TLOOKUP", 0) == 0;
    if (!lookup || node.args.size() < 2) return;
    // With a comparison procedure the order is the procedure's own.
    if (auto* last = dynamic_cast<BIFCall*>(node.args.back().get()); last && last->name == "PADDR")
        return;
    auto* id = dynamic_cast<Identifier*>(node.args[1].get());
    if (!id) return;
    auto it = array_sort_.find(id->name);
    if (it == array_sort_.end()) return;
    bool table = node.name[0] == 'T';
    std::string bif = "%" + node.name;
    int line = cur_stmt_line_;
    if (table) {
        std::string up = id->name;
        for (auto& c : up) c = toupper((unsigned char)c);
        if (up.rfind("TAB", 0) != 0) {
            report_semantic_error(line, bif + ": " + id->name + " is not a table; %TLOOKUP "
                "searches an array whose name begins with TAB, and %LOOKUP searches any "
                "array (IBM: RNF0597)");
            return;
        }
    }
    std::string kind = node.name.substr(table ? 7 : 6);
    if (!kind.empty() && it->second == 0) {
        report_semantic_error(line, bif + ": " + id->name + " must be declared ASCEND or "
            "DESCEND; the " + kind + " search relies on the array's order (IBM: " +
            (table ? "RNF0507" : "RNF0592") + ")");
    }
}

// One compile-time data element as a C++ value. Character elements are the
// text as written, element-wide. Numbers are written as their digits with the
// decimal point implied by the declaration, an optional sign before or after
// them: "00125" in a PACKED(5:2) array is 1.25.
std::string CodeGen::ctdataElement(const DclS& node, const std::string& text) {
    if (node.type == RPGType::CHAR || node.type == RPGType::VARCHAR)
        return "std::string(\"" + cppEscape(text) + "\")";
    bool neg = false;
    std::string digits;
    for (char c : text) {
        if (c == '-') neg = true;
        else if (isdigit((unsigned char)c)) digits += c;
    }
    if (digits.empty()) digits = "0";
    if (node.decimals > 0) {
        while ((int)digits.size() <= node.decimals) digits.insert(0, "0");
        digits.insert(digits.size() - node.decimals, ".");
    }
    while (digits.size() > 1 && digits[0] == '0' && digits[1] != '.') digits.erase(0, 1);
    return (neg ? "-" : "") + digits;
}

// Whether an expression is character or numeric: the input %DATE, %TIME and
// %TIMESTAMP read in a format. Without one, IBM i reads it as *ISO, whatever
// the program's DATFMT or TIMFMT (checked on PUB400: under DATFMT(*USA),
// %DATE('03/15/2024') is status 112 and %DATE('2024-03-15') is accepted). A
// value whose type is unknown is left to the one-argument runtime form.
bool CodeGen::isTextOrNumber(const Expression& e) const {
    ArgCat c = argCategory(e);
    return c == ArgCat::Char || c == ArgCat::Numeric;
}

// A date/time format operand (*ISO, *MDY/, ...) as a C++ string literal.
std::string CodeGen::formatArg(Expression& e) {
    if (auto* id = dynamic_cast<Identifier*>(&e); id && !id->name.empty() && id->name[0] == '*')
        return "std::string(\"" + id->name + "\")";
    return emitExpr(e);
}

std::string CodeGen::csvOptions(Expression* data_opts, Expression* handler_opts) {
    std::string d = data_opts ? "std::string(" + emitExpr(*data_opts) + ")" : "";
    std::string h = handler_opts ? "std::string(" + emitExpr(*handler_opts) + ")" : "";
    if (d.empty() && h.empty()) return "\"\"";
    if (h.empty()) return d;
    if (d.empty()) return h;
    return "(" + d + " + \" \" + " + h + ")";
}

void CodeGen::visit(DataIntoStmt& node) {
    auto it = ds_defs_.find(node.target);
    if (it == ds_defs_.end()) {
        emitIndent();
        out_ << "// DATA-INTO: unknown target DS '" << node.target << "'\n";
        return;
    }
    DclDS* ds = it->second;

    std::string opts_expr = csvOptions(node.options.get(), node.handler_options.get());
    std::string data_expr = emitExpr(*node.data_source);
    bool is_array = (ds->dim > 0 || ds->dim_type != 0);

    if (isCsvParser(node.parser.get())) {
        // --- CSV path ---
        emitIndent(); out_ << "{\n"; indent_++;
        emitIndent(); out_ << "std::string __csv_opts = " << opts_expr << ";\n";
        emitIndent(); out_ << "bool __csv_case_any = (__csv_opts.find(\"case=any\") != std::string::npos || "
                           << "__csv_opts.find(\"case=upper\") != std::string::npos);\n";
        emitIndent(); out_ << "bool __csv_has_header = (__csv_opts.find(\"header=no\") == std::string::npos);\n";
        emitIndent(); out_ << "char __csv_delim = ',';\n";
        emitIndent(); out_ << "{ auto __dp = __csv_opts.find(\"delimiter=\");\n";
        emitIndent(); out_ << "  if (__dp != std::string::npos && __dp + 10 < __csv_opts.size())\n";
        emitIndent(); out_ << "      __csv_delim = __csv_opts[__dp + 10]; }\n";
        emitIndent(); out_ << "RpgCsvDoc __csv_doc = rpg_csv_parse(" << data_expr
                           << ", __csv_delim, __csv_has_header);\n";

        if (is_array) {
            bool is_vector = (ds->dim_type == 1 || ds->dim_type == 2);
            if (is_vector) {
                emitIndent();
                out_ << "for (size_t __ci = 0; __ci < __csv_doc.rows.size() && static_cast<int>(__ci) < "
                     << ds->dim << "; __ci++) {\n";
                indent_++;
                emitIndent(); out_ << node.target << ".push_back({});\n";
                emitCsvFieldAssignments(ds, node.target + ".back()", "__csv_doc", "__ci");
            } else {
                emitIndent();
                out_ << "for (size_t __ci = 0; __ci < __csv_doc.rows.size() && __ci < "
                     << node.target << ".size(); __ci++) {\n";
                indent_++;
                emitCsvFieldAssignments(ds, node.target + "[__ci]", "__csv_doc", "__ci");
            }
            indent_--;
            emitIndent(); out_ << "}\n";
        } else {
            emitCsvFieldAssignments(ds, node.target, "__csv_doc", "0");
        }

        indent_--;
        emitIndent(); out_ << "}\n";
    } else {
        // --- JSON path (default) ---
        emitIndent();
        out_ << "{\n";
        indent_++;
        emitIndent();
        out_ << "RpgJsonNode __json_doc = rpg_json_parse(" << data_expr << ");\n";
        emitIndent();
        out_ << "std::string __json_opts = " << opts_expr << ";\n";
        emitIndent();
        out_ << "bool __json_case_any = (__json_opts.find(\"case=any\") != std::string::npos || "
             << "__json_opts.find(\"case=upper\") != std::string::npos);\n";

        if (is_array) {
            bool is_vector = (ds->dim_type == 1 || ds->dim_type == 2);
            emitIndent();
            out_ << "auto& __json_items = __json_doc.items;\n";
            if (is_vector) {
                emitIndent();
                out_ << "for (size_t __ji = 0; __ji < __json_items.size() && static_cast<int>(__ji) < "
                     << ds->dim << "; __ji++) {\n";
                indent_++;
                emitIndent();
                out_ << "auto& __json_src = __json_items[__ji];\n";
                emitIndent();
                out_ << node.target << ".push_back({});\n";
                emitIndent();
                out_ << "auto& __json_tgt = " << node.target << ".back();\n";
            } else {
                emitIndent();
                out_ << "for (size_t __ji = 0; __ji < __json_items.size() && __ji < "
                     << node.target << ".size(); __ji++) {\n";
                indent_++;
                emitIndent();
                out_ << "auto& __json_src = __json_items[__ji];\n";
                emitIndent();
                out_ << "auto& __json_tgt = " << node.target << "[__ji];\n";
            }
            emitJsonFieldAssignments(ds, "__json_tgt", "__json_src");
            indent_--;
            emitIndent();
            out_ << "}\n";
        } else {
            emitIndent();
            out_ << "auto& __json_src = __json_doc;\n";
            emitJsonFieldAssignments(ds, node.target, "__json_src");
        }

        indent_--;
        emitIndent();
        out_ << "}\n";
    }
}

void CodeGen::emitJsonFieldAssignments(DclDS* ds, const std::string& target, const std::string& json_src) {
    for (auto& f : ds->fields) {
        if (!f.likeds.empty()) {
            auto nested_it = ds_defs_.find(f.likeds);
            if (nested_it != ds_defs_.end()) {
                emitIndent();
                out_ << "{\n";
                indent_++;
                emitIndent();
                out_ << "const RpgJsonNode* __nested_" << f.name << " = rpg_json_find("
                     << json_src << ", \"" << f.name << "\", __json_case_any);\n";
                emitIndent();
                out_ << "if (__nested_" << f.name << ") {\n";
                indent_++;
                std::string nested_target = target + "." + f.name;
                std::string nested_src = "*__nested_" + f.name;
                emitJsonFieldAssignments(nested_it->second, nested_target, nested_src);
                indent_--;
                emitIndent();
                out_ << "}\n";
                indent_--;
                emitIndent();
                out_ << "}\n";
            }
            continue;
        }
        emitIndent();
        switch (f.type) {
            case RPGType::INT10:
            case RPGType::UNS:
                out_ << target << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals,
                                 "rpg_json_get_int(" + json_src + ", \"" + f.name + "\", __json_case_any)") << ";\n";
                break;
            case RPGType::PACKED:
            case RPGType::ZONED:
            case RPGType::FLOAT4:
            case RPGType::FLOAT8:
                out_ << target << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals,
                                 "rpg_json_get_double(" + json_src + ", \"" + f.name + "\", __json_case_any)") << ";\n";
                break;
            default:
                out_ << target << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals,
                                 "rpg_json_get_str(" + json_src + ", \"" + f.name + "\", __json_case_any)") << ";\n";
                break;
        }
    }
}

void CodeGen::visit(DataGenStmt& node) {
    auto it = ds_defs_.find(node.source_ds);
    if (it == ds_defs_.end()) {
        emitIndent();
        out_ << "// DATA-GEN: unknown source DS '" << node.source_ds << "'\n";
        return;
    }
    DclDS* ds = it->second;

    std::string opts_expr = csvOptions(node.options.get(), node.handler_options.get());
    std::string output_expr = emitExpr(*node.output_var);
    bool is_array = (ds->dim > 0 || ds->dim_type != 0);

    if (isCsvParser(node.parser.get())) {
        // --- CSV path ---
        emitIndent(); out_ << "{\n"; indent_++;
        emitIndent(); out_ << "std::string __csv_opts = " << opts_expr << ";\n";
        emitIndent(); out_ << "bool __csv_has_header = (__csv_opts.find(\"header=no\") == std::string::npos);\n";
        emitIndent(); out_ << "char __csv_delim = ',';\n";
        emitIndent(); out_ << "{ auto __dp = __csv_opts.find(\"delimiter=\");\n";
        emitIndent(); out_ << "  if (__dp != std::string::npos && __dp + 10 < __csv_opts.size())\n";
        emitIndent(); out_ << "      __csv_delim = __csv_opts[__dp + 10]; }\n";
        emitIndent(); out_ << "std::string __csv_out;\n";

        // Header row (compile-time field names, emitted as a runtime conditional)
        emitIndent(); out_ << "if (__csv_has_header) {\n"; indent_++;
        bool hdr_first = true;
        for (auto& f : ds->fields) {
            emitIndent();
            if (!hdr_first) out_ << "__csv_out += std::string(1, __csv_delim);\n";
            hdr_first = false;
            emitIndent();
            // Field names are always uppercase in RPG; quote them for safety
            out_ << "__csv_out += rpg_csv_escape(\"" << f.name << "\", __csv_delim);\n";
        }
        emitIndent(); out_ << "__csv_out += \"\\n\";\n";
        indent_--; emitIndent(); out_ << "}\n";

        // Data row(s): rows separated by \n, no trailing \n.
        // The header row (if any) already ends with \n, so only add \n before rows
        // after the first, or always for rows after the first in an array.
        if (is_array) {
            emitIndent();
            out_ << "for (size_t __gi = 0; __gi < " << node.source_ds << ".size(); __gi++) {\n";
            indent_++;
            emitIndent(); out_ << "if (__gi > 0) __csv_out += \"\\n\";\n";
            emitCsvFieldGeneration(ds, node.source_ds + "[__gi]", "__csv_out");
            indent_--;
            emitIndent(); out_ << "}\n";
        } else {
            emitCsvFieldGeneration(ds, node.source_ds, "__csv_out");
        }

        emitIndent(); out_ << output_expr << " = __csv_out;\n";
        indent_--;
        emitIndent(); out_ << "}\n";
    } else {
        // --- JSON path (default) ---
        emitIndent();
        out_ << "{\n";
        indent_++;
        emitIndent();
        out_ << "std::string __json_out;\n";

        if (is_array) {
            emitIndent();
            out_ << "__json_out = \"[\";\n";
            emitIndent();
            out_ << "for (size_t __gi = 0; __gi < " << node.source_ds << ".size(); __gi++) {\n";
            indent_++;
            emitIndent();
            out_ << "if (__gi > 0) __json_out += \",\";\n";
            emitIndent();
            out_ << "__json_out += \"{\";\n";
            emitJsonFieldGeneration(ds, node.source_ds + "[__gi]", "__json_out", true);
            emitIndent();
            out_ << "__json_out += \"}\";\n";
            indent_--;
            emitIndent();
            out_ << "}\n";
            emitIndent();
            out_ << "__json_out += \"]\";\n";
        } else {
            emitIndent();
            out_ << "__json_out = \"{\";\n";
            emitJsonFieldGeneration(ds, node.source_ds, "__json_out", true);
            emitIndent();
            out_ << "__json_out += \"}\";\n";
        }

        emitIndent();
        out_ << output_expr << " = __json_out;\n";
        indent_--;
        emitIndent();
        out_ << "}\n";
    }
}

void CodeGen::emitJsonFieldGeneration(DclDS* ds, const std::string& source,
                                      const std::string& out_var, bool first) {
    bool f_first = first;
    for (auto& f : ds->fields) {
        std::string sep = f_first ? "" : ",";
        f_first = false;
        std::string field_ref = source + "." + f.name;
        emitIndent();
        out_ << out_var << " += \"" << sep << "\\\"" << f.name << "\\\":\";\n";
        emitIndent();
        switch (f.type) {
            case RPGType::INT10:
            case RPGType::UNS:
                out_ << out_var << " += std::to_string(" << field_ref << ");\n";
                break;
            case RPGType::PACKED:
            case RPGType::ZONED:
            case RPGType::FLOAT4:
            case RPGType::FLOAT8:
                out_ << out_var << " += std::to_string(" << field_ref << ");\n";
                break;
            default:
                out_ << out_var << " += \"\\\"\" + rpg_json_escape(" << field_ref << ") + \"\\\"\";\n";
                break;
        }
    }
}

void CodeGen::emitCsvFieldAssignments(DclDS* ds, const std::string& target,
                                       const std::string& csv_doc, const std::string& row_idx) {
    for (auto& f : ds->fields) {
        emitIndent();
        switch (f.type) {
            case RPGType::INT10:
            case RPGType::UNS:
                out_ << target << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals,
                                 "rpg_csv_get_int(" + csv_doc + ", " + row_idx + ", \"" + f.name + "\", __csv_case_any)") << ";\n";
                break;
            case RPGType::PACKED:
            case RPGType::ZONED:
            case RPGType::FLOAT4:
            case RPGType::FLOAT8:
                out_ << target << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals,
                                 "rpg_csv_get_double(" + csv_doc + ", " + row_idx + ", \"" + f.name + "\", __csv_case_any)") << ";\n";
                break;
            default:
                out_ << target << "." << f.name << " = "
                     << fitValue(f.type, f.length, f.decimals,
                                 "rpg_csv_get_str(" + csv_doc + ", " + row_idx + ", \"" + f.name + "\", __csv_case_any)") << ";\n";
                break;
        }
    }
}

void CodeGen::emitCsvFieldGeneration(DclDS* ds, const std::string& source,
                                      const std::string& out_var) {
    bool first = true;
    for (auto& f : ds->fields) {
        std::string field_ref = source + "." + f.name;
        if (!first) {
            emitIndent();
            out_ << out_var << " += std::string(1, __csv_delim);\n";
        }
        first = false;
        emitIndent();
        switch (f.type) {
            case RPGType::INT10:
            case RPGType::UNS:
                out_ << out_var << " += std::to_string(" << field_ref << ");\n";
                break;
            case RPGType::PACKED:
            case RPGType::ZONED:
            case RPGType::FLOAT4:
            case RPGType::FLOAT8:
                out_ << out_var << " += std::to_string(" << field_ref << ");\n";
                break;
            default:
                out_ << out_var << " += rpg_csv_escape(" << field_ref << ", __csv_delim);\n";
                break;
        }
    }
}

// Whether a data-area name expression (see dtaara_vars_) is *LDA, *GDA or *PDA.
bool CodeGen::isSpecialDataArea(const std::string& da) {
    return da == "std::string(\"*LDA\")" || da == "std::string(\"*GDA\")" ||
           da == "std::string(\"*PDA\")";
}

// The data areas an IN, OUT or UNLOCK names: the one given, or with *DTAARA
// every data area the program defines. UNLOCK *DTAARA leaves out the local,
// group and program-initialization data areas, which are never locked.
std::vector<std::pair<std::string, std::string>> CodeGen::dataAreasOf(const std::string& name,
                                                                     bool lockable_only) {
    std::vector<std::pair<std::string, std::string>> out;
    // DTAARA(x) unquoted names a variable holding the data area's name; a
    // name that is not a variable was most likely meant as the data area.
    for (auto& [field, var] : dtaara_name_vars_) {
        if ((name == "*DTAARA" || name == field) && !var_types_.count(var)) {
            report_semantic_error(cur_stmt_line_, "The name " + var + " in DTAARA(" + var +
                ") of " + field + " is not defined: unquoted, it names a variable holding "
                "the data area's name. Quote the data area's own name, DTAARA('" + var +
                "') (IBM: RNF7030)");
            dtaara_name_vars_.erase(field);
            break;
        }
    }
    if (name == "*DTAARA") {
        for (auto& [var, da] : dtaara_vars_)
            if (!lockable_only || !isSpecialDataArea(da))
                out.push_back({var, da});
    } else {
        auto it = dtaara_vars_.find(name);
        if (it != dtaara_vars_.end()) out.push_back(*it);
    }
    return out;
}

void CodeGen::visit(DataInStmt& node) {
    for (auto& [var, da] : dataAreasOf(node.var_name, false)) {
        int len = 0;
        auto lit = var_lengths_.find(var);
        if (lit != var_lengths_.end()) len = lit->second;
        bool ext = node.extenders.find('E') != std::string::npos;
        emitIndent();
        out_ << "{ std::string __da; if (rpg_da_in(" << da << ", " << len << ", "
             << (node.lock ? "true" : "false") << ", " << (ext ? "true" : "false")
             << ", __da)) " << var << " = __da; }\n";
    }
}

void CodeGen::visit(DataOutStmt& node) {
    for (auto& [var, da] : dataAreasOf(node.var_name, false)) {
        bool ext = node.extenders.find('E') != std::string::npos;
        emitIndent();
        out_ << "rpg_da_out(" << da << ", " << var << ", " << (node.lock ? "true" : "false")
             << ", " << (ext ? "true" : "false") << ");\n";
    }
}

// OPEN and CLOSE. Opening a file that is already open is status 1215, and
// one that can't be opened 1216; with the E extender these set %ERROR and
// %STATUS instead. CLOSE of a file that isn't open does nothing, and
// CLOSE *ALL closes every file. A file closed and opened again starts
// from its first record.
void CodeGen::visit(OpenCloseStmt& node) {
    int line = node.line > 0 ? node.line : cur_stmt_line_;
    bool error_ext = node.extenders.find('E') != std::string::npos;
    std::vector<std::string> files;
    if (node.filename == "*ALL") {
        for (auto& [name, df] : file_defs_)
            if (flat_paths_.count(name) || ext_file_descs_.count(name)) files.push_back(name);
    } else if (!file_defs_.count(node.filename)) {
        report_semantic_error(line, std::string(node.is_close ? "CLOSE" : "OPEN") + " " +
            node.filename + ": no file of that name is declared (IBM: RNF7030)");
        return;
    } else if (!flat_paths_.count(node.filename) && !ext_file_descs_.count(node.filename)) {
        report_semantic_error(line, std::string(node.is_close ? "CLOSE" : "OPEN") + " " +
            node.filename + ": only DISK files can be opened and closed here");
        return;
    } else {
        files.push_back(node.filename);
    }
    if (error_ext) {
        emitIndent(); out_ << "rpg_error_flag() = false; rpg_status_code() = 0;\n";
        emitIndent(); out_ << "try {\n"; indent_++;
    }
    for (auto& f : files) {
        bool flat = flat_paths_.count(f) > 0;
        if (node.is_close) {
            emitIndent(); out_ << "if (" << f << "_open) {\n"; indent_++;
            if (flat) {
                emitIndent(); out_ << f << "_ff.close();\n";
            } else {
                for (const char* h : {"_scroll", "_chain", "_ins", "_upd", "_del"}) {
                    emitIndent();
                    out_ << "if (" << f << h << " != SQL_NULL_HSTMT) { SQLFreeHandle(SQL_HANDLE_STMT, "
                         << f << h << "); " << f << h << " = SQL_NULL_HSTMT; }\n";
                }
            }
            emitIndent(); out_ << f << "_open = false;\n";
            indent_--; emitIndent(); out_ << "}\n";
            continue;
        }
        emitIndent();
        out_ << "if (" << f << "_open) rpg_raise(1215, \"RNX1215: OPEN issued to file " << f
             << ", which is already open.\");\n";
        if (flat) {
            emitIndent();
            out_ << f << "_open = " << f << "_ff.open(" << flat_paths_[f] << ", "
                 << flat_record_len_[f] << ");\n";
            emitIndent();
            out_ << "if (!" << f << "_open) rpg_raise(1216, \"RNX1216: Error on OPEN of file " << f
                 << ".\");\n";
        } else {
            DclF* df = file_defs_[f];
            emitRlaFileOpen(f, ext_file_descs_[f], df && df->keyed, true);
        }
        emitIndent(); out_ << f << "_eof = false;\n";
    }
    if (error_ext) {
        indent_--;
        emitIndent();
        out_ << "} catch (const RpgError& __e) { rpg_error_flag() = true; rpg_status_code() = __e.status; }\n";
    }
}

void CodeGen::visit(DataUnlockStmt& node) {
    auto it = dtaara_vars_.find(node.var_name);
    if (it != dtaara_vars_.end() && isSpecialDataArea(it->second))
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
            "UNLOCK " + node.var_name + ": the local, group and program-initialization data "
            "areas are never locked, so they cannot be unlocked (IBM: RNF7091)");
    for (auto& [var, da] : dataAreasOf(node.var_name, true)) {
        emitIndent();
        out_ << "rpg_da_unlock(" << da << ");\n";
    }
}

void CodeGen::visit(CallpStmt& node) {
    bool error_ext = node.extenders.find('E') != std::string::npos;
    emitIndent();
    if (error_ext) {
        out_ << "rpg_error_flag() = false; rpg_status_code() = 0;\n";
        emitIndent();
        out_ << "try {\n";
        indent_++;
        emitIndent();
        out_ << emitExpr(*node.expr) << ";\n";
        indent_--;
        emitIndent();
        // The error's own status where it has one -- 211 for a program
        // that can't be found -- and otherwise 202.
        out_ << "} catch (const RpgError& __e) { rpg_error_flag() = true; rpg_status_code() = __e.status; }"
                " catch (...) { rpg_error_flag() = true; rpg_status_code() = 202; }\n";
    } else {
        out_ << emitExpr(*node.expr) << ";\n";
    }
}

void CodeGen::visit(SortAStmt& node) {
    emitIndent();
    if (!node.cmp_proc.empty()) {
        // SORTA array %PADDR(proc): the procedure says which of two elements
        // comes first (below 0), as C's qsort comparison does.
        if (!proc_sigs_.count(node.cmp_proc))
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "SORTA: " +
                node.cmp_proc + " is not a procedure");
        out_ << "std::stable_sort(" << node.array_name << ".begin(), " << node.array_name
             << ".end(), [&](auto __a, auto __b) { return static_cast<long long>("
             << node.cmp_proc << "(__a, __b)) < 0; });\n";
        return;
    }
    if (!node.key_field.empty()) {
        // SORTA ds(*).subfield: the elements, ordered by that subfield.
        out_ << "std::stable_sort(" << node.array_name << ".begin(), " << node.array_name
             << ".end(), [](const auto& __a, const auto& __b) { return rpg_lt(__a."
             << node.key_field << ", __b." << node.key_field << "); });\n";
        return;
    }
    out_ << "std::sort(" << node.array_name << ".begin(), " << node.array_name << ".end());\n";
}

void CodeGen::visit(DeallocStmt& node) {
    emitIndent();
    out_ << "std::free(" << node.var_name << ");\n";
    emitIndent();
    out_ << node.var_name << " = nullptr;\n";
}

void CodeGen::visit(TestStmt& node) {
    int line = node.line > 0 ? node.line : cur_stmt_line_;
    ArgCat cat = argCategory(*node.field);
    std::string field = emitExpr(*node.field);
    bool dt = cat == ArgCat::Date || cat == ArgCat::Time || cat == ArgCat::Timestamp;
    emitIndent();
    if (node.type) {
        // TEST(D/T/Z): the field is character or numeric text to check
        if (dt) {
            report_semantic_error(line, std::string("TEST(") + node.type + "): " + node.var_name +
                " is already a date, time or timestamp; the D, T and Z extenders test a "
                "character or numeric field. Use TEST(E) " + node.var_name + " (IBM: RNF7523)");
            return;
        }
        int kind = node.type == 'D' ? 0 : node.type == 'T' ? 1 : 2;
        std::string fmt = node.format;
        if (fmt.empty()) fmt = kind == 0 ? (datfmt_.empty() ? "*ISO" : datfmt_)
                             : kind == 1 ? (timfmt_.empty() ? "*ISO" : timfmt_) : "*ISO";
        out_ << "rpg_error_flag() = !rpg_test_value(" << field << ", " << kind
             << ", std::string(\"" << fmt << "\"));\n";
        return;
    }
    if (cat != ArgCat::Unknown && !dt) {
        report_semantic_error(line, "TEST(E) " + node.var_name + ": a character or numeric "
            "field is tested with the D, T or Z extender, e.g. TEST(DE) *ISO " + node.var_name +
            " (IBM: RNF7524)");
        return;
    }
    out_ << "rpg_error_flag() = !rpg_test_";
    out_ << (cat == ArgCat::Time ? "time" : cat == ArgCat::Timestamp ? "timestamp" : "date");
    out_ << "(" << field << ");\n";
}

std::string CodeGen::paramTypeDefault(const ParamDecl& p) {
    if (p.omit) return "nullptr";  // *OMIT defaults to omitted
    if (!p.likeds.empty()) return p.likeds + "_t{}";
    switch (p.type) {
        case RPGType::CHAR:
        case RPGType::VARCHAR: return "std::string()";
        case RPGType::INT10: return "0";
        case RPGType::PACKED:
        case RPGType::ZONED: return "0.0";
        case RPGType::IND: return "false";
        default: return "{}";
    }
}

int CodeGen::countRequiredParams(const std::vector<ParamDecl>& params) {
    int count = 0;
    for (auto& p : params) {
        if (!p.nopass) count++;
    }
    return count;
}

void CodeGen::visit(ForEachStmt& node) {
    emitIndent();
    std::string coll = emitExpr(*node.collection);
    if (!node.index_var.empty()) {
        // INDEX(i): i counts the elements from 1, set before each pass.
        FieldAttrs ia = attrsOfName(node.index_var);
        if (!ia.known || (ia.type != RPGType::INT10 && ia.type != RPGType::UNS &&
                          ia.type != RPGType::PACKED && ia.type != RPGType::ZONED))
            report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "INDEX(" +
                node.index_var + "): " + node.index_var + " must be a numeric field");
        out_ << node.index_var << " = 0;\n";
        emitIndent();
    }
    out_ << "for (auto& " << node.var << " : " << coll << ") {\n";
    indent_++;
    if (!node.index_var.empty()) { emitIndent(); out_ << node.index_var << " += 1;\n"; }
    emitStatements(node.body);
    indent_--;
    emitIndent();
    out_ << "}\n";
}

void CodeGen::visit(InExpr& node) {
    auto* bif = dynamic_cast<BIFCall*>(node.collection.get());
    if (bif && bif->name == "LIST") {
        expr_ << "rpg_in_list(";
        node.value->accept(*this);
        expr_ << ", rpg_list(";
        for (size_t i = 0; i < bif->args.size(); i++) {
            if (i > 0) expr_ << ", ";
            bif->args[i]->accept(*this);
        }
        expr_ << "))";
    } else if (bif && bif->name == "RANGE") {
        expr_ << "rpg_in_range(";
        node.value->accept(*this);
        expr_ << ", rpg_range(";
        bif->args[0]->accept(*this);
        expr_ << ", ";
        bif->args[1]->accept(*this);
        expr_ << "))";
    } else if (auto* id = dynamic_cast<Identifier*>(node.collection.get());
               id && enum_members_.count(id->name)) {
        // x IN enum: x against each of the enum's constants.
        expr_ << "rpg_in_list(";
        node.value->accept(*this);
        expr_ << ", rpg_list(";
        const auto& m = enum_members_[id->name];
        for (size_t i = 0; i < m.size(); i++) expr_ << (i ? ", " : "") << m[i];
        expr_ << "))";
    } else {
        // Generic: assume collection is iterable
        expr_ << "rpg_in_list(";
        node.value->accept(*this);
        expr_ << ", ";
        node.collection->accept(*this);
        expr_ << ")";
    }
}

// ============================================================
// RLA helper methods
// ============================================================

std::string CodeGen::rlaColumnList(const ExternalFileDesc& desc) const {
    std::string s;
    for (size_t i = 0; i < desc.fields.size(); i++) {
        if (i > 0) s += ",";
        s += desc.fields[i].name;
    }
    return s;
}

std::string CodeGen::rlaParamList(const ExternalFileDesc& /*desc*/, size_t count) const {
    std::string s;
    for (size_t i = 0; i < count; i++) {
        if (i > 0) s += ",";
        s += "?";
    }
    return s;
}

// An externally described field's RPG declaration, from what the column is.
// Only kinds with an exact RPG equivalent are registered; a float or
// date column, or one from a cache with no kind, stays unregistered and is
// assigned as it always was.
void CodeGen::registerExtField(const std::string& fvar, const ExtField& f) {
    RPGType t;
    int len = 0, digits = 0, dec = 0;
    if (f.kind == "char")          { t = RPGType::CHAR;    len = f.length; }
    else if (f.kind == "varchar")  { t = RPGType::VARCHAR; len = f.length; }
    else if (f.kind == "decimal")  { t = RPGType::PACKED;  digits = f.length; dec = f.decimals; }
    else if (f.kind == "int")      { t = RPGType::INT10; }
    else return;
    var_types_[fvar]    = t;
    var_lengths_[fvar]  = len;
    var_digits_[fvar]   = digits;
    var_decimals_[fvar] = dec;
}

std::string CodeGen::rlaFieldVar(const std::string& fname, const std::string& fieldName) const {
    auto it = file_defs_.find(fname);
    if (it != file_defs_.end() && !it->second->prefix.empty())
        return it->second->prefix + fieldName;
    return fieldName;
}

std::string CodeGen::rlaKeyColName(const std::string& fname) const {
    auto it = ext_file_descs_.find(fname);
    if (it == ext_file_descs_.end() || it->second.fields.empty()) return "";
    return it->second.fields[0].name; // first field is the key
}

// Emit the lazy-open block for a file (prepares all ODBC statements on first use)
void CodeGen::emitRlaFileOpen(const std::string& fname, const ExternalFileDesc& desc, bool keyed,
                              bool explicitOpen) {
    // A USROPN file is opened by OPEN only; any other operation finds it
    // open or fails with status 1211.
    auto df = file_defs_.find(fname);
    if (!explicitOpen && df != file_defs_.end() && df->second->usropn) {
        emitIndent(); out_ << "if (!" << fname << "_open) rpg_raise(1211, \"RNX1211: I/O operation "
                           << "tried on file " << fname << ", which is not open.\");\n";
        return;
    }
    std::string cols = rlaColumnList(desc);
    std::string tbl  = desc.tableName;
    std::string keyCol = desc.fields.empty() ? "1" : desc.fields[0].name;

    emitIndent(); out_ << "if (!" << fname << "_open) {\n";
    indent_++;
    emitIndent(); out_ << fname << "_open = true;\n";

    // Scroll cursor: SELECT cols FROM tbl ORDER BY keycol (static, scrollable)
    std::string scrollSql = "SELECT " + cols + " FROM " + tbl + " ORDER BY " + keyCol;
    emitIndent(); out_ << fname << "_scroll = __sql_env.allocStmt();\n";
    emitIndent(); out_ << "SQLSetStmtAttr(" << fname << "_scroll, SQL_ATTR_CURSOR_TYPE, "
                       << "(SQLPOINTER)SQL_CURSOR_STATIC, 0);\n";
    emitIndent(); out_ << "SQLPrepare(" << fname << "_scroll, (SQLCHAR*)\"" << scrollSql << "\", SQL_NTS);\n";
    emitIndent(); out_ << "SQLExecute(" << fname << "_scroll);\n";

    if (keyed && !desc.fields.empty()) {
        // CHAIN: SELECT by key
        std::string chainSql = "SELECT " + cols + " FROM " + tbl + " WHERE " + keyCol + "=?";
        emitIndent(); out_ << fname << "_chain = __sql_env.allocStmt();\n";
        emitIndent(); out_ << "SQLPrepare(" << fname << "_chain, (SQLCHAR*)\"" << chainSql << "\", SQL_NTS);\n";
    }

    // INSERT
    std::string insSql = "INSERT INTO " + tbl + "(" + cols + ") VALUES(" + rlaParamList(desc, desc.fields.size()) + ")";
    emitIndent(); out_ << fname << "_ins = __sql_env.allocStmt();\n";
    emitIndent(); out_ << "SQLPrepare(" << fname << "_ins, (SQLCHAR*)\"" << insSql << "\", SQL_NTS);\n";

    if (!desc.fields.empty()) {
        // UPDATE: SET all non-key fields WHERE key=?
        std::string updSet;
        for (size_t i = 1; i < desc.fields.size(); i++) {
            if (i > 1) updSet += ",";
            updSet += desc.fields[i].name + "=?";
        }
        if (!updSet.empty()) {
            std::string updSql = "UPDATE " + tbl + " SET " + updSet + " WHERE " + keyCol + "=?";
            emitIndent(); out_ << fname << "_upd = __sql_env.allocStmt();\n";
            emitIndent(); out_ << "SQLPrepare(" << fname << "_upd, (SQLCHAR*)\"" << updSql << "\", SQL_NTS);\n";
        }

        // DELETE: WHERE key=?
        std::string delSql = "DELETE FROM " + tbl + " WHERE " + keyCol + "=?";
        emitIndent(); out_ << fname << "_del = __sql_env.allocStmt();\n";
        emitIndent(); out_ << "SQLPrepare(" << fname << "_del, (SQLCHAR*)\"" << delSql << "\", SQL_NTS);\n";
    }

    indent_--;
    emitIndent(); out_ << "}\n";
}

// Emit SQLBindCol calls + string buffers for all fields of a file
void CodeGen::emitRlaFetchBind(const std::string& fname, const ExternalFileDesc& desc,
                                const std::string& stmtVar) {
    for (size_t i = 0; i < desc.fields.size(); i++) {
        auto& f = desc.fields[i];
        int col = static_cast<int>(i) + 1;
        std::string fvar = rlaFieldVar(fname, f.name);
        if (f.bindKind == "str") {
            emitIndent(); out_ << "char __rla_buf_" << i << "[4096] = {};\n";
            emitIndent(); out_ << "SQLLEN __rla_ind_" << i << " = 0;\n";
            emitIndent(); out_ << "SQLBindCol(" << stmtVar << ", " << col
                               << ", SQL_C_CHAR, __rla_buf_" << i
                               << ", sizeof(__rla_buf_" << i << "), &__rla_ind_" << i << ");\n";
        } else if (f.bindKind == "int") {
            emitIndent(); out_ << "SQLLEN __rla_ind_" << i << " = 0;\n";
            emitIndent(); out_ << "SQLINTEGER __rla_int_" << i << " = 0;\n";
            emitIndent(); out_ << "SQLBindCol(" << stmtVar << ", " << col
                               << ", SQL_C_SLONG, &__rla_int_" << i
                               << ", 0, &__rla_ind_" << i << ");\n";
        } else {
            emitIndent(); out_ << "SQLLEN __rla_ind_" << i << " = 0;\n";
            emitIndent(); out_ << "SQLDOUBLE __rla_dbl_" << i << " = 0;\n";
            emitIndent(); out_ << "SQLBindCol(" << stmtVar << ", " << col
                               << ", SQL_C_DOUBLE, &__rla_dbl_" << i
                               << ", 0, &__rla_ind_" << i << ");\n";
        }
    }
}

// Emit copy-back from temp vars to per-file field variables
void CodeGen::emitRlaCopyBack(const std::string& fname, const ExternalFileDesc& desc,
                               const std::string& /*stmtVar*/, const std::string& rcVar) {
    for (size_t i = 0; i < desc.fields.size(); i++) {
        auto& f = desc.fields[i];
        std::string fvar = rlaFieldVar(fname, f.name);
        emitIndent();
        // The column value as the driver returned it, fitted to the
        // field: a CHAR(10) key read back as 'C002' holds 'C002' plus six
        // blanks, as the record's field does on IBM i.
        FieldAttrs fa = attrsOfName(fvar);
        if (f.bindKind == "str") {
            out_ << "if (" << rcVar << " == SQL_SUCCESS || " << rcVar
                 << " == SQL_SUCCESS_WITH_INFO) " << fvar << " = "
                 << fitValue(fa, "std::string(__rla_buf_" + std::to_string(i) + ")") << ";\n";
        } else if (f.bindKind == "int") {
            out_ << "if (" << rcVar << " == SQL_SUCCESS || " << rcVar
                 << " == SQL_SUCCESS_WITH_INFO) " << fvar << " = (long)__rla_int_" << i << ";\n";
        } else {
            out_ << "if (" << rcVar << " == SQL_SUCCESS || " << rcVar
                 << " == SQL_SUCCESS_WITH_INFO) " << fvar << " = "
                 << fitValue(fa, "(double)__rla_dbl_" + std::to_string(i)) << ";\n";
        }
    }
}

// ============================================================
// RLA opcode visitors
// ============================================================

void CodeGen::visit(ReadStmt& node) {
    // Check if this is a READ from a WORKSTN (display file) record format
    {
        DclF* dclf = nullptr;
        std::string fname;
        if (file_defs_.count(node.filename) && file_defs_[node.filename]->usage == "WORKSTN") {
            dclf = file_defs_[node.filename]; fname = node.filename;
        } else {
            for (auto& [fn, df] : file_defs_) {
                if (df->usage != "WORKSTN") continue;
                auto dit = dspf_descs_.find(fn);
                if (dit == dspf_descs_.end()) continue;
                if (dit->second.recIdx.count(node.filename)) { dclf = df; fname = fn; break; }
            }
        }
        if (dclf) {
            const DspfFileInfo* dfi = dspf_descs_.count(fname) ? &dspf_descs_[fname] : nullptr;
            const DspfRecInfo*  rci = nullptr;
            if (dfi) {
                auto rit = dfi->recIdx.find(node.filename);
                if (rit != dfi->recIdx.end()) rci = &dfi->records[rit->second];
            }
            std::string bufName = node.filename + "_buf_";
            emitIndent(); out_ << "{\n"; indent_++;
            if (rci) {
                for (const DspfFldInfo& f : rci->fields) {
                    emitIndent();
                    if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                        out_ << "strncpy(" << bufName << "." << f.name << ", "
                             << f.rpgName() << ".c_str(), " << f.len << "); "
                             << bufName << "." << f.name << "[" << f.len << "] = '\\0';\n";
                    } else {
                        out_ << bufName << "." << f.name << " = " << f.rpgName() << ";\n";
                    }
                }
            }
            emitIndent(); out_ << "{ bool __b[100]; rpg_ind_get(rpg_indicators, __b); dspf_set_indicators(__b, 100); }\n";
            emitIndent(); out_ << "int __dspf_key = dspf_read(\""
                               << node.filename << "\", &" << bufName << ");\n";
            if (rci) {
                for (const DspfFldInfo& f : rci->fields) {
                    if (f.io == 'O') continue; // only copy back input/both/hidden
                    emitIndent();
                    if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                        out_ << f.rpgName() << " = std::string(" << bufName << "." << f.name
                             << ", strnlen(" << bufName << "." << f.name << ", " << f.len << "));\n";
                    } else {
                        out_ << f.rpgName() << " = " << bufName << "." << f.name << ";\n";
                    }
                }
            }
            // The pressed key's indicator on; then what the runtime decided:
            // the record's other key indicators off, and CHANGE/BLANKS and
            // ERRMSG response indicators. No other indicator is touched.
            emitIndent(); out_ << "if (__dspf_key >= 1 && __dspf_key <= 99) rpg_indicators[__dspf_key] = true;\n";
            emitIndent(); out_ << "{ bool __b[100]; rpg_ind_get(rpg_indicators, __b); dspf_apply_out_indicators(__b, 100); rpg_ind_put(rpg_indicators, __b); }\n";
            uses_indicators_ = true;
            indent_--; emitIndent(); out_ << "}\n";
            return;
        }
    }

    // Program-described (I-spec) READ
    {
        auto fin = flat_input_formats_.find(node.filename);
        if (fin != flat_input_formats_.end()) {
            emitIndent(); out_ << "{\n"; indent_++;
            emitIndent(); out_ << "std::string __rec;\n";
            emitIndent(); out_ << "if (!" << node.filename << "_open) rpg_raise(1211, \"RNX1211: I/O "
                               << "operation tried on file " << node.filename << ", which is not open.\");\n";
            emitIndent(); out_ << "bool __ok = " << node.filename << "_ff.readNext(__rec);\n";
            emitIndent(); out_ << node.filename << "_eof = !__ok;\n";
            emitIndent(); out_ << node.filename << "_found = __ok;\n";
            emitIndent(); out_ << "if (__ok) {\n"; indent_++;
            // A READ sets on the identified record's indicator and turns
            // no other one off: after a 'C' record then a 'P' record, 01
            // and 02 are both on (PUB400, 2026-10-21; test441). The RPG
            // cycle turns them off between records; a program reading
            // with READ, as here, sets them off itself.
            // The record is the FIRST record type whose identification
            // codes it matches, and only that one: a later type that
            // would also match, or one with no codes at all, is not
            // applied too (PUB400, 2026-10-21; test159).
            bool firstFmt = true;
            for (auto* rf : fin->second) {
                std::string cond;
                if (rf->idTests.empty()) {
                    cond = "true";
                } else {
                    for (size_t i = 0; i < rf->idTests.size(); i++) {
                        auto& t = rf->idTests[i];
                        if (i) cond += " && ";
                        if (t.codePart == 'Z' || t.codePart == 'D') {
                            // A blank character position is a blank.
                            char c = t.character.empty() ? ' ' : t.character[0];
                            cond += std::string(t.negate ? "!" : "") +
                                    (t.codePart == 'Z' ? "rpg_rid_zone(" : "rpg_rid_digit(") +
                                    "__rec, " + std::to_string(t.position) + ", '" +
                                    (c == '\'' || c == '\\' ? std::string("\\") + c : std::string(1, c)) +
                                    "')";
                            continue;
                        }
                        cond += "__rec.substr(" + std::to_string(t.position - 1) + ", 1) " +
                                (t.negate ? "!= \"" : "== \"") + cppEscape(t.character) + "\"";
                    }
                }
                emitIndent(); out_ << (firstFmt ? "if (" : "else if (") << cond << ") {\n"; indent_++;
                firstFmt = false;
                if (!rf->recordIdIndicator.empty()) {
                    emitIndent(); out_ << "rpg_indicators[" << atoi(rf->recordIdIndicator.c_str())
                                       << "] = true;\n";
                }
                for (auto& f : rf->fields) {
                    int width = f.toPos - f.fromPos + 1;
                    std::string raw = "__rec.substr(" + std::to_string(f.fromPos - 1) +
                                       ", " + std::to_string(width) + ")";
                    std::string cpptype = typeToString(f.type);
                    emitIndent();
                    if (cpptype == "std::string") {
                        out_ << f.name << " = " << raw << ";\n";
                    } else {
                        out_ << f.name << " = static_cast<" << cpptype
                             << ">(rpg_flatfile_parse_numeric(" << raw << ", " << f.decimals << "));\n";
                    }
                    if (!f.indPlus.empty()) {
                        emitIndent(); out_ << "rpg_indicators[" << atoi(f.indPlus.c_str())
                                           << "] = (" << f.name << " > 0);\n";
                    }
                    if (!f.indMinus.empty()) {
                        emitIndent(); out_ << "rpg_indicators[" << atoi(f.indMinus.c_str())
                                           << "] = (" << f.name << " < 0);\n";
                    }
                    if (!f.indZeroBlank.empty()) {
                        emitIndent();
                        if (cpptype == "std::string") {
                            out_ << "rpg_indicators[" << atoi(f.indZeroBlank.c_str())
                                 << "] = rpg_trim(" << f.name << ").empty();\n";
                        } else {
                            out_ << "rpg_indicators[" << atoi(f.indZeroBlank.c_str())
                                 << "] = (" << f.name << " == 0);\n";
                        }
                    }
                }
                indent_--; emitIndent(); out_ << "}\n";
            }
            indent_--; emitIndent(); out_ << "}\n";
            indent_--; emitIndent(); out_ << "}\n";
            uses_indicators_ = true;
            return;
        }
    }

    // Disk / RLA READ
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// READ " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitRlaFetchBind(node.filename, desc, node.filename + "_scroll");
    emitIndent(); out_ << "SQLRETURN __rla_rc = SQLFetchScroll(" << node.filename
                       << "_scroll, SQL_FETCH_NEXT, 0);\n";
    emitIndent(); out_ << node.filename << "_eof   = (__rla_rc == SQL_NO_DATA);\n";
    emitIndent(); out_ << node.filename << "_found = (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO);\n";
    emitRlaCopyBack(node.filename, desc, node.filename + "_scroll", "__rla_rc");
    indent_--; emitIndent(); out_ << "}\n";
}

void CodeGen::visit(ReadcStmt& node) {
    // READC only makes sense against a WORKSTN subfile record format —
    // find it the same way the WORKSTN branch of READ does.
    DclF* dclf = nullptr;
    std::string fname;
    for (auto& [fn, df] : file_defs_) {
        if (df->usage != "WORKSTN") continue;
        auto dit = dspf_descs_.find(fn);
        if (dit == dspf_descs_.end()) continue;
        if (dit->second.recIdx.count(node.recordname)) { dclf = df; fname = fn; break; }
    }
    if (!dclf) {
        emitIndent(); out_ << "// READC " << node.recordname << " — no WORKSTN record format found\n";
        return;
    }

    const DspfFileInfo* dfi = dspf_descs_.count(fname) ? &dspf_descs_[fname] : nullptr;
    const DspfRecInfo*  rci = nullptr;
    if (dfi) {
        auto rit = dfi->recIdx.find(node.recordname);
        if (rit != dfi->recIdx.end()) rci = &dfi->records[rit->second];
    }
    std::string bufName = node.recordname + "_buf_";
    emitIndent(); out_ << "{\n"; indent_++;
    emitIndent(); out_ << "int __dspf_rrn = dspf_readc(\"" << node.recordname
                       << "\", &" << bufName << ");\n";
    emitIndent(); out_ << node.recordname << "_eof = (__dspf_rrn == 0);\n";
    // Unlike a normal EXFMT/READ copy-back (input/both/hidden fields only —
    // the program already knows what it output), READC copies every
    // field, including OUTPUT: the row's OUTPUT fields (e.g. a key like
    // CUSTNO) are how the program identifies *which* row's OPTION was
    // touched.
    if (rci) {
        emitIndent(); out_ << "if (__dspf_rrn != 0) {\n"; indent_++;
        for (const DspfFldInfo& f : rci->fields) {
            emitIndent();
            if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                out_ << f.rpgName() << " = std::string(" << bufName << "." << f.name
                     << ", strnlen(" << bufName << "." << f.name << ", " << f.len << "));\n";
            } else {
                out_ << f.rpgName() << " = " << bufName << "." << f.name << ";\n";
            }
        }
        indent_--; emitIndent(); out_ << "}\n";
    }
    indent_--; emitIndent(); out_ << "}\n";
}

void CodeGen::visit(ReadpStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// READP " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitRlaFetchBind(node.filename, desc, node.filename + "_scroll");
    emitIndent(); out_ << "SQLRETURN __rla_rc = SQLFetchScroll(" << node.filename
                       << "_scroll, SQL_FETCH_PRIOR, 0);\n";
    emitIndent(); out_ << node.filename << "_eof   = (__rla_rc == SQL_NO_DATA);\n";
    emitIndent(); out_ << node.filename << "_found = (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO);\n";
    emitRlaCopyBack(node.filename, desc, node.filename + "_scroll", "__rla_rc");
    indent_--; emitIndent(); out_ << "}\n";
}

void CodeGen::visit(ReadeStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// READE " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    std::string keyVar = node.keys.empty() ? "" : emitExpr(*node.keys[0]);
    std::string keyCol = rlaKeyColName(node.filename);
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitRlaFetchBind(node.filename, desc, node.filename + "_scroll");
    emitIndent(); out_ << "SQLRETURN __rla_rc = SQLFetchScroll(" << node.filename
                       << "_scroll, SQL_FETCH_NEXT, 0);\n";
    // Post-check key equality
    if (!keyVar.empty() && !keyCol.empty()) {
        std::string fvar = rlaFieldVar(node.filename, keyCol);
        emitIndent(); out_ << "if (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO) {\n";
        indent_++;
        emitRlaCopyBack(node.filename, desc, node.filename + "_scroll", "__rla_rc");
        emitIndent(); out_ << "if (!rpg_eq(" << fvar << ", " << keyVar << ")) __rla_rc = SQL_NO_DATA;\n";
        indent_--;
        emitIndent(); out_ << "}\n";
    } else {
        emitRlaCopyBack(node.filename, desc, node.filename + "_scroll", "__rla_rc");
    }
    emitIndent(); out_ << node.filename << "_eof   = (__rla_rc == SQL_NO_DATA);\n";
    emitIndent(); out_ << node.filename << "_found = (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO);\n";
    indent_--; emitIndent(); out_ << "}\n";
}

void CodeGen::visit(ReadpeStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// READPE " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    std::string keyVar = node.keys.empty() ? "" : emitExpr(*node.keys[0]);
    std::string keyCol = rlaKeyColName(node.filename);
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitRlaFetchBind(node.filename, desc, node.filename + "_scroll");
    emitIndent(); out_ << "SQLRETURN __rla_rc = SQLFetchScroll(" << node.filename
                       << "_scroll, SQL_FETCH_PRIOR, 0);\n";
    if (!keyVar.empty() && !keyCol.empty()) {
        std::string fvar = rlaFieldVar(node.filename, keyCol);
        emitIndent(); out_ << "if (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO) {\n";
        indent_++;
        emitRlaCopyBack(node.filename, desc, node.filename + "_scroll", "__rla_rc");
        emitIndent(); out_ << "if (!rpg_eq(" << fvar << ", " << keyVar << ")) __rla_rc = SQL_NO_DATA;\n";
        indent_--;
        emitIndent(); out_ << "}\n";
    } else {
        emitRlaCopyBack(node.filename, desc, node.filename + "_scroll", "__rla_rc");
    }
    emitIndent(); out_ << node.filename << "_eof   = (__rla_rc == SQL_NO_DATA);\n";
    emitIndent(); out_ << node.filename << "_found = (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO);\n";
    indent_--; emitIndent(); out_ << "}\n";
}

void CodeGen::visit(ChainStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// CHAIN " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    std::string keyExpr = node.keys.empty() ? "" : emitExpr(*node.keys[0]);
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitIndent(); out_ << "__sql_env.clearParamBufs();\n";
    if (!keyExpr.empty()) {
        emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_chain, 1, " << keyExpr << ");\n";
    }
    emitIndent(); out_ << "SQLFreeStmt(" << node.filename << "_chain, SQL_CLOSE);\n";
    emitIndent(); out_ << "SQLExecute(" << node.filename << "_chain);\n";
    emitRlaFetchBind(node.filename, desc, node.filename + "_chain");
    emitIndent(); out_ << "SQLRETURN __rla_rc = SQLFetch(" << node.filename << "_chain);\n";
    emitIndent(); out_ << node.filename << "_found = (__rla_rc == SQL_SUCCESS || __rla_rc == SQL_SUCCESS_WITH_INFO);\n";
    emitIndent(); out_ << node.filename << "_eof   = false;\n";
    emitRlaCopyBack(node.filename, desc, node.filename + "_chain", "__rla_rc");
    indent_--; emitIndent(); out_ << "}\n";
}

// One exception (E) output record, built from its O-spec field list and
// written with the flat-file operation op: writeRecord to add a record,
// updateLast to rewrite the one last read. Each field/constant's start
// position is inferred as (previous field's end position + 1) on the same
// record -- i.e. O-spec fields must be listed in increasing, contiguous
// end-position order (a documented simplification: real DDS infers width
// from the field's own prior declared length, which would need
// cross-referencing D-spec/I-spec declarations at O-spec parse time; this
// compiler infers it from the gap between successive end positions).
void CodeGen::emitOutputRecord(const std::string& file, ORecordFormat& fmt, const char* op) {
    int recLen = flat_record_len_.count(file) ? flat_record_len_[file] : 1;
        emitIndent(); out_ << "{\n"; indent_++;
        emitIndent(); out_ << "if (!" << file << "_open) rpg_raise(1211, \"RNX1211: I/O operation "
                           << "tried on file " << file << ", which is not open.\");\n";
        emitIndent(); out_ << "std::string __rec(" << recLen << ", ' ');\n";
        int prevEnd = 0;
        for (auto& f : fmt.fields) {
            int width = f.endPos - prevEnd;
            if (width < 1) width = 1;
            std::string valueExpr;
            if (!f.fieldName.empty()) {
                // The O-spec entry carries no scale of its own, so the
                // field's declaration supplies it. Writing everything at
                // zero decimals while the I-spec reads at the declared
                // scale made a write/read round-trip through the same
                // file divide the value by 10^decimals.
                int fdec = var_decimals_.count(f.fieldName)
                           ? var_decimals_[f.fieldName] : 0;
                if (f.editCode != '\0') {
                    // An edited field ENDS at its end position, as on IBM
                    // i: right-adjusted in its slot, at its edited width.
                    valueExpr = "rpg_right_adjust(rpg_editc(" + f.fieldName + ", \"" +
                                std::string(1, f.editCode) + "\", " +
                                std::to_string(editDigits(attrsOf(Identifier(f.fieldName)))) +
                                ", " + std::to_string(fdec) + "), " + std::to_string(width) + ")";
                } else if (var_types_.count(f.fieldName) && typeToString(var_types_[f.fieldName]) == "std::string") {
                    valueExpr = f.fieldName;
                } else {
                    valueExpr = "rpg_flatfile_format_numeric(static_cast<double>(" + f.fieldName +
                                 "), " + std::to_string(width) + ", " + std::to_string(fdec) + ")";
                }
            } else {
                valueExpr = "std::string(\"" + cppEscape(f.constant) + "\")";
            }
            emitIndent();
            out_ << "{ std::string __v = " << valueExpr << "; "
                 << "if ((int)__v.size() > " << width << ") __v.resize(" << width << "); "
                 << "else if ((int)__v.size() < " << width << ") __v.resize(" << width << ", ' '); "
                 << "__rec.replace(" << prevEnd << ", " << width << ", __v); }\n";
            prevEnd = f.endPos;
        }
        emitIndent(); out_ << file << "_ff." << op << "(__rec);\n";
        for (auto& f : fmt.fields) {
            if (f.blankAfter && !f.fieldName.empty()) {
                emitIndent();
                if (var_types_.count(f.fieldName) && typeToString(var_types_[f.fieldName]) == "std::string") {
                    out_ << f.fieldName << ".assign(" << f.fieldName << ".size(), ' ');\n";
                } else {
                    out_ << f.fieldName << " = 0;\n";
                }
            }
        }
        indent_--; emitIndent(); out_ << "}\n";
}

// EXCEPT {name}: every E output record with that EXCEPT name (or, with none,
// every unnamed one), in the order the O-specs list them. A record with ADD
// adds; otherwise an update file's record rewrites the one last read, and an
// output file's adds.
void CodeGen::visit(ExceptStmt& node) {
    std::string want = node.name;
    for (auto& c : want) c = toupper((unsigned char)c);
    bool any = false;
    for (auto& [file, fmts] : flat_output_formats_) {
        DclF* df = file_defs_.count(file) ? file_defs_[file] : nullptr;
        bool update = df && df->usages.find("*UPDATE") != std::string::npos;
        for (auto* fmt : fmts) {
            if (fmt->exceptName != want) continue;
            any = true;
            emitOutputRecord(file, *fmt, fmt->add || !update ? "writeRecord" : "updateLast");
        }
    }
    if (!any)
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_,
            "EXCEPT" + (want.empty() ? std::string() : " " + want) + ": no exception (E) output "
            "record " + (want.empty() ? std::string("without an EXCEPT name") :
            "named " + want) + " in the O-specs");
}

void CodeGen::visit(WriteStmt& node) {
    // Check if this is a WRITE to a WORKSTN (display file) record format
    {
        DclF* dclf = nullptr;
        std::string fname;
        if (file_defs_.count(node.filename) && file_defs_[node.filename]->usage == "WORKSTN") {
            dclf = file_defs_[node.filename]; fname = node.filename;
        } else {
            for (auto& [fn, df] : file_defs_) {
                if (df->usage != "WORKSTN") continue;
                auto dit = dspf_descs_.find(fn);
                if (dit == dspf_descs_.end()) continue;
                if (dit->second.recIdx.count(node.filename)) { dclf = df; fname = fn; break; }
            }
        }
        if (dclf) {
            const DspfFileInfo* dfi = dspf_descs_.count(fname) ? &dspf_descs_[fname] : nullptr;
            const DspfRecInfo*  rci = nullptr;
            if (dfi) {
                auto rit = dfi->recIdx.find(node.filename);
                if (rit != dfi->recIdx.end()) rci = &dfi->records[rit->second];
            }
            std::string bufName = node.filename + "_buf_";
            emitIndent(); out_ << "{\n"; indent_++;
            if (rci) {
                for (const DspfFldInfo& f : rci->fields) {
                    emitIndent();
                    if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                        out_ << "strncpy(" << bufName << "." << f.name << ", "
                             << f.rpgName() << ".c_str(), " << f.len << "); "
                             << bufName << "." << f.name << "[" << f.len << "] = '\\0';\n";
                    } else {
                        out_ << bufName << "." << f.name << " = " << f.rpgName() << ";\n";
                    }
                }
            }
            emitIndent(); out_ << "{ bool __b[100]; rpg_ind_get(rpg_indicators, __b); dspf_set_indicators(__b, 100); }\n";
            emitIndent(); out_ << "dspf_write(\"" << node.filename << "\", &" << bufName << ");\n";
            uses_indicators_ = true;
            indent_--; emitIndent(); out_ << "}\n";
            return;
        }
    }

    // A program-described file has no record format of its own, so WRITE
    // and UPDATE take a data structure holding the record (WRITE file ds),
    // which this compiler does not support; its O-spec records are written
    // with EXCEPT (IBM: RNF5191 for WRITE file alone).
    if (flat_output_formats_.count(node.filename) || flat_input_formats_.count(node.filename)) {
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "WRITE " + node.filename +
            ": " + node.filename + " is program-described, so WRITE needs a data structure "
            "holding the record; write its O-spec records with an E record type and EXCEPT "
            "(IBM: RNF5191)");
        return;
    }

    // Disk / RLA WRITE
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// WRITE " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitIndent(); out_ << "__sql_env.clearParamBufs();\n";
    for (size_t i = 0; i < desc.fields.size(); i++) {
        std::string fvar = rlaFieldVar(node.filename, desc.fields[i].name);
        emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_ins, "
                           << (i+1) << ", " << fvar << ");\n";
    }
    emitIndent(); out_ << "SQLExecute(" << node.filename << "_ins);\n";
    indent_--; emitIndent(); out_ << "}\n";
}

void CodeGen::visit(UpdateStmt& node) {
    // Check if this is an UPDATE to a WORKSTN (display file) subfile
    // record format. Unlike DISK/RLA UPDATE (which needs a key), this
    // targets whatever row READC most recently returned — dspf_update()
    // tracks that implicitly, matching real DDS's "current record"
    // semantics. No indicator/key handling needed: UPDATE is silent.
    {
        DclF* dclf = nullptr;
        std::string fname;
        for (auto& [fn, df] : file_defs_) {
            if (df->usage != "WORKSTN") continue;
            auto dit = dspf_descs_.find(fn);
            if (dit == dspf_descs_.end()) continue;
            if (dit->second.recIdx.count(node.filename)) { dclf = df; fname = fn; break; }
        }
        if (dclf) {
            const DspfFileInfo* dfi = dspf_descs_.count(fname) ? &dspf_descs_[fname] : nullptr;
            const DspfRecInfo*  rci = nullptr;
            if (dfi) {
                auto rit = dfi->recIdx.find(node.filename);
                if (rit != dfi->recIdx.end()) rci = &dfi->records[rit->second];
            }
            std::string bufName = node.filename + "_buf_";
            emitIndent(); out_ << "{\n"; indent_++;
            if (rci) {
                for (const DspfFldInfo& f : rci->fields) {
                    emitIndent();
                    if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                        out_ << "strncpy(" << bufName << "." << f.name << ", "
                             << f.rpgName() << ".c_str(), " << f.len << "); "
                             << bufName << "." << f.name << "[" << f.len << "] = '\\0';\n";
                    } else {
                        out_ << bufName << "." << f.name << " = " << f.rpgName() << ";\n";
                    }
                }
            }
            emitIndent(); out_ << "{ bool __b[100]; rpg_ind_get(rpg_indicators, __b); dspf_set_indicators(__b, 100); }\n";
            emitIndent(); out_ << "dspf_update(\"" << node.filename << "\", &" << bufName << ");\n";
            indent_--; emitIndent(); out_ << "}\n";
            return;
        }
    }

    // Program-described UPDATE needs a data structure holding the record,
    // as WRITE does; rewrite the record with an E output record and EXCEPT
    // (IBM: RNF5191).
    if (flat_output_formats_.count(node.filename) || flat_input_formats_.count(node.filename)) {
        report_semantic_error(node.line > 0 ? node.line : cur_stmt_line_, "UPDATE " + node.filename +
            ": " + node.filename + " is program-described, so UPDATE needs a data structure "
            "holding the record; rewrite it with an E output record and EXCEPT (IBM: RNF5191)");
        return;
    }

    // Disk / RLA UPDATE
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// UPDATE " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    if (desc.fields.size() < 2) {
        emitIndent(); out_ << "// UPDATE: need at least 2 fields (key + data)\n";
        indent_--; emitIndent(); out_ << "}\n"; return;
    }
    emitIndent(); out_ << "__sql_env.clearParamBufs();\n";
    // Bind non-key fields first, then key last
    for (size_t i = 1; i < desc.fields.size(); i++) {
        std::string fvar = rlaFieldVar(node.filename, desc.fields[i].name);
        emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_upd, "
                           << i << ", " << fvar << ");\n";
    }
    // Key field last
    std::string keyFvar = rlaFieldVar(node.filename, desc.fields[0].name);
    emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_upd, "
                       << desc.fields.size() << ", " << keyFvar << ");\n";
    emitIndent(); out_ << "SQLExecute(" << node.filename << "_upd);\n";
    indent_--; emitIndent(); out_ << "}\n";
    (void)dclf;
}

void CodeGen::visit(DeleteStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// DELETE " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    emitIndent(); out_ << "__sql_env.clearParamBufs();\n";
    if (!desc.fields.empty()) {
        std::string keyFvar = rlaFieldVar(node.filename, desc.fields[0].name);
        emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_del, 1, "
                           << keyFvar << ");\n";
    }
    emitIndent(); out_ << "SQLExecute(" << node.filename << "_del);\n";
    indent_--; emitIndent(); out_ << "}\n";
    (void)dclf;
}

void CodeGen::visit(SetllStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// SETLL " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    std::string keyExpr = node.keys.empty() ? "" : emitExpr(*node.keys[0]);
    std::string keyCol = desc.fields.empty() ? "1" : desc.fields[0].name;
    std::string cols = rlaColumnList(desc);
    std::string tbl  = desc.tableName;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    // Close + re-prepare scroll cursor with WHERE key >= ?
    emitIndent(); out_ << "SQLFreeStmt(" << node.filename << "_scroll, SQL_CLOSE);\n";
    std::string sql = "SELECT " + cols + " FROM " + tbl + " WHERE " + keyCol + ">=? ORDER BY " + keyCol;
    emitIndent(); out_ << "SQLPrepare(" << node.filename << "_scroll, (SQLCHAR*)\"" << sql << "\", SQL_NTS);\n";
    if (!keyExpr.empty()) {
        emitIndent(); out_ << "__sql_env.clearParamBufs();\n";
        emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_scroll, 1, " << keyExpr << ");\n";
    }
    emitIndent(); out_ << "SQLExecute(" << node.filename << "_scroll);\n";
    emitIndent(); out_ << node.filename << "_eof   = false;\n";
    emitIndent(); out_ << node.filename << "_found = false;\n";
    indent_--; emitIndent(); out_ << "}\n";
    (void)dclf;
}

void CodeGen::visit(SetgtStmt& node) {
    auto it = ext_file_descs_.find(node.filename);
    if (it == ext_file_descs_.end()) {
        emitIndent(); out_ << "// SETGT " << node.filename << " — no schema\n"; return;
    }
    auto* dclf = file_defs_.count(node.filename) ? file_defs_[node.filename] : nullptr;
    const ExternalFileDesc& desc = it->second;
    std::string keyExpr = node.keys.empty() ? "" : emitExpr(*node.keys[0]);
    std::string keyCol = desc.fields.empty() ? "1" : desc.fields[0].name;
    std::string cols = rlaColumnList(desc);
    std::string tbl  = desc.tableName;
    emitIndent(); out_ << "{\n"; indent_++;
    emitRlaFileOpen(node.filename, desc, dclf && dclf->keyed);
    // Close + re-prepare scroll cursor with WHERE key > ?
    emitIndent(); out_ << "SQLFreeStmt(" << node.filename << "_scroll, SQL_CLOSE);\n";
    std::string sql = "SELECT " + cols + " FROM " + tbl + " WHERE " + keyCol + ">? ORDER BY " + keyCol;
    emitIndent(); out_ << "SQLPrepare(" << node.filename << "_scroll, (SQLCHAR*)\"" << sql << "\", SQL_NTS);\n";
    if (!keyExpr.empty()) {
        emitIndent(); out_ << "__sql_env.clearParamBufs();\n";
        emitIndent(); out_ << "__sql_env.bindParam(" << node.filename << "_scroll, 1, " << keyExpr << ");\n";
    }
    emitIndent(); out_ << "SQLExecute(" << node.filename << "_scroll);\n";
    emitIndent(); out_ << node.filename << "_eof   = false;\n";
    emitIndent(); out_ << node.filename << "_found = false;\n";
    indent_--; emitIndent(); out_ << "}\n";
    (void)dclf;
}

// ---------------------------------------------------------------------------
// EXFMT — display file write+read
// ---------------------------------------------------------------------------
void CodeGen::visit(ExfmtStmt& node) {
    // Resolve which DCL-F this EXFMT belongs to.
    // The format name may equal the file name (single-record files) or differ.
    DclF* dclf = nullptr;
    std::string fname;
    if (file_defs_.count(node.filename) && file_defs_[node.filename]->usage == "WORKSTN") {
        dclf = file_defs_[node.filename]; fname = node.filename;
    } else if (file_defs_.count(node.format) && file_defs_[node.format]->usage == "WORKSTN") {
        dclf = file_defs_[node.format]; fname = node.format;
    } else {
        // Search: find a WORKSTN file that has this record format
        for (auto& [fn, df] : file_defs_) {
            if (df->usage != "WORKSTN") continue;
            auto dit = dspf_descs_.find(fn);
            if (dit == dspf_descs_.end()) continue;
            if (dit->second.recIdx.count(node.format)) { dclf = df; fname = fn; break; }
        }
    }
    if (!dclf) {
        emitIndent();
        out_ << "// EXFMT " << node.format << " — WORKSTN file not declared\n";
        return;
    }

    // Get descriptor for the specific record format
    const DspfFileInfo* dfi = dspf_descs_.count(fname) ? &dspf_descs_[fname] : nullptr;
    const DspfRecInfo*  rci = nullptr;
    if (dfi) {
        auto rit = dfi->recIdx.find(node.format);
        if (rit != dfi->recIdx.end()) rci = &dfi->records[rit->second];
    }

    std::string bufName = node.format + "_buf_";
    std::string recBuf  = node.format + "_buf";

    emitIndent(); out_ << "{\n"; indent_++;

    // Copy flat RPG variables → buffer struct (output, both, and hidden
    // fields — hidden still carries a real value, just isn't rendered)
    if (rci) {
        for (const DspfFldInfo& f : rci->fields) {
            emitIndent();
            if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                // string → char buf
                out_ << "strncpy(" << bufName << "." << f.name << ", "
                     << f.rpgName() << ".c_str(), " << f.len << "); "
                     << bufName << "." << f.name << "[" << f.len << "] = '\\0';\n";
            } else if (f.dtype == 'B') {
                out_ << bufName << "." << f.name << " = " << f.rpgName() << ";\n";
            } else {
                out_ << bufName << "." << f.name << " = " << f.rpgName() << ";\n";
            }
        }
    }

    // Pass current indicators then call dspf_exfmt
    emitIndent(); out_ << "{ bool __b[100]; rpg_ind_get(rpg_indicators, __b); dspf_set_indicators(__b, 100); }\n";
    emitIndent(); out_ << "int __dspf_key = dspf_exfmt(\""
                       << node.format << "\", &" << bufName << ");\n";

    // Copy buffer struct → flat RPG variables (input, both, and hidden
    // fields — e.g. SFLRCDNBR HIDDEN needs to be readable after EXFMT)
    if (rci) {
        for (const DspfFldInfo& f : rci->fields) {
            if (f.io == 'O') continue; // only copy back input/both/hidden
            emitIndent();
            if ((f.dtype == 'A' || f.dtype == 'L' || f.dtype == 'T' || f.dtype == 'Z')) {
                out_ << f.rpgName() << " = std::string(" << bufName << "." << f.name
                     << ", strnlen(" << bufName << "." << f.name << ", " << f.len << "));\n";
            } else if (f.dtype == 'B') {
                out_ << f.rpgName() << " = " << bufName << "." << f.name << ";\n";
            } else {
                out_ << f.rpgName() << " = " << bufName << "." << f.name << ";\n";
            }
        }
    }

    // The pressed key's indicator on. Then what the runtime decided for the
    // rest: the record's other key indicators off — only those, as IBM i
    // does; this used to clear every indicator 01-24, whatever the program
    // was using it for — and CHANGE/BLANKS and ERRMSG response indicators.
    emitIndent(); out_ << "if (__dspf_key >= 1 && __dspf_key <= 99) "
                       << "rpg_indicators[__dspf_key] = true;\n";
    emitIndent(); out_ << "{ bool __b[100]; rpg_ind_get(rpg_indicators, __b); dspf_apply_out_indicators(__b, 100); rpg_ind_put(rpg_indicators, __b); }\n";
    uses_indicators_ = true;

    indent_--; emitIndent(); out_ << "}\n";
}

} // namespace rpg
