// Columns (E12 without a server) and their projection.

#include "mongodb_tests.h"

#include "eta/mongodb/mongodb_columns.h"
#include "eta/runtime/string_view.h"
#include "eta/runtime/types/types.h"

#include <mongoc/mongoc.h>

#include <memory>
#include <string>
#include <vector>

namespace {

using namespace eta::mongodb_sidecar;
using mongodb_tests::expect;
namespace nb = eta::runtime::nanbox;
namespace types = eta::runtime::types;
using eta::runtime::memory::heap::ObjectKind;

/// "type: v v v" for the column `path` of these documents.
std::string column(const std::string& path, const std::vector<const char*>& documents,
                   const bool torture = false) {
    mongodb_tests::TestRuntime rt;
    rt.heap.set_gc_torture(torture);
    Column column(path);
    for (const char* json : documents) {
        bson_error_t error;
        const BsonPtr doc(bson_new_from_json(reinterpret_cast<const std::uint8_t*>(json), -1, &error));
        expect(doc != nullptr, std::string("bad test document: ") + json);
        column.add(doc.get());
    }
    ValueBuilder builder(rt.binding);
    const auto built = column.build(builder);
    if (!built) return "failed";

    const auto cons = [&](const nb::LispVal v) {
        return rt.heap.try_get_as<ObjectKind::Cons, types::Cons>(nb::ops::payload(v));
    };
    const auto text = [&](const nb::LispVal v) {
        return std::string(*rt.intern_table.get_string(nb::ops::payload(v)));
    };
    const auto* name = cons(*built);
    const auto* type = cons(name->cdr);
    expect(text(name->car) == path, "a column should have its path as its name");
    std::string out = text(type->car) + ":";
    const auto* values =
        rt.heap.try_get_as<ObjectKind::Vector, types::Vector>(nb::ops::payload(cons(type->cdr)->car));
    for (const auto value : values->elements) {
        if (value == nb::False) { out += " #f"; continue; }
        const auto number = eta::runtime::classify_numeric(value, rt.heap);
        if (number.is_fixnum()) out += " " + std::to_string(number.int_val);
        else if (number.is_flonum()) out += " f" + std::to_string(number.float_val).substr(0, 4);
        else out += " '" + text(value) + "'";
    }
    return out;
}

void test_types() {
    const auto is = [](const std::string& path, const std::vector<const char*>& documents,
                       const std::string& expected) {
        for (const bool torture : {false, true}) {
            const std::string got = column(path, documents, torture);
            expect(got == expected, "column " + path + ": expected \"" + expected + "\", got \"" + got + "\"");
        }
    };
    is("a", {}, "string:");
    is("a", {"{}", R"({"a": null})"}, "string: #f #f");
    is("a", {R"({"a": 1})", "{}", R"({"a": {"$numberLong": "9007199254740993"}})"},
       "int: 1 #f 9007199254740993");
    is("a", {"{}", R"({"a": 1})", R"({"a": 2.5})", R"({"a": 3})"}, "double: #f f1.00 f2.50 f3.00");
    is("a", {R"({"a": {"$date": {"$numberLong": "5"}}})", "{}"}, "date: 5 #f");
    is("a", {R"({"a": {"$date": {"$numberLong": "5"}}})", R"({"a": 1})"}, "string: '5' '1'");
    is("a", {R"({"a": 1})", R"({"a": "x"})", R"({"a": true})", "{}", R"({"a": 2.0})"},
       "string: '1' 'x' 'true' #f '2.0'");
    is("a", {R"({"a": {"$oid": "66e0c4a1f2b3c4d5e6f70819"}})", R"({"a": {"$numberDecimal": "1.10"}})",
             R"({"a": [1, "b"]})", R"({"a": {"b : c": 1}})"},
       R"(string: '66e0c4a1f2b3c4d5e6f70819' '1.10' '[ 1, "b" ]' '{ "b : c" : 1 }')");
    is("a.b", {R"({"a": {"b": 1}})", R"({"a": 2})", R"({"a": {}})"}, "int: 1 #f #f");
    is("a.1.b", {R"({"a": [{"b": 1}, {"b": 2}]})", R"({"a": []})"}, "int: 2 #f");
}

void test_projection() {
    const auto is = [](const std::vector<std::string>& paths, const std::string& expected) {
        const std::unique_ptr<char, void (*)(void*)> json(
            bson_as_relaxed_extended_json(columns_projection(paths).get(), nullptr), &bson_free);
        expect(json.get() == expected, "expected the projection " + expected + ", got " + json.get());
    };
    is({"a", "b.c"}, R"({ "a" : 1, "b.c" : 1, "_id" : 0 })");
    is({"_id", "a"}, R"({ "_id" : 1, "a" : 1 })");
    is({"_id.x"}, R"({ "_id.x" : 1 })");
    is({"a.0.b", "a.1.b"}, R"({ "a.b" : 1, "_id" : 0 })");  // the elements come whole
    is({"a.b", "a", "ab"}, R"({ "a" : 1, "ab" : 1, "_id" : 0 })");
    is({"0"}, R"({ "0" : 1, "_id" : 0 })");
}

} // namespace

void mongodb_tests::columns_tests(const std::string&) {
    test_types();
    test_projection();
}
