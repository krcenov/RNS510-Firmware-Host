// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "proto.h"

#include <cstring>
#include <fstream>
#include <sstream>

namespace nav {

namespace {
const char* kMessageBase = "vdo.nav.cfc.messaging.common.Message";   // the header: read separately
const char* kObjectBase = "vdo.nav.cfc.types.Object";                // no fields

std::string simple_name(const std::string& full) {
    size_t k = full.rfind('.');
    return k == std::string::npos ? full : full.substr(k + 1);
}
}  // namespace

// --- values ------------------------------------------------------------------------

const Value* Value::get(const std::string& name) const {
    for (const auto& f : fields)
        if (f.first == name) return &f.second;
    return nullptr;
}

Value& Value::set(const std::string& name, Value v) {
    for (auto& f : fields)
        if (f.first == name) return f.second = std::move(v);
    fields.emplace_back(name, std::move(v));
    return fields.back().second;
}

int64_t Value::int_of(const std::string& name, int64_t dflt) const {
    const Value* v = get(name);
    return v && v->kind == Int ? v->i : dflt;
}

std::string Value::str_of(const std::string& name) const {
    const Value* v = get(name);
    return v && (v->kind == Str || v->kind == Enum) ? v->s : std::string();
}

std::string Value::dump() const {
    switch (kind) {
        case Null: return "null";
        case Int: return std::to_string(i);
        case Real: {
            std::ostringstream o;
            o << d;
            return o.str();
        }
        case Str: return "\"" + s + "\"";
        case Enum: return s;
        case Obj: {
            std::string o = simple_name(s) + "(";
            for (size_t k = 0; k < fields.size(); ++k)
                o += (k ? ", " : "") + fields[k].first + "=" + fields[k].second.dump();
            return o + ")";
        }
        case Arr: {
            std::string o = "[";
            for (size_t k = 0; k < items.size(); ++k) {
                if (k == 8) { o += ", ... " + std::to_string(items.size()) + " items"; break; }
                o += (k ? ", " : "") + items[k].dump();
            }
            return o + "]";
        }
    }
    return "?";
}

Value I(int64_t v) { Value x; x.kind = Value::Int; x.i = v; return x; }
Value B(bool v) { return I(v ? 1 : 0); }
Value R(double v) { Value x; x.kind = Value::Real; x.d = v; return x; }
Value S(std::string v) { Value x; x.kind = Value::Str; x.s = std::move(v); return x; }
Value E(std::string c) { Value x; x.kind = Value::Enum; x.s = std::move(c); return x; }
Value O(const std::string& type, std::initializer_list<std::pair<std::string, Value>> fields) {
    Value x;
    x.kind = Value::Obj;
    x.s = type;
    x.fields.assign(fields.begin(), fields.end());
    return x;
}
Value A(std::vector<Value> items) { Value x; x.kind = Value::Arr; x.items = std::move(items); return x; }

// --- bytes ---------------------------------------------------------------------------

void Writer::i32(int32_t v) {
    for (int k = 0; k < 4; ++k) bytes.push_back(static_cast<uint8_t>((static_cast<uint32_t>(v) >> (8 * k)) & 0xFF));
}
void Writer::i64(int64_t v) {
    for (int k = 0; k < 8; ++k) bytes.push_back(static_cast<uint8_t>((static_cast<uint64_t>(v) >> (8 * k)) & 0xFF));
}
void Writer::str(const std::string& v) {
    i32(static_cast<int32_t>(v.size()));
    bytes.insert(bytes.end(), v.begin(), v.end());
}

uint8_t Reader::u8() {
    if (k_ + 1 > n_) { ok_ = false; return 0; }
    return p_[k_++];
}
int32_t Reader::i32() {
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k) v |= static_cast<uint32_t>(u8()) << (8 * k);
    return static_cast<int32_t>(v);
}
int64_t Reader::i64() {
    uint64_t v = 0;
    for (int k = 0; k < 8; ++k) v |= static_cast<uint64_t>(u8()) << (8 * k);
    return static_cast<int64_t>(v);
}
std::string Reader::str() {
    int32_t n = i32();
    if (n <= 0) return std::string();
    if (static_cast<size_t>(n) > left()) { ok_ = false; return std::string(); }
    std::string s(reinterpret_cast<const char*>(p_ + k_), static_cast<size_t>(n));
    k_ += static_cast<size_t>(n);
    return s;
}

// --- the table ------------------------------------------------------------------------

bool Protocol::load(const char* path, std::string& error) {
    std::ifstream f(path);
    if (!f) { error = "cannot read " + std::string(path); return false; }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream in(line);
        std::string head;
        in >> head;
        if (head == "T" || head == "M") {
            Type t;
            std::string id, field;
            in >> t.name >> id >> t.super;
            if (t.super == "-") t.super.clear();
            if (head == "T") t.class_id = id == "-" ? -1 : std::stoll(id);
            else t.message_id = static_cast<int32_t>(std::stol(id));
            while (in >> field) {
                if (field == "-") continue;
                size_t c = field.find(':');
                if (c == std::string::npos) continue;
                t.fields.push_back({field.substr(0, c), field.substr(c + 1)});
            }
            std::string simple = simple_name(t.name);
            auto s = simple_.find(simple);
            if (s == simple_.end()) simple_[simple] = t.name;
            else if (s->second != t.name) s->second.clear();   // ambiguous: full names only
            if (t.class_id >= 0) class_ids_[t.class_id] = t.name;
            if (head == "M") messages_[t.message_id].push_back(t.name);
            types_[t.name] = std::move(t);
        } else if (head == "P") {
            std::string name;
            PortVersion v;
            in >> name >> v.interface_version >> v.functional >> v.correction;
            ports_[name] = v;
        } else if (head == "E") {
            std::string name, c;
            in >> name;
            auto& e = enums_[name];
            while (in >> c) {
                size_t q = c.find('=');
                if (q != std::string::npos) e[c.substr(0, q)] = static_cast<int32_t>(std::stol(c.substr(q + 1)));
            }
        } else {
            Exchange r;
            std::string rsp_id;
            in >> r.request >> rsp_id >> r.response;
            size_t at = head.find('@');
            if (at == std::string::npos) exchanges_[r.request] = r;
            else exchanges_at_[{r.request, std::stoi(head.substr(at + 1))}] = r;
        }
    }
    if (exchanges_.empty() || types_.empty()) { error = "no requests or types in " + std::string(path); return false; }
    return true;
}

const Type* Protocol::type(const std::string& name) const {
    auto t = types_.find(name);
    if (t != types_.end()) return &t->second;
    auto s = simple_.find(name);
    if (s == simple_.end() || s->second.empty()) return nullptr;
    return &types_.at(s->second);
}

const Type* Protocol::by_class_id(int64_t id) const {
    auto c = class_ids_.find(id);
    return c == class_ids_.end() ? nullptr : &types_.at(c->second);
}

const Type* Protocol::request(int32_t id, const std::vector<std::string>& packages) const {
    auto m = messages_.find(id);
    if (m == messages_.end()) return nullptr;
    for (const std::string& name : m->second) {
        if (!exchanges_.count(name)) continue;
        if (name.compare(0, 12, "vdo.nav.cfc.") == 0) return &types_.at(name);   // the framework's: every port
        for (const auto& p : packages)
            if (name.compare(0, p.size(), p) == 0) return &types_.at(name);
    }
    return nullptr;
}

const Exchange* Protocol::exchange(const std::string& request, int32_t handle) const {
    auto at = exchanges_at_.find({request, handle});
    if (at != exchanges_at_.end()) return &at->second;
    auto r = exchanges_.find(request);
    return r == exchanges_.end() ? nullptr : &r->second;
}

int32_t Protocol::enum_id(const std::string& enum_type, const std::string& constant) const {
    auto e = enums_.find(enum_type);
    if (e == enums_.end()) return 0;
    auto c = e->second.find(constant);
    return c == e->second.end() ? 0 : c->second;
}

std::string Protocol::enum_name(const std::string& enum_type, int32_t id) const {
    auto e = enums_.find(enum_type);
    if (e != enums_.end())
        for (const auto& c : e->second)
            if (c.second == id) return c.first;
    return std::to_string(id);
}

// --- encoding -----------------------------------------------------------------------------

void Protocol::encode_message(Writer& w, const Type& msg, const Value& v, int32_t (*next_handle)()) const {
    encode_fields(w, msg, v, next_handle);
}

void Protocol::encode_fields(Writer& w, const Type& t, const Value& v, int32_t (*next_handle)()) const {
    if (!t.super.empty() && t.super != kMessageBase && t.super != kObjectBase) {
        const Type* base = type(t.super);
        if (base) encode_fields(w, *base, v, next_handle);
    }
    for (const Field& f : t.fields) encode(w, f.code, v.get(f.name), f.name, next_handle);
}

void Protocol::encode(Writer& w, const std::string& code, const Value* v, const std::string& field,
                      int32_t (*next_handle)()) const {
    bool has = v && !v->null();
    switch (code[0]) {
        case 'i':
            if (!has && field.size() > 3 && field.compare(field.size() - 3, 3, "__H") == 0 && next_handle)
                w.i32(next_handle());
            else
                w.i32(has ? static_cast<int32_t>(v->kind == Value::Real ? static_cast<int64_t>(v->d) : v->i) : 0);
            break;
        case 'e': {
            int32_t id = 0;
            if (has) id = v->kind == Value::Enum ? enum_id(code.substr(1), v->s) : static_cast<int32_t>(v->i);
            w.i32(id);
            break;
        }
        case 'l': w.i64(has ? v->i : 0); break;
        case 'h': {
            int64_t x = has ? v->i : 0;
            w.u8(static_cast<uint8_t>(x & 0xFF));
            w.u8(static_cast<uint8_t>((x >> 8) & 0xFF));
            break;
        }
        case 'y': w.u8(static_cast<uint8_t>(has ? v->i : 0)); break;
        case 'b': w.u8(has && v->i ? 1 : 0); break;
        case 'f': {
            float x = has ? static_cast<float>(v->kind == Value::Real ? v->d : static_cast<double>(v->i)) : 0.0f;
            int32_t bits;
            std::memcpy(&bits, &x, 4);
            w.i32(bits);
            break;
        }
        case 'd': {
            double x = has ? (v->kind == Value::Real ? v->d : static_cast<double>(v->i)) : 0.0;
            int64_t bits;
            std::memcpy(&bits, &x, 8);
            w.i64(bits);
            break;
        }
        case 's': w.str(has ? v->s : std::string()); break;
        case 'o': {
            if (!has) { w.u8(1); break; }
            const Type* t = type(v->s.empty() ? code.substr(1) : v->s);
            if (!t) t = type(code.substr(1));
            w.u8(0);
            w.i64(t ? t->class_id : 0);
            if (t) encode_fields(w, *t, *v, next_handle);
            break;
        }
        case 'O': {
            const Type* t = type(code.substr(1));
            if (t) encode_fields(w, *t, has ? *v : Value(), next_handle);
            break;
        }
        case 'a': {
            if (!has) { w.u8(1); break; }
            w.u8(0);
            w.i32(static_cast<int32_t>(v->items.size()));
            for (const Value& x : v->items) encode(w, code.substr(1), &x, std::string(), next_handle);
            break;
        }
        default: break;
    }
}

// --- decoding -----------------------------------------------------------------------------

Value Protocol::decode_message(Reader& r, const Type& msg) const {
    Value v;
    v.kind = Value::Obj;
    v.s = msg.name;
    decode_fields(r, msg, v);
    return v;
}

void Protocol::decode_fields(Reader& r, const Type& t, Value& out) const {
    if (!t.super.empty() && t.super != kMessageBase && t.super != kObjectBase) {
        const Type* base = type(t.super);
        if (base) decode_fields(r, *base, out);
    }
    for (const Field& f : t.fields) {
        if (!r.ok()) return;
        out.set(f.name, decode(r, f.code));
    }
}

Value Protocol::decode(Reader& r, const std::string& code) const {
    switch (code[0]) {
        case 'i': return I(r.i32());
        case 'e': {
            int32_t id = r.i32();
            Value v = E(enum_name(code.substr(1), id));
            v.i = id;
            return v;
        }
        case 'l': return I(r.i64());
        case 'h': {
            int v = r.u8();
            v |= r.u8() << 8;
            return I(static_cast<int16_t>(v));
        }
        case 'y': return I(r.u8());
        case 'b': return B(r.u8() != 0);
        case 'f': {
            int32_t bits = r.i32();
            float x;
            std::memcpy(&x, &bits, 4);
            return R(x);
        }
        case 'd': {
            int64_t bits = r.i64();
            double x;
            std::memcpy(&x, &bits, 8);
            return R(x);
        }
        case 's': return S(r.str());
        case 'o': {
            if (r.u8()) return Value();
            const Type* t = by_class_id(r.i64());
            if (!t) t = type(code.substr(1));
            Value v;
            v.kind = Value::Obj;
            if (t) {
                v.s = t->name;
                decode_fields(r, *t, v);
            }
            return v;
        }
        case 'O': {
            Value v;
            v.kind = Value::Obj;
            const Type* t = type(code.substr(1));
            if (t) {
                v.s = t->name;
                decode_fields(r, *t, v);
            }
            return v;
        }
        case 'a': {
            if (r.u8()) return Value();
            int32_t n = r.i32();
            Value v;
            v.kind = Value::Arr;
            for (int32_t k = 0; k < n && r.ok(); ++k) v.items.push_back(decode(r, code.substr(1)));
            return v;
        }
        default: return Value();
    }
}

}  // namespace nav
