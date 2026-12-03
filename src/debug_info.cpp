#include "debug_info.h"
#include "vscode_config.h"   // jsonEscape
#include <map>
#include <sstream>

using namespace rpg;

namespace rpgc {
namespace {

const char* typeName(RPGType t) {
    switch (t) {
        case RPGType::CHAR:      return "CHAR";
        case RPGType::VARCHAR:   return "VARCHAR";
        case RPGType::INT10:     return "INT";
        case RPGType::PACKED:    return "PACKED";
        case RPGType::ZONED:     return "ZONED";
        case RPGType::IND:       return "IND";
        case RPGType::DATE:      return "DATE";
        case RPGType::TIME:      return "TIME";
        case RPGType::TIMESTAMP: return "TIMESTAMP";
        case RPGType::POINTER:   return "POINTER";
        case RPGType::UNS:       return "UNS";
        case RPGType::FLOAT4:
        case RPGType::FLOAT8:    return "FLOAT";
        case RPGType::BINDEC:    return "BINDEC";
        case RPGType::UCS2:      return "UCS2";
        case RPGType::OBJECT:    return "OBJECT";
    }
    return "UNKNOWN";
}

struct Field {
    std::string type;
    int length = 0, digits = 0, decimals = 0, dim = 0;
    std::string ds;
    bool isConst = false, parameter = false;
};

std::string q(const std::string& s) { return "\"" + jsonEscape(s) + "\""; }

std::string fieldJson(const Field& f) {
    std::ostringstream o;
    o << "{";
    bool first = true;
    auto sep = [&]() { if (!first) o << ", "; first = false; };
    if (!f.type.empty()) { sep(); o << "\"type\": " << q(f.type); }
    if (f.length)   { sep(); o << "\"length\": " << f.length; }
    if (f.digits)   { sep(); o << "\"digits\": " << f.digits; }
    if (f.decimals) { sep(); o << "\"decimals\": " << f.decimals; }
    if (f.dim)      { sep(); o << "\"dim\": " << f.dim; }
    if (!f.ds.empty()) { sep(); o << "\"ds\": " << q(f.ds); }
    if (f.isConst)   { sep(); o << "\"const\": true"; }
    if (f.parameter) { sep(); o << "\"parameter\": true"; }
    o << "}";
    return o.str();
}

Field scalar(RPGType t, int length, int digits, int decimals, int dim) {
    Field f;
    f.type = typeName(t);
    f.length = length;
    f.decimals = decimals;
    f.dim = dim;
    if (t == RPGType::PACKED || t == RPGType::ZONED || t == RPGType::BINDEC)
        f.digits = digits > 0 ? digits : length;
    else if (t == RPGType::INT10 || t == RPGType::UNS)
        f.digits = digits > 0 ? digits : length > 0 ? length : 10;
    return f;
}

struct Structure {
    bool qualified = true;
    std::vector<std::pair<std::string, Field>> fields;
};

class Collector {
public:
    std::map<std::string, std::vector<std::pair<std::string, Field>>> scopes;
    std::map<std::string, Structure> structures;
    std::map<std::string, const DclDS*> dsByName;

    void program(Program& p) {
        // Every data structure first, so a LIKEDS can name one declared
        // later, or in a procedure.
        for (auto& s : p.statements) indexDs(s.get());
        auto& globals = scopes[""];
        for (auto& s : p.statements) {
            if (auto* proc = dynamic_cast<DclProc*>(s.get())) procedure(*proc);
            else declaration(s.get(), globals);
        }
    }

private:
    void indexDs(Statement* s) {
        if (auto* ds = dynamic_cast<DclDS*>(s)) dsByName[ds->name] = ds;
        if (auto* proc = dynamic_cast<DclProc*>(s))
            for (auto& b : proc->body) indexDs(b.get());
    }

    // The data structure whose subfields lay `ds` out: itself, or what
    // LIKEDS names (followed through a chain of them).
    const DclDS* layoutOf(const DclDS* ds) {
        for (int guard = 0; ds && !ds->like_ds.empty() && guard < 32; guard++) {
            auto it = dsByName.find(ds->like_ds);
            if (it == dsByName.end()) break;
            ds = it->second;
        }
        return ds;
    }

    std::string structure(const std::string& name) {
        auto it = dsByName.find(name);
        if (it == dsByName.end()) return "";
        const DclDS* ds = layoutOf(it->second);
        if (!structures.count(ds->name)) {
            structures[ds->name];   // before the fields: a field may refer back to it
            Structure st;
            st.qualified = ds->qualified;
            for (auto& f : ds->fields) {
                Field fld = f.likeds.empty()
                    ? scalar(f.type, f.length, f.digits, f.decimals, f.dim)
                    : Field{};
                if (!f.likeds.empty()) { fld.ds = structure(f.likeds); fld.dim = f.dim; }
                st.fields.emplace_back(f.name, fld);
            }
            structures[ds->name] = std::move(st);
        }
        return ds->name;
    }

    void declaration(Statement* s, std::vector<std::pair<std::string, Field>>& scope) {
        if (auto* d = dynamic_cast<DclS*>(s)) {
            if (d->is_template) return;
            scope.emplace_back(d->name, scalar(d->type, d->length, d->digits, d->decimals, d->dim));
        } else if (auto* c = dynamic_cast<DclC*>(s)) {
            Field f;
            f.isConst = true;
            if (dynamic_cast<StringLiteral*>(c->value.get())) f.type = "CHAR";
            scope.emplace_back(c->name, f);
        } else if (auto* ds = dynamic_cast<DclDS*>(s)) {
            if (ds->is_template) return;
            Field f;
            f.ds = structure(ds->name);
            f.dim = ds->dim;
            scope.emplace_back(ds->name, f);
        }
    }

    void procedure(DclProc& proc) {
        auto& scope = scopes[proc.name];
        for (auto& p : proc.interface.params) {
            Field f = p.likeds.empty()
                ? scalar(p.type, p.length, p.digits, p.decimals, 0)
                : Field{};
            if (!p.likeds.empty()) f.ds = structure(p.likeds);
            f.parameter = true;
            scope.emplace_back(p.name, f);
        }
        for (auto& b : proc.body) {
            if (auto* inner = dynamic_cast<DclProc*>(b.get())) procedure(*inner);
            else declaration(b.get(), scope);
        }
    }
};

void writeFields(std::ostringstream& o, const std::vector<std::pair<std::string, Field>>& fields,
                 const std::string& indent) {
    for (size_t i = 0; i < fields.size(); i++)
        o << indent << q(fields[i].first) << ": " << fieldJson(fields[i].second)
          << (i + 1 < fields.size() ? "," : "") << "\n";
}

} // namespace

std::string debugInfoJson(Program& program, const std::string& source) {
    Collector c;
    c.program(program);
    std::ostringstream o;
    o << "{\n  \"version\": 1,\n  \"source\": " << q(source) << ",\n  \"scopes\": {\n";
    size_t n = 0;
    for (auto& [name, fields] : c.scopes) {
        o << "    " << q(name) << ": {\n";
        writeFields(o, fields, "      ");
        o << "    }" << (++n < c.scopes.size() ? "," : "") << "\n";
    }
    o << "  },\n  \"structures\": {\n";
    n = 0;
    for (auto& [name, st] : c.structures) {
        o << "    " << q(name) << ": {\n      \"qualified\": " << (st.qualified ? "true" : "false")
          << ",\n      \"fields\": {\n";
        writeFields(o, st.fields, "        ");
        o << "      }\n    }" << (++n < c.structures.size() ? "," : "") << "\n";
    }
    o << "  }\n}\n";
    return o.str();
}

} // namespace rpgc
