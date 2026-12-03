#include <climits>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <fstream>
#include <iostream>
#include <sstream>
#include <set>
#include <string>
#include <sys/stat.h>
#include <cstdlib>
#include "ast.h"
#include "codegen.h"
#include "vscode_config.h"
#include "debug_info.h"
#include "conf.h"
#include "extdesc.h"
#include "fixed_reader.h"

// ---------------------------------------------------------------------------
// Minimal .dspfd JSON loader for the WORKSTN pre-pass
// ---------------------------------------------------------------------------
static std::string dspfd_str(const std::string& src, const std::string& key) {
    // Find "key": "value" in the (pretty-printed) JSON
    std::string pat = "\"" + key + "\": \"";
    auto pos = src.find(pat);
    if (pos == std::string::npos) return "";
    pos += pat.size();
    auto end = src.find('"', pos);
    if (end == std::string::npos) return "";
    return src.substr(pos, end - pos);
}

// Finds `"<KEYWORD>(<arg>)"` inside a field's raw JSON text (i.e. within its
// "keywords" array) and returns <arg>. Plain substring search rather than
// real array-aware parsing, matching this file's existing pragmatic style —
// low risk of a false match since "ALIAS(" only legitimately appears inside
// the keywords array for a field that actually has one.
static std::string dspfd_keywordArg(const std::string& fieldSrc, const std::string& keyword) {
    std::string pat = keyword + "(";
    auto pos = fieldSrc.find(pat);
    if (pos == std::string::npos) return "";
    pos += pat.size();
    auto end = fieldSrc.find(')', pos);
    if (end == std::string::npos) return "";
    return fieldSrc.substr(pos, end - pos);
}

static int dspfd_int(const std::string& src, const std::string& key, size_t fromPos = 0) {
    std::string pat = "\"" + key + "\": ";
    auto pos = src.find(pat, fromPos);
    if (pos == std::string::npos) return 0;
    pos += pat.size();
    bool neg = (pos < src.size() && src[pos] == '-');
    if (neg) pos++;
    int v = 0;
    while (pos < src.size() && isdigit((unsigned char)src[pos])) v = v * 10 + (src[pos++] - '0');
    return neg ? -v : v;
}

static rpg::DspfFileInfo loadDspfDesc(const std::string& path, const std::string& filename) {
    rpg::DspfFileInfo info;
    info.filename = filename;

    std::ifstream f(path);
    if (!f.is_open()) return info;
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string src = ss.str();

    // Find each record block by scanning for "name": "RECNAME" patterns at record level
    // Simple approach: find all occurrences of \"name\" within records[] array
    size_t recsPos = src.find("\"records\":");
    if (recsPos == std::string::npos) return info;

    // Iterate over record objects between the outer "[" and "]"
    size_t arrOpen = src.find('[', recsPos);
    if (arrOpen == std::string::npos) return info;

    size_t pos = arrOpen + 1;
    while (pos < src.size()) {
        // Find next record object "{"
        size_t recOpen = src.find('{', pos);
        if (recOpen == std::string::npos) break;

        // Find matching "}"  — skip nested braces
        int depth = 0;
        size_t recClose = recOpen;
        for (size_t i = recOpen; i < src.size(); i++) {
            if (src[i] == '{') depth++;
            else if (src[i] == '}') { if (--depth == 0) { recClose = i; break; } }
        }
        if (recClose == recOpen) break;

        std::string recSrc = src.substr(recOpen, recClose - recOpen + 1);
        rpg::DspfRecInfo rec;
        rec.name = dspfd_str(recSrc, "name");
        if (rec.name.empty()) { pos = recClose + 1; continue; }

        // Find fields array within this record
        size_t fieldsPos = recSrc.find("\"fields\":");
        if (fieldsPos != std::string::npos) {
            size_t fArrOpen = recSrc.find('[', fieldsPos);
            size_t fPos = fArrOpen + 1;
            while (fPos < recSrc.size()) {
                size_t fOpen = recSrc.find('{', fPos);
                if (fOpen == std::string::npos) break;
                int fd = 0; size_t fClose = fOpen;
                for (size_t i = fOpen; i < recSrc.size(); i++) {
                    if (recSrc[i] == '{') fd++;
                    else if (recSrc[i] == '}') { if (--fd == 0) { fClose = i; break; } }
                }
                if (fClose == fOpen) break;
                std::string fSrc = recSrc.substr(fOpen, fClose - fOpen + 1);
                rpg::DspfFldInfo fld;
                fld.name  = dspfd_str(fSrc, "name");
                fld.alias = dspfd_keywordArg(fSrc, "ALIAS");
                for (auto& c : fld.alias) c = (char)toupper((unsigned char)c);
                fld.dftval = dspfd_keywordArg(fSrc, "DFTVAL");
                if (fld.dftval.size() >= 2 && fld.dftval.front() == '\'' && fld.dftval.back() == '\'') {
                    fld.dftval = fld.dftval.substr(1, fld.dftval.size() - 2);
                }
                std::string type = dspfd_str(fSrc, "type");
                fld.dtype = type.empty() ? 'A' : (char)toupper((unsigned char)type[0]);
                fld.len   = dspfd_int(fSrc, "len");
                fld.dec   = dspfd_int(fSrc, "dec");
                std::string io = dspfd_str(fSrc, "io");
                fld.io    = io.empty() ? 'O' : (char)toupper((unsigned char)io[0]);
                if (fld.len == 0) fld.len = 1;
                if (!fld.name.empty()) rec.fields.push_back(fld);
                fPos = fClose + 1;
            }
        }

        info.recIdx[rec.name] = info.records.size();
        info.records.push_back(std::move(rec));
        pos = recClose + 1;
    }
    return info;
}

// Loads .dspfd descriptors for a caller-supplied list of DCL-F WORKSTN
// file names. Callers extract this list by walking the already-parsed
// AST for DclF nodes with usage=="WORKSTN" — not by re-scanning source
// text — so it works identically regardless of which frontend (free- or
// fixed-format) produced the AST.
static std::map<std::string, rpg::DspfFileInfo>
queryDspfDescs(const std::vector<std::string>& workstnNames, const std::string& src_dir) {
    std::map<std::string, rpg::DspfFileInfo> result;
    for (std::string fname : workstnNames) {
        for (auto& c : fname) c = (char)toupper((unsigned char)c);
        if (result.count(fname)) continue;
        // Look for FNAME.dspfd in source directory
        std::string dspfdPath = src_dir + "/" + fname + ".dspfd";
        struct stat st;
        if (stat(dspfdPath.c_str(), &st) != 0) {
            // Also try lowercase
            std::string lower = fname;
            for (auto& c : lower) c = (char)tolower((unsigned char)c);
            dspfdPath = src_dir + "/" + lower + ".dspfd";
            if (stat(dspfdPath.c_str(), &st) != 0) continue;
        }
        result[fname] = loadDspfDesc(dspfdPath, fname);
    }
    return result;
}

// Content-sniffs source text to decide whether it's classic column-based
// fixed-format RPG or free-format (**FREE, semicolon-terminated). Extension
// is deliberately not consulted — **FREE itself isn't a hard mode switch in
// this compiler either (see tests/test61_no_free.rpgle), so detection stays
// consistent with that philosophy. Rule: on the first substantive (non-blank,
// non-comment) physical line, columns 1-5 are the sequence-number field in
// real fixed-format source (blank or numeric only) — free-format statements
// routinely start in column 1 with non-numeric content. If columns 1-5 look
// like a sequence-number field AND column 6 is one of H/F/D/I/C/O (the
// fixed-format spec-type letter), it's fixed-format.
static bool looksLikeFixedFormat(const std::string& src_text) {
    std::istringstream ss(src_text);
    std::string line;
    while (std::getline(ss, line)) {
        // Strip trailing \r for CRLF source files.
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::string trimmed = line;
        size_t a = trimmed.find_first_not_of(" \t");
        if (a == std::string::npos) continue; // blank line
        trimmed = trimmed.substr(a);
        if (trimmed.empty()) continue;

        if (trimmed[0] == '*') {
            // "**FREE" short-circuits to free-format; any other line
            // starting with '*' in column 1 is a free-format comment.
            std::string upper = trimmed;
            for (auto& c : upper) c = (char)toupper((unsigned char)c);
            if (upper.rfind("**FREE", 0) == 0) return false;
            continue;
        }

        // A compiler directive (/IF, /DEFINE, /COPY, ...) is written the
        // same way in both formats, so it says nothing: the next line
        // decides. A source that opened with one, ahead of its first spec,
        // used to be read as free-format. /FREE and /END-FREE exist only
        // in fixed-format source.
        if (trimmed[0] == '/' && trimmed.size() > 1 && isalpha((unsigned char)trimmed[1])) {
            std::string upper = trimmed;
            for (auto& c : upper) c = (char)toupper((unsigned char)c);
            if (upper.rfind("/FREE", 0) == 0 || upper.rfind("/END-FREE", 0) == 0) return true;
            continue;
        }

        std::string cols1to5 = line.size() >= 5 ? line.substr(0, 5) : line;
        bool seqLooksFixed = true;
        for (char c : cols1to5) {
            if (c != ' ' && !isdigit((unsigned char)c)) { seqLooksFixed = false; break; }
        }
        if (!seqLooksFixed) return false;

        char col6 = line.size() >= 6 ? (char)toupper((unsigned char)line[5]) : ' ';
        return col6 == 'H' || col6 == 'F' || col6 == 'D' ||
               col6 == 'I' || col6 == 'C' || col6 == 'O';
    }
    return false; // empty source: treat as free-format
}

// Walks the (already-parsed) AST for top-level DCL-F statements, building
// the caller-supplied lists queryExternalDescs()/queryDspfDescs() expect.
// DclF only ever appears at program top level in this compiler's grammar
// (both frontends), so a non-recursive scan of program->statements suffices.
// --- Compile-time data (CTDATA) ---------------------------------------
// Compile-time data follows the program's last line. Each section opens with
// a line starting "**CTDATA name" in position 1, or in fixed format "**"
// followed by a blank, and holds the records for one CTDATA array: PERRCD
// elements per record, each as wide as the element (digits for a number).
// A named section loads the array it names; an unnamed one loads the next
// CTDATA array in declaration order, as on IBM i. "**" sections for other
// uses (**FTRANS, **ALTSEQ) are skipped.
struct CtdataSection {
    std::string name;                 // upper-cased; empty for a bare "**"
    std::vector<std::string> records;
};

static std::string upperStr(std::string v) {
    for (auto& c : v) c = (char)toupper((unsigned char)c);
    return v;
}

// Offset in src of the first compile-time data line, or npos.
static size_t ctdataStart(const std::string& src, bool fixed) {
    size_t pos = 0;
    while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        std::string line = src.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        std::string up = upperStr(line);
        if (up.rfind("**CTDATA", 0) == 0) return pos;
        if (fixed && up.rfind("**", 0) == 0 && up.rfind("**FREE", 0) != 0 &&
            (up.size() == 2 || up[2] == ' ' || up[2] == '\r'))
            return pos;
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return std::string::npos;
}

static std::vector<CtdataSection> parseCtdata(const std::string& data) {
    std::vector<CtdataSection> sections;
    bool skipping = false;
    std::istringstream in(data);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("**", 0) == 0) {
            std::string up = upperStr(line);
            skipping = false;
            CtdataSection sec;
            if (up.rfind("**CTDATA", 0) == 0) {
                std::istringstream w(up.substr(8));
                w >> sec.name;
            } else if (up.size() > 2 && up[2] != ' ') {
                skipping = true;      // **FTRANS, **ALTSEQ
                continue;
            }
            sections.push_back(sec);
            continue;
        }
        if (!skipping && !sections.empty()) sections.back().records.push_back(line);
    }
    return sections;
}

// Hands each CTDATA array its elements: PERRCD per record, element-wide.
static void attachCtdata(rpg::Program* program, const std::vector<CtdataSection>& sections) {
    std::vector<rpg::DclS*> arrays;
    for (auto& st : program->statements)
        if (auto* d = dynamic_cast<rpg::DclS*>(st.get()))
            if (d->ctdata) arrays.push_back(d);
    size_t next = 0;
    std::set<rpg::DclS*> loaded;
    for (auto& sec : sections) {
        rpg::DclS* target = nullptr;
        if (!sec.name.empty()) {
            for (auto* d : arrays) if (upperStr(d->name) == sec.name) target = d;
        } else {
            while (next < arrays.size() && loaded.count(arrays[next])) next++;
            if (next < arrays.size()) target = arrays[next++];
        }
        if (!target || loaded.count(target)) continue;
        loaded.insert(target);
        bool numeric = target->type != rpg::RPGType::CHAR && target->type != rpg::RPGType::VARCHAR;
        int width = numeric ? target->digits : target->length;
        if (width <= 0) continue;
        int per = target->perrcd > 0 ? target->perrcd : 1;
        for (auto& rec : sec.records) {
            for (int i = 0; i < per && (int)target->ctdata_elems.size() < target->dim; i++) {
                size_t at = (size_t)i * width;
                std::string elem = at < rec.size() ? rec.substr(at, width) : "";
                elem.resize(width, ' ');
                target->ctdata_elems.push_back(elem);
            }
        }
    }
}

static void collectDclFLists(rpg::Program* program,
                              std::vector<std::pair<std::string, std::string>>& diskFiles,
                              std::vector<std::string>& workstnNames) {
    for (auto& stmt : program->statements) {
        auto* declF = dynamic_cast<rpg::DclF*>(stmt.get());
        if (!declF) continue;
        if (declF->usage == "DISK") {
            diskFiles.emplace_back(declF->name, declF->extdesc);
        } else if (declF->usage == "WORKSTN") {
            workstnNames.push_back(declF->name);
        }
    }
}

#ifdef _WIN32
#  include <direct.h>
#  include <windows.h>
#  define rpgc_realpath(p,b) _fullpath(b, p, PATH_MAX)
#  define rpgc_mkdir(p)      _mkdir(p)
#else
#  define rpgc_realpath(p,b) realpath(p, b)
#  define rpgc_mkdir(p)      mkdir(p, 0755)
#endif

#ifndef RPGC_RUNTIME_DIR
#define RPGC_RUNTIME_DIR "/usr/local/share/rpgc/runtime"
#endif

#ifndef RPGC_VERSION
#define RPGC_VERSION "dev"
#endif

#ifdef _WIN32
   // MSYS2's CLANGARM64 toolchain (used to build rpgc.exe for Windows ARM64)
   // has no g++ at all — invoke whichever compiler actually built this
   // binary so the generated C++ is compiled with a toolchain that exists.
#  if defined(__clang__)
#    define RPGC_CXX     "clang++"
#  else
#    define RPGC_CXX     "g++"
#  endif
#  define RPGC_ODBC_FLAGS " -lodbc32"
#  define RPGC_DSPF_FLAGS " -lpdcurses"
#  define RPGC_DL_FLAGS   ""
#elif defined(__APPLE__)
#  define RPGC_CXX       "clang++"
#  define RPGC_ODBC_FLAGS " -I/opt/homebrew/include -L/opt/homebrew/lib -lodbc"
#  define RPGC_DSPF_FLAGS " -lncurses"
#  define RPGC_DL_FLAGS   ""
#else
#  define RPGC_CXX       "g++"
#  define RPGC_ODBC_FLAGS " -lodbc"
#  define RPGC_DSPF_FLAGS " -lncurses"
// dlopen is in libdl before glibc 2.34, and in libc after (where -ldl is
// an empty stub), so asking for it is right either way.
#  define RPGC_DL_FLAGS   " -ldl"
#endif

// system() on Windows runs the command via `cmd.exe /C <command>`, which has
// a documented quirk: unless the command line is *exactly* one quoted
// executable name, cmd.exe's fallback parsing strips only the very first and
// very last quote characters in the whole string rather than honoring the
// individual quoted segments — corrupting a command with multiple quoted
// paths (like the ones q() produces below) into garbage. Wrapping the whole
// command in one more pair of quotes makes that stripping remove exactly the
// wrapper, leaving the real quoting underneath intact.
static int rpgc_system(const std::string& cmd) {
#ifdef _WIN32
    return system(("\"" + cmd + "\"").c_str());
#else
    return system(cmd.c_str());
#endif
}

// Quote a path for interpolation into a system() command line. Without this,
// any path containing a space — e.g. the default Windows install location
// "C:\Program Files\openrpg\runtime" — gets split into separate arguments
// by cmd.exe/the shell, and the compiler sees a nonsensical fragment.
static std::string q(const std::string& s) { return "\"" + s + "\""; }

#ifdef _WIN32
// Directory containing the currently running rpgc.exe. argv[0] is NOT
// reliable for this on Windows — see the runtime_dir lookup below, which
// hits the same shell-dependent problem — so ask the OS directly.
static std::string rpgc_own_exe_dir() {
    char buf[MAX_PATH];
    DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return "";
    std::string exe_path(buf, len);
    size_t sl = exe_path.find_last_of("/\\");
    return sl != std::string::npos ? exe_path.substr(0, sl) : "";
}
#endif

// Resolve which C++ compiler to invoke for the generated code.
//
// On Windows, check for a toolchain bundled alongside rpgc.exe itself first
// (installer/mingw/bin/<triple>-clang++.exe) — the whole point of bundling
// one is that end users shouldn't need anything external at all.
//
// Otherwise, prefer the compiler this rpgc binary was built with (RPGC_CXX)
// since it's guaranteed to exist in that build's own toolchain, but fall
// back to the other major compiler if that's what's actually on the user's
// PATH instead — e.g. a from-source Windows build, where MinGW GCC and
// LLVM/Clang are installed independently of whichever one happened to
// build rpgc.exe itself. RPGC_CXX_OVERRIDE (or the conventional CXX) lets
// the user force a specific compiler/path, ahead of everything else.
static std::string rpgc_resolve_cxx() {
    if (const char* env = std::getenv("RPGC_CXX_OVERRIDE")) return env;
    if (const char* env = std::getenv("CXX")) return env;

#ifdef _WIN32
    {
        std::string own_dir = rpgc_own_exe_dir();
        if (!own_dir.empty()) {
#  if defined(_M_ARM64) || defined(__aarch64__)
            std::string bundled = own_dir + "/mingw/bin/aarch64-w64-mingw32-clang++.exe";
#  else
            std::string bundled = own_dir + "/mingw/bin/x86_64-w64-mingw32-clang++.exe";
#  endif
            struct stat st;
            if (stat(bundled.c_str(), &st) == 0) return bundled;
        }
    }
#endif

    auto on_path = [](const std::string& cxx) {
#ifdef _WIN32
        std::string cmd = "where " + cxx + " >nul 2>nul";
#else
        std::string cmd = "command -v " + cxx + " >/dev/null 2>&1";
#endif
        return system(cmd.c_str()) == 0;
    };

#if defined(__clang__)
    const char* other = "g++";
#else
    const char* other = "clang++";
#endif

    if (on_path(RPGC_CXX)) return RPGC_CXX;
    if (on_path(other))    return other;
    return RPGC_CXX; // neither found; let the real compile invocation surface the error
}

// Directory for scratch .cpp files generated during compilation.
// /tmp doesn't exist on Windows, so honor the platform's own temp-dir
// convention instead of assuming a Unix layout.
static std::string rpgc_temp_dir() {
#ifdef _WIN32
    const char* t = std::getenv("TEMP");
    if (!t) t = std::getenv("TMP");
    return t ? std::string(t) : std::string(".");
#else
    const char* t = std::getenv("TMPDIR");
    return t ? std::string(t) : std::string("/tmp");
#endif
}

extern FILE* yyin;
extern rpg::Program* get_parsed_program();
extern int get_parse_error_count();
extern void reset_indicator_uses();
extern void check_indicators_defined(rpg::Program* program);

int main(int argc, char* argv[]) {
    if (argc == 2 && (strcmp(argv[1], "-v") == 0 || strcmp(argv[1], "--version") == 0)) {
        std::cout << "rpgc " << RPGC_VERSION << "\n";
        return 0;
    }

    if (argc < 2) {
        std::cerr << "Usage: rpgc <input.rpgle> [-S|-c] [-g [--no-vscode]] [--keep-cpp] [-o output] [file.o ...]\n";
        std::cerr << "  -S             Emit C++ source only, do not compile\n";
        std::cerr << "  -c             Compile to object file, do not link\n";
        std::cerr << "  -shared        Build a program others call: NAME.so/.dylib/.dll\n";
        std::cerr << "  -g             Compile with debug info (for GDB/LLDB/VS Code)\n";
        std::cerr << "  --no-vscode    With -g: do not write .vscode/launch.json or settings.json\n";
        std::cerr << "  --keep-cpp     Keep the intermediate .cpp file after compiling\n";
        std::cerr << "  -o file        Output file (executable, object, or .cpp with -S)\n";
        std::cerr << "  -v, --version  Print version and exit\n";
        std::cerr << "  file.o ...     Additional object files to link\n";
        return 1;
    }

    const char* input_file = nullptr;
    const char* output_file = nullptr;
    bool emit_only = false;
    bool keep_cpp = false;
    bool debug_mode = false;
    bool no_vscode = false;   // the OpenRPG extension needs no .vscode files
    bool compile_only = false;
    bool shared = false;
    std::vector<std::string> extra_objs;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-S") == 0) {
            emit_only = true;
        } else if (strcmp(argv[i], "-c") == 0) {
            compile_only = true;
        } else if (strcmp(argv[i], "-shared") == 0) {
            shared = true;
        } else if (strcmp(argv[i], "-g") == 0) {
            debug_mode = true;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output_file = argv[++i];
        } else if (strcmp(argv[i], "--no-vscode") == 0) {
            no_vscode = true;
        } else if (strcmp(argv[i], "--keep-cpp") == 0) {
            keep_cpp = true;
        } else if (!input_file) {
            input_file = argv[i];
        } else {
            // Extra arguments after the source file: collect .o files for linking
            extra_objs.push_back(argv[i]);
        }
    }

    if (!input_file) {
        std::cerr << "Error: no input file specified.\n";
        return 1;
    }

    // Determine base name from input
    std::string base(input_file);
    auto dot = base.rfind('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    auto slash = base.rfind('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);

    // Load rpgc.conf
    RpgConf conf = RpgConf::load();

    // Read source for pre-pass (extdesc query)
    std::string src_text;
    {
        std::ifstream src_f(input_file);
        if (!src_f) {
            std::cerr << "Error: cannot open " << input_file << "\n";
            return 1;
        }
        std::ostringstream ss;
        ss << src_f.rdbuf();
        src_text = ss.str();
    }

    // Determine source directory for .extdesc cache lookup
    std::string src_dir;
    {
        std::string inp(input_file);
        auto sl = inp.rfind('/');
        src_dir = (sl != std::string::npos) ? inp.substr(0, sl) : ".";
    }

    // Parse first — the pre-passes below need the AST (DclF nodes) rather
    // than raw source text, since fixed-format F-spec syntax can't be
    // regex-matched the way free-format DCL-F could.
    bool is_fixed = looksLikeFixedFormat(src_text);
    rpg::Program* program = nullptr;
    int errors = 0;

    // Compile-time data is not RPG. The fixed-format reader is handed the
    // source without it; the free-format scanner stops at **CTDATA itself.
    std::vector<CtdataSection> ctdata;
    size_t ctdata_at = ctdataStart(src_text, is_fixed);
    if (ctdata_at != std::string::npos) ctdata = parseCtdata(src_text.substr(ctdata_at));

    if (is_fixed) {
        reset_indicator_uses();
        program = rpg::fixed::parseFixedFormat(src_text.substr(0, ctdata_at), input_file);
        errors = get_parse_error_count();
    } else {
        yyin = fopen(input_file, "r");
        if (!yyin) {
            std::cerr << "Error: cannot open " << input_file << "\n";
            return 1;
        }
        program = get_parsed_program();
        fclose(yyin);
        errors = get_parse_error_count();
    }
    if (program) {
        check_indicators_defined(program);
        errors = get_parse_error_count();
    }

    if (errors > 0) {
        std::cerr << errors << " error(s) found. Compilation failed.\n";
        delete program;
        return 1;
    }

    attachCtdata(program, ctdata);

    // Preemptive EXTDESC pass: query DB schema (or read cache)
    std::vector<std::pair<std::string, std::string>> diskFiles;
    std::vector<std::string> workstnNames;
    collectDclFLists(program, diskFiles, workstnNames);
    auto ext_descs = queryExternalDescs(diskFiles, src_dir, conf);

    // Preemptive DSPF pass: load .dspfd descriptor for each DCL-F WORKSTN file
    auto dspf_descs = queryDspfDescs(workstnNames, src_dir);

    // Resolve absolute path to source file for #line directives
    std::string abs_source;
    {
        char buf[PATH_MAX];
        if (rpgc_realpath(input_file, buf)) abs_source = buf;
        else abs_source = input_file;
    }

    // -g: the code the compiler adds around the RPG statements is credited
    // to the generated .cpp (CodeGen::resolveLineMarkers), whose path is only
    // known once it is written.
    auto codeFor = [&](const std::string& cppPath, const std::string& code) {
        if (!debug_mode) return code;
        char buf[PATH_MAX];
        std::string abs = rpgc_realpath(cppPath.c_str(), buf) ? std::string(buf) : cppPath;
        return rpg::CodeGen::resolveLineMarkers(code, abs);
    };

    bool has_rla = !ext_descs.empty();

    bool is_dspf = !dspf_descs.empty();

    // -shared: the program's name -- what a caller's EXTPGM or CALL names --
    // is its source file's, upper-cased, and is the C function exported.
    std::string program_name = base;
    for (auto& c : program_name) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    if (shared) {
        bool ok = !program_name.empty() &&
                  (isalpha((unsigned char)program_name[0]) || program_name[0] == '_');
        for (char c : program_name) if (!isalnum((unsigned char)c) && c != '_') ok = false;
        if (!ok) {
            std::cerr << "Error: -shared: the program is named after its source file, and '"
                      << base << "' is not a usable program name (letters, digits, underscores)\n";
            delete program;
            return 1;
        }
    }

    rpg::CodeGen codegen;
    if (shared) codegen.setSharedProgram(program_name);
    if (debug_mode) codegen.setDebugMode(true, abs_source);
    codegen.setExtFileDescs(std::move(ext_descs));
    codegen.setDspfDescs(std::move(dspf_descs));
    if (!conf.db_dsn.empty()) codegen.setConfDsn(conf.db_dsn);
    std::string cpp_code = codegen.generate(*program);

    // Codegen raises its own diagnostics for anything only the declared
    // types can decide (a MOVE into a numeric field, say) — see
    // report_semantic_error in free_bridge.h.
    errors = get_parse_error_count();
    if (errors > 0) {
        std::cerr << errors << " error(s) found. Compilation failed.\n";
        delete program;
        return 1;
    }

    if (emit_only) {
        // -S: emit C++ only
        std::string cpp_path = output_file ? output_file : base + ".cpp";
        std::ofstream out(cpp_path);
        if (!out) {
            std::cerr << "Error: cannot write to " << cpp_path << "\n";
            delete program;
            return 1;
        }
        out << codeFor(cpp_path, cpp_code);
        delete program;
        return 0;
    }

    // Detect SQL/RLA source: .sqlrpgle extension or source contains DCL-F DISK
    std::string input_str(input_file);
    bool is_sql = false;
    if (input_str.size() >= 9) {
        std::string ext = input_str.substr(input_str.size() - 9);
        for (auto& c : ext) c = tolower(static_cast<unsigned char>(c));
        if (ext == ".sqlrpgle") is_sql = true;
    }
    // Also flag as SQL if any DCL-F DISK file was found (needs ODBC link)
    if (has_rla) is_sql = true;

    // Find runtime headers: check relative to binary, cwd, then install prefix
    auto dir_exists = [](const std::string& path) {
        struct stat st;
        return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    };

    std::string runtime_dir;
#ifdef _WIN32
    // 0) Ask the OS for our own running executable path. argv[0] is NOT
    // reliable for this on Windows: PowerShell passes the fully-resolved
    // path when it finds rpgc via PATH, but cmd.exe (and anything built on
    // it, like the VS Developer Command Prompt) passes back just the bare
    // typed name with no path at all, silently skipping step 1 below.
    {
        std::string bin_dir = rpgc_own_exe_dir();
        if (!bin_dir.empty() && dir_exists(bin_dir + "/runtime"))
            runtime_dir = bin_dir + "/runtime";
    }
#endif
    // 1) Relative to the rpgc binary (e.g. ./runtime when run from source tree)
    std::string self(argv[0]);
    size_t last_slash = self.find_last_of("/\\");
    if (runtime_dir.empty() && last_slash != std::string::npos) {
        std::string bin_dir = self.substr(0, last_slash);
        if (dir_exists(bin_dir + "/runtime"))
            runtime_dir = bin_dir + "/runtime";
    }
    // 2) Current working directory
    if (runtime_dir.empty() && dir_exists("runtime"))
        runtime_dir = "runtime";
    // 3) Installed location (compile-time default)
    if (runtime_dir.empty() && dir_exists(RPGC_RUNTIME_DIR))
        runtime_dir = RPGC_RUNTIME_DIR;

    if (runtime_dir.empty()) {
        std::cerr << "Error: cannot find rpgc runtime headers.\n"
                  << "Looked in: ./runtime, " << RPGC_RUNTIME_DIR << "\n";
        delete program;
        return 1;
    }

    if (compile_only) {
        // -c: transpile then compile to object file, do not link
        std::string obj_path = output_file ? output_file : base + ".o";
        std::string cpp_path = rpgc_temp_dir() + "/" + base + ".cpp";
        {
            std::ofstream out(cpp_path);
            if (!out) {
                std::cerr << "Error: cannot write to " << cpp_path << "\n";
                delete program;
                return 1;
            }
            out << codeFor(cpp_path, cpp_code);
        }
        std::string cmd = q(rpgc_resolve_cxx()) + " -std=c++17 -I" + q(runtime_dir) + " -I" + q(src_dir);
        // The include half of the library flags: the object still has to
        // compile against <sql.h>, which on macOS lives under Homebrew's
        // prefix. Without it an embedded-SQL program failed `-c` outright
        // while building fine without it. The -L/-l half is for linking.
        std::string incs;
        if (is_sql) incs += RPGC_ODBC_FLAGS;
        if (is_dspf) incs += RPGC_DSPF_FLAGS;
        {
            std::istringstream words(incs);
            std::string w;
            while (words >> w)
                if (w.rfind("-I", 0) == 0) cmd += " " + w;
        }
        cmd += " -c -o " + q(obj_path) + " " + q(cpp_path);
        int rc = rpgc_system(cmd);
        if (!debug_mode) std::remove(cpp_path.c_str());
        delete program;
        return rc == 0 ? 0 : 1;
    }

    // Default: compile to executable (or, with -shared, a shared library)
#ifdef _WIN32
    const char* lib_ext = ".dll";
#elif defined(__APPLE__)
    const char* lib_ext = ".dylib";
#else
    const char* lib_ext = ".so";
#endif
    std::string exe_path = output_file ? output_file : shared ? program_name + lib_ext : base;

    // Write C++ to temp file (or kept file)
    std::string cpp_path;
    if (keep_cpp) {
        cpp_path = base + ".cpp";
    } else {
        cpp_path = rpgc_temp_dir() + "/" + base + ".cpp";
    }

    {
        std::ofstream out(cpp_path);
        if (!out) {
            std::cerr << "Error: cannot write to " << cpp_path << "\n";
            delete program;
            return 1;
        }
        out << codeFor(cpp_path, cpp_code);
    }

    std::string cmd = q(rpgc_resolve_cxx()) + " -std=c++17 -I" + q(runtime_dir) + " -I" + q(src_dir);
#ifdef _WIN32
    // Statically link the C++ runtime, same as rpgc.exe's own build (see
    // OpenRPG/Makefile). Without this, a program built with the bundled
    // clang++ dynamically links against libc++.dll/libunwind.dll/
    // libwinpthread-1.dll sitting in mingw/bin — which isn't on PATH, so
    // the compiled program fails to launch with no visible error.
    cmd += " -static";
#endif
    if (debug_mode) {
        cmd += " -g -O0";
    }
    if (shared) {
#ifdef _WIN32
        cmd += " -shared";
#else
        cmd += " -shared -fPIC";
#endif
    }
    // Library flags go AFTER the source and any extra objects. GNU ld
    // resolves left to right and, with --as-needed (the Ubuntu default),
    // discards a library nothing has asked for *yet* — so `-lncurses foo.cpp`
    // links no ncurses at all and foo.cpp's calls come back undefined. Apple's
    // linker is order-independent, which is why this only ever showed up on
    // Linux. tests/run_tests.sh has appended ODBC_FLAGS last for the same
    // reason since it started compiling SQL tests by hand.
    std::string libs;
    if (is_sql) {
        libs += RPGC_ODBC_FLAGS;
    }
    if (is_dspf) {
        libs += RPGC_DSPF_FLAGS;
    }
    if (codegen.usesProgramCalls()) libs += RPGC_DL_FLAGS;
    cmd += " -o " + q(exe_path) + " " + q(cpp_path);
    for (const auto& obj : extra_objs) cmd += " " + q(obj);
    cmd += libs;
    int rc = rpgc_system(cmd);

    // Under -g the .cpp stays: the debug info points into it for the code
    // the compiler adds around the RPG statements.
    if (!keep_cpp && !debug_mode) {
        std::remove(cpp_path.c_str());
    }

    if (rc != 0) {
        std::cerr << "C++ compilation failed.\n";
        delete program;
        return 1;
    }

    // The program's variables as RPG declares them, for a debugger front end
    // (src/debug_info.h): <program>.rpgdbg, next to the program.
    if (debug_mode) {
        std::ofstream dbg(exe_path + ".rpgdbg", std::ios::binary | std::ios::trunc);
        if (dbg) dbg << rpgc::debugInfoJson(*program, abs_source);
        if (!dbg) std::cerr << "rpgc: warning: could not write " << exe_path << ".rpgdbg\n";
    }

    // Generate .vscode/launch.json for VS Code debugging
    if (debug_mode && !no_vscode) {
        // Resolve absolute path to the output binary
        std::string abs_exe;
        {
            char buf[PATH_MAX];
            if (rpgc_realpath(exe_path.c_str(), buf)) abs_exe = buf;
            else abs_exe = exe_path;
        }

        // Create .vscode directory if needed
        struct stat st;
        if (stat(".vscode", &st) != 0) {
            rpgc_mkdir(".vscode");
        }

        // CodeLLDB on every platform. The compilers rpgc drives write DWARF
        // debug information, Windows' bundled llvm-mingw clang included;
        // Windows used to get "cppvsdbg", the Visual Studio debugger, which
        // reads only PDB, so it could not map the program to its .rpgle.
        // A configuration an earlier rpgc wrote with it is corrected.
        std::string dbg_type = "lldb";
        std::string dbg_ext_name = "CodeLLDB (vadimcn.vscode-lldb)";

        // launch.json: this program's configuration is added, or brought up
        // to date, next to any others -- it used to replace the whole file,
        // so only the last program compiled could be debugged.
        std::string cfgName = "Debug " + base;
        switch (rpgc::upsertLaunchConfig(".vscode/launch.json", cfgName, dbg_type, abs_exe, "cppvsdbg")) {
            case rpgc::VscodeEdit::Created:
            case rpgc::VscodeEdit::Updated:
                std::cerr << "Debug configuration \"" << cfgName << "\" written to .vscode/launch.json\n";
                break;
            case rpgc::VscodeEdit::Unchanged:
                break;
            case rpgc::VscodeEdit::Unreadable:
                std::cerr << "rpgc: warning: .vscode/launch.json is not JSON rpgc can read; left as it is. "
                             "Add a \"" << dbg_type << "\" launch configuration for " << abs_exe << "\n";
                break;
        }

        // settings.json: VS Code sets breakpoints only in languages an
        // extension declares can have them, and none declares RPG; this lets
        // them be set in a .rpgle file. A value the user set is kept.
        bool everywhere = true;
        switch (rpgc::ensureBoolSetting(".vscode/settings.json", "debug.allowBreakpointsEverywhere",
                                        true, &everywhere)) {
            case rpgc::VscodeEdit::Created:
            case rpgc::VscodeEdit::Updated:
                std::cerr << "\"debug.allowBreakpointsEverywhere\": true added to .vscode/settings.json "
                             "(lets VS Code set breakpoints in .rpgle files)\n";
                break;
            case rpgc::VscodeEdit::Unchanged:
                if (!everywhere)
                    std::cerr << "rpgc: warning: .vscode/settings.json sets \"debug.allowBreakpointsEverywhere\" "
                                 "to false, so VS Code will not set breakpoints in .rpgle files\n";
                break;
            case rpgc::VscodeEdit::Unreadable:
                std::cerr << "rpgc: warning: .vscode/settings.json is not JSON rpgc can read; left as it is. "
                             "Add \"debug.allowBreakpointsEverywhere\": true to set breakpoints in .rpgle files\n";
                break;
        }
        std::cerr << "Install the " << dbg_ext_name << " extension in VS Code, then press F5 to debug.\n";
    }

    delete program;
    return 0;
}
