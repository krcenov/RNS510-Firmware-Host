// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The navigation API's wire format, driven by the protocol table that
// fwstub.Setup writes from the user's firmware jars: every type's
// and message's fields in the order the client decodes them. Values are
// trees (Value); encode() / decode() walk a type's layout, so a reply names
// only the fields it sets -- the rest go out as zero, empty or null.
//
// Encoding (little-endian): int 4 bytes, long 8, short 2, byte 1, boolean
// 1, float / double as their bits, string = int length + UTF-8 bytes, enum =
// int id; an object field = is-null flag (boolean), long class id, then the
// object's fields (its base class's first); an array = is-null flag, int
// count, elements.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace nav {

struct Value {
    enum Kind { Null, Int, Real, Str, Enum, Obj, Arr };
    Kind kind = Null;
    int64_t i = 0;
    double d = 0;
    std::string s;                                       // string, enum constant name, or object type
    std::vector<std::pair<std::string, Value>> fields;   // object fields
    std::vector<Value> items;                            // array elements

    bool null() const { return kind == Null; }
    const Value* get(const std::string& name) const;
    Value& set(const std::string& name, Value v);
    int64_t int_of(const std::string& name, int64_t dflt = 0) const;
    std::string str_of(const std::string& name) const;
    std::string dump() const;   // for the log
};

Value I(int64_t v);
Value B(bool v);
Value R(double v);
Value S(std::string v);
Value E(std::string constant);   // an enum constant by name (its field's enum type)
// An object: type = simple class name (unique in the table) or the full one.
Value O(const std::string& type, std::initializer_list<std::pair<std::string, Value>> fields = {});
Value A(std::vector<Value> items);

class Writer {
public:
    void i32(int32_t v);
    void i64(int64_t v);
    void u8(uint8_t v) { bytes.push_back(v); }
    void str(const std::string& v);
    std::vector<uint8_t> bytes;
};

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    int32_t i32();
    int64_t i64();
    uint8_t u8();
    std::string str();
    bool ok() const { return ok_; }
    size_t left() const { return n_ - k_; }

private:
    const uint8_t* p_;
    size_t n_, k_ = 0;
    bool ok_ = true;
};

struct Field {
    std::string name, code;
};
struct Type {
    std::string name;          // full class name
    int64_t class_id = -1;     // types
    int32_t message_id = -1;   // messages
    std::string super;
    std::vector<Field> fields;
};

// A request and the response message the client waits for.
struct Exchange {
    std::string request, response;
};

class Protocol {
public:
    bool load(const char* path, std::string& error);

    const Type* type(const std::string& name) const;     // full or unique simple name
    const Type* by_class_id(int64_t id) const;
    // The request with this id among the message packages `packages` (the port's).
    const Type* request(int32_t id, const std::vector<std::string>& packages) const;
    const Exchange* exchange(const std::string& request, int32_t handle) const;
    // A port type's versions in the user's firmware (its client checks the interface version
    // in the connection ack); null when the table doesn't name it.
    struct PortVersion { int32_t interface_version = 0, functional = 0, correction = 0; };
    const PortVersion* port(const std::string& port_type) const {
        auto it = ports_.find(port_type);
        return it == ports_.end() ? nullptr : &it->second;
    }
    int32_t enum_id(const std::string& enum_type, const std::string& constant) const;
    std::string enum_name(const std::string& enum_type, int32_t id) const;

    // A message: its fields from `v` (missing ones zero / empty / null; ...__H
    // fields get a new handle from next_handle when unset).
    void encode_message(Writer& w, const Type& msg, const Value& v, int32_t (*next_handle)()) const;
    Value decode_message(Reader& r, const Type& msg) const;

private:
    void encode_fields(Writer& w, const Type& t, const Value& v, int32_t (*next_handle)()) const;
    void encode(Writer& w, const std::string& code, const Value* v, const std::string& field,
                int32_t (*next_handle)()) const;
    void decode_fields(Reader& r, const Type& t, Value& out) const;
    Value decode(Reader& r, const std::string& code) const;

    std::map<std::string, Type> types_;                // by full name
    std::map<std::string, std::string> simple_;        // simple name -> full ("" when ambiguous)
    std::map<int64_t, std::string> class_ids_;
    std::map<int32_t, std::vector<std::string>> messages_;   // message id -> classes (ids repeat across ports)
    std::map<std::string, std::map<std::string, int32_t>> enums_;
    std::map<std::string, Exchange> exchanges_;              // request -> response
    std::map<std::string, PortVersion> ports_;               // port type (simple name) -> versions
    std::map<std::pair<std::string, int32_t>, Exchange> exchanges_at_;
};

}  // namespace nav
