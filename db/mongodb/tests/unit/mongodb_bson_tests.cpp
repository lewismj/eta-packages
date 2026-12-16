// The codec (U1-U4 in the plan). Needs no server.

#include "mongodb_tests.h"

#include "eta/mongodb/mongodb_bson.h"
#include "eta/mongodb/mongodb_options.h"
#include "eta/runtime/factory.h"
#include "eta/runtime/hash_table_ops.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace {

namespace nb = eta::runtime::nanbox;
namespace types = eta::runtime::types;
namespace factory = eta::runtime::memory::factory;
using namespace eta::mongodb_sidecar;
using eta::runtime::memory::heap::ObjectKind;
using mongodb_tests::expect;
using mongodb_tests::TestRuntime;
using nb::LispVal;

BsonPtr from_json(const std::string& json) {
    bson_error_t error{};
    BsonPtr doc(bson_new_from_json(
        reinterpret_cast<const std::uint8_t*>(json.data()), static_cast<ssize_t>(json.size()), &error));
    expect(doc != nullptr, "test JSON should parse: " + std::string(error.message) + ": " + json);
    return doc ? std::move(doc) : BsonPtr(bson_new());
}

std::string to_json(const bson_t* doc) {
    char* text = bson_as_canonical_extended_json(doc, nullptr);
    std::string out = text != nullptr ? text : "(invalid)";
    bson_free(text);
    return out;
}

/// Every type in the plan's table, with the values that are easy to get wrong.
BsonPtr all_types() {
    BsonPtr doc = from_json(R"json({
        "z": {"$numberInt": "1"}, "a": {"$numberInt": "-2147483648"},
        "long": {"$numberLong": "5"}, "big": {"$numberLong": "9223372036854775807"},
        "small": {"$numberLong": "-9223372036854775808"},
        "past47": {"$numberLong": "70368744177664"},
        "whole": {"$numberDouble": "2.0"}, "neg0": {"$numberDouble": "-0.0"},
        "inf": {"$numberDouble": "Infinity"}, "tiny": {"$numberDouble": "5e-324"},
        "text": "héllo ☃", "empty": "", "nul": "a\u0000b", "": "empty key",
        "t": true, "f": false, "null": null,
        "oid": {"$oid": "66e0c4a1f2b3c4d5e6f70819"},
        "date": {"$date": {"$numberLong": "-1"}},
        "dec": {"$numberDecimal": "1.10"}, "decnan": {"$numberDecimal": "NaN"},
        "bin": {"$binary": {"base64": "AAEC/w==", "subType": "00"}},
        "bin2": {"$binary": {"base64": "AAEC", "subType": "02"}},
        "uuid": {"$binary": {"base64": "AAECAwQFBgcICQoLDA0ODw==", "subType": "04"}},
        "binempty": {"$binary": {"base64": "", "subType": "80"}},
        "ts": {"$timestamp": {"t": 4294967295, "i": 1}},
        "re": {"$regularExpression": {"pattern": "^a/b\"", "options": "im"}},
        "min": {"$minKey": 1}, "max": {"$maxKey": 1}, "undef": {"$undefined": true},
        "sym": {"$symbol": "s } :"}, "code": {"$code": "f(){}"},
        "scope": {"$code": "g()", "$scope": {"x": {"$numberInt": "1"}}},
        "ptr": {"$dbPointer": {"$ref": "db.c", "$id": {"$oid": "66e0c4a1f2b3c4d5e6f70819"}}},
        "arr": [{"$numberInt": "1"}, [], {}, [{"k": null}]], "doc": {"b": {}, "a": {"c": []}},
        "$weird.key": {"$numberInt": "1"}
    })json");
    return doc;
}

/// U1: reading and writing back gives the same bytes.
void test_round_trip() {
    TestRuntime rt;
    const BsonPtr doc = all_types();
    ValueBuilder builder(rt.binding);
    const auto value = decode_document(builder, doc.get(), {.ordered = true, .exact_types = true});
    expect(value.has_value(), "every type should decode");
    if (!value) return;
    const auto back = encode_document(rt.binding, *value, "doc");
    expect(back.has_value(), "every type should encode: " + (back ? "" : back.error().message));
    if (!back) return;
    expect(bson_equal(doc.get(), back->get()),
           "a round trip should be exact:\n  " + to_json(doc.get()) + "\n  " + to_json(back->get()));
}

struct Builder {
    TestRuntime rt;
    ValueBuilder b{rt.binding};

    LispVal str(const std::string& s) { return *b.string(s); }
    LispVal sym(const std::string& s) { return *b.symbol(s); }
    LispVal num(const std::int64_t n) { return *b.integer(n); }
    LispVal vec(std::vector<LispVal> v) { return *b.vector(std::move(v)); }
    LispVal map(const std::vector<std::pair<LispVal, LispVal>>& e) { return *b.hash_map(e); }
    LispVal list(const std::vector<LispVal>& v) {
        LispVal out = nb::Nil;
        for (auto i = v.rbegin(); i != v.rend(); ++i) out = *b.cons(*i, out);
        return out;
    }
    LispVal field(const std::string& name, const LispVal v) { return map({{str(name), v}}); }
    LispVal procedure() {
        return b.keep(*factory::make_primitive(
            rt.heap, types::PrimitiveFunc{}, 0));
    }

    bson_type_t type_of(const LispVal v) {
        const auto doc = encode_document(rt.binding, field("x", v), "doc");
        expect(doc.has_value(), "the value should encode");
        bson_iter_t iter;
        if (!doc || !bson_iter_init_find(&iter, doc->get(), "x")) return BSON_TYPE_EOD;
        return bson_iter_type(&iter);
    }
    std::string json(const LispVal v, const EncodeOptions options = {}) {
        const auto doc = encode_document(rt.binding, v, "doc", options);
        return doc ? to_json(doc->get()) : "error: " + doc.error().message;
    }
    void rejects(const LispVal v, const std::string& message) {
        const auto doc = encode_document(rt.binding, v, "doc");
        expect(!doc && doc.error().message == message,
               "expected \"" + message + "\", got \""
                   + (doc ? to_json(doc->get()) : doc.error().message) + "\"");
    }
};

/// U2: the number types.
void test_numbers() {
    Builder t;
    expect(t.type_of(*t.b.flonum(2.0)) == BSON_TYPE_DOUBLE, "2.0 should be stored as a double");
    expect(t.type_of(*t.b.flonum(std::nan(""))) == BSON_TYPE_DOUBLE, "NaN should be a double");
    expect(t.type_of(t.num(2)) == BSON_TYPE_INT32, "2 should be stored as an int32");
    expect(t.type_of(t.num(2147483647)) == BSON_TYPE_INT32, "2^31-1 should be an int32");
    expect(t.type_of(t.num(2147483648)) == BSON_TYPE_INT64, "2^31 should be an int64");
    expect(t.type_of(t.num(std::numeric_limits<std::int64_t>::max())) == BSON_TYPE_INT64
               && t.type_of(t.num(std::numeric_limits<std::int64_t>::min())) == BSON_TYPE_INT64,
           "the int64 limits should be int64s");
    expect(t.type_of(t.vec({t.sym("mongo:int64"), t.num(2)})) == BSON_TYPE_INT64,
           "(mongo:int64 2) should be an int64");

    // Without exact-types, a small int64 is an ordinary integer.
    const BsonPtr five = from_json(R"({"n": {"$numberLong": "5"}})");
    bson_iter_t iter;
    bson_iter_init_find(&iter, five.get(), "n");
    expect(*decode_value(t.b, &iter) == t.num(5), "an int64 5 should read as 5");
}

void test_shapes() {
    Builder t;
    expect(t.json(t.map({{t.str("b"), t.num(1)}, {t.sym("a"), t.num(2)}, {t.str("c"), nb::Nil}}))
               == R"({ "a" : { "$numberInt" : "2" }, "b" : { "$numberInt" : "1" }, "c" : null })",
           "a hash map's keys should be written in sorted order");
    const LispVal alist = t.list({*t.b.cons(t.str("b"), t.num(1)), *t.b.cons(t.sym("a"), t.num(2))});
    expect(t.json(alist) == R"({ "b" : { "$numberInt" : "1" }, "a" : { "$numberInt" : "2" } })",
           "an alist should keep its order");
    expect(t.json(t.field("x", t.list({t.sym("a"), alist}))).find(R"("x" : [ "a", { "b")")
               != std::string::npos,
           "a list that is not an alist should be an array");
    expect(t.json(nb::Nil, {.nil_is_empty = true}) == "{ }", "'() should be allowed where it means none");
    expect(t.json(t.vec({alist}), {.allow_array = true}).starts_with(R"({ "0" : { "b")"),
           "a pipeline should be allowed where one is accepted");
    expect(encode_document(t.rt.binding, t.field("a", t.num(1)), "sort", {.order_matters = true}).has_value()
               && encode_document(t.rt.binding, alist, "sort", {.order_matters = true}).has_value(),
           "a one-key hash map or an alist should be accepted where order matters");
    const auto unordered = encode_document(
        t.rt.binding, t.map({{t.str("a"), t.num(1)}, {t.str("b"), t.num(1)}}), "sort", {.order_matters = true});
    expect(!unordered && unordered.error().ambiguous_order,
           "a hash map with two keys should be refused where order matters");

    const LispVal two = t.map({{t.str("a"), t.num(1)}, {t.str("b"), t.num(1)}});
    const auto ambiguous = [&](const LispVal value, const EncodeOptions options) {
        const auto result = encode_document(t.rt.binding, value, "x", options);
        return !result && result.error().ambiguous_order;
    };
    const LispVal window = t.vec({t.field("$setWindowFields", t.field("sortBy", two))});
    expect(ambiguous(t.vec({t.field("$sort", two)}), {.pipeline = true})
               && ambiguous(window, {.pipeline = true})
               && ambiguous(t.field("$push", t.field("a", t.field("$sort", two))), {.allow_array = true}),
           "a two-key hash map should be refused under $sort, and sortBy in a pipeline");
    expect(!ambiguous(t.field("sortBy", two), {}) && !ambiguous(t.vec({t.field("$sort", alist)}), {.pipeline = true}),
           "sortBy should be an ordinary field outside a pipeline, and alists allowed");
    expect(!encode_document(t.rt.binding, t.field("$match", two), "pipeline", {.pipeline = true}).has_value(),
           "a pipeline should be a vector of stages");

    const BsonPtr doc = from_json(R"({"e": {}, "a": [1]})");
    const LispVal value = *decode_document(t.b, doc.get(), {.ordered = true});
    expect(t.json(value) == to_json(doc.get()), "an empty document should stay one when ordered");
}

/// U4: what cannot be stored names its path.
void test_invalid() {
    Builder t;
    t.rejects(t.num(1), "doc: must be a hash map or an alist with string or symbol keys");
    t.rejects(nb::Nil, "doc: must be a hash map or an alist with string or symbol keys");
    t.rejects(t.field("fills", t.vec({nb::Nil, t.field("px", t.procedure())})),
              "doc.fills[1].px: cannot store a procedure");
    t.rejects(t.field("c", *nb::ops::encode(U'x')), "doc.c: cannot store a character; use a string");
    t.rejects(t.field("s", t.str("\xff\xfe")), "doc.s: the string is not valid UTF-8");
    t.rejects(t.field(std::string("a\0b", 3), nb::Nil),
              "doc.?: the key is not valid UTF-8, or contains a NUL");
    t.rejects(t.map({{t.num(1), nb::Nil}}), "doc: has a key that is not a string or a symbol");
    t.rejects(t.map({{t.str("a"), nb::Nil}, {t.sym("a"), nb::Nil}}),
              "doc: has the key \"a\" twice, as a string and as a symbol");
    t.rejects(t.field("p", *t.b.cons(t.num(1), t.num(2))), "doc.p: cannot store a pair that is not a list");

    for (int length = 1; length <= 5; ++length) {  // cycles of every parity
        std::vector<LispVal> cells{*t.b.cons(t.num(1), nb::Nil)};
        for (int i = 1; i < length; ++i) cells.push_back(*t.b.cons(t.num(1), cells.back()));
        t.rt.heap.try_get_as<ObjectKind::Cons, types::Cons>(nb::ops::payload(cells.front()))->cdr =
            cells.back();
        t.rejects(t.field("l", cells.back()), "doc.l: the list is cyclic");
    }
    const LispVal self = t.vec({nb::Nil, nb::Nil});
    auto* elements =
        &t.rt.heap.try_get_as<ObjectKind::Vector, types::Vector>(nb::ops::payload(self))->elements;
    (*elements)[0] = (*elements)[1] = self;
    const auto cyclic = encode_document(t.rt.binding, t.field("v", self), "doc");
    expect(!cyclic && cyclic.error().message.ends_with("is nested more than 100 levels deep"),
           "a vector that contains itself should be refused");

    // Shared, not cyclic: 2^60 elements if written out.
    LispVal shared = t.vec({t.num(1)});
    for (int i = 0; i < 60; ++i) shared = t.vec({shared, shared});
    const auto huge = encode_document(t.rt.binding, t.field("v", shared), "doc");
    expect(!huge && huge.error().message.ends_with("is too large for a MongoDB document"),
           "a value that expands without limit should be refused");

    const auto nested = [&](const int levels) {
        LispVal v = t.field("x", nb::Nil);
        for (int i = 1; i < levels; ++i) v = t.field("x", v);
        return v;
    };
    expect(encode_document(t.rt.binding, nested(100), "doc").has_value()
               && !encode_document(t.rt.binding, nested(101), "doc"),
           "100 levels should be allowed, and 101 refused");

    const LispVal bytes = *t.b.bytes(reinterpret_cast<const std::uint8_t*>("abc"), 3);
    const struct { const char* tag; std::vector<LispVal> parts; } malformed[] = {
        {"mongo:oid", {}}, {"mongo:oid", {bytes}}, {"mongo:oid", {t.str("66e0c4a1f2b3c4d5e6f70819")}},
        {"mongo:decimal", {bytes}}, {"mongo:date", {*t.b.flonum(1.5)}}, {"mongo:int64", {t.str("5")}},
        {"mongo:int64", {t.num(1), t.num(2)}}, {"mongo:binary", {t.num(256), bytes}},
        {"mongo:binary", {bytes}}, {"mongo:timestamp", {t.num(-1), t.num(0)}},
        {"mongo:regex", {t.str("a"), t.str("g")}}, {"mongo:regex", {t.str(std::string("a\0", 2)), t.str("")}},
        {"mongo:other", {t.str("1, \"w\": 2")}}, {"mongo:other", {t.str("{")}},
    };
    for (const auto& [tag, parts] : malformed) {
        std::vector<LispVal> v{t.sym(tag)};
        v.insert(v.end(), parts.begin(), parts.end());
        t.rejects(t.field("x", t.vec(v)), "doc.x: is not a well-formed " + std::string(tag) + " value");
    }
    t.rejects(t.field("x", t.vec({t.sym("mongo:collection"), t.num(1)})),
              "doc.x: cannot store a mongo:collection value");
}

/// A document of random shape and types.
void random_fields(std::mt19937& rng, bson_t* out, const int depth, const bool array) {
    const int count = static_cast<int>(rng() % 6);
    for (int i = 0; i < count; ++i) {
        const std::string key = array ? std::to_string(i) : "k" + std::to_string(i) + std::string(rng() % 4, 'x');
        const int klen = static_cast<int>(key.size());
        switch (rng() % (depth < 4 ? 10 : 8)) {
            case 0: bson_append_int32(out, key.c_str(), klen, static_cast<int>(rng())); break;
            case 1: bson_append_int64(out, key.c_str(), klen,
                                      static_cast<std::int64_t>((std::uint64_t{rng()} << 32) | rng())); break;
            case 2: bson_append_double(out, key.c_str(), klen, rng() / 7.0); break;
            case 3: { const auto s = "s" + std::to_string(rng()); bson_append_utf8(out, key.c_str(), klen, s.c_str(), -1); break; }
            case 4: bson_append_oid(out, key.c_str(), klen, [&] { static bson_oid_t o; for (auto& b : o.bytes) b = static_cast<std::uint8_t>(rng()); return &o; }()); break;
            case 5: bson_append_date_time(out, key.c_str(), klen, static_cast<std::int64_t>(rng()) << 20); break;
            case 6: bson_append_timestamp(out, key.c_str(), klen, rng(), rng()); break;
            case 7: bson_append_minkey(out, key.c_str(), klen); break;
            default: {
                bson_t child;
                const bool child_array = rng() % 2 == 0;
                if (child_array) bson_append_array_unsafe_begin(out, key.c_str(), klen, &child);
                else bson_append_document_begin(out, key.c_str(), klen, &child);
                random_fields(rng, &child, depth + 1, child_array);
                if (child_array) bson_append_array_end(out, &child);
                else bson_append_document_end(out, &child);
            }
        }
    }
}

/// U3: a collection at every allocation changes nothing.
void test_rooting(const std::string& package_root) {
    std::mt19937 rng(20261216);
    TestRuntime calm;
    TestRuntime torture;
    torture.heap.set_gc_torture(true);
    for (int i = 0; i < 1000; ++i) {
        const BsonPtr doc(bson_new());
        random_fields(rng, doc.get(), 1, false);
        const DecodeOptions options{.ordered = i % 2 == 0, .exact_types = i % 4 < 2};
        // Compared as BSON: hash maps from two runtimes have no common equality.
        std::string written[2];
        for (TestRuntime* rt : {&calm, &torture}) {
            ValueBuilder builder(rt->binding);
            const auto value = decode_document(builder, doc.get(), options);
            const auto back = value ? encode_document(rt->binding, *value, "doc")
                                    : std::unexpected(EncodeError{"did not decode"});
            written[rt == &torture] = back ? to_json(back->get()) : back.error().message;
        }
        expect(written[0] == written[1] && written[0].starts_with("{"),
               "document " + std::to_string(i) + " should survive collections:\n  " + written[0]
                   + "\n  " + written[1]);
    }
    // The test itself must be able to fail: an unrooted value is collected.
    {
        ValueBuilder outer(torture.binding);
        LispVal lost = nb::Nil;
        { ValueBuilder inner(torture.binding); lost = *inner.vector({nb::Nil}); }
        (void)outer.vector({});
        expect(torture.heap.try_get_as<ObjectKind::Vector, types::Vector>(nb::ops::payload(lost)) == nullptr,
               "an unrooted value should be collected, or this test proves nothing");
    }

    for (const char* file : {"mongodb_bson.cpp", "mongodb_primitives.cpp"}) {
        const std::string source =
            mongodb_tests::read_file(package_root + "/src/eta/mongodb/" + file);
        for (const char* call : {"factory::", ".allocate<", "->allocate<", "alloc_cons"}) {
            expect(source.find(call) == std::string::npos,
                   std::string(file) + " should allocate only through ValueBuilder, not " + call);
        }
    }
}

void test_options() {
    Builder t;
    const auto parse = [&](const LispVal v) { return parse_options(t.rt.binding, v, find_options()); };
    const auto option = [&](const std::string& name, const LispVal v) {
        return t.list({*t.b.cons(t.sym(name), v)});
    };
    const auto good = parse(t.list({*t.b.cons(t.sym("batch-size"), t.num(5)),
                                    *t.b.cons(t.sym("ordered"), nb::True)}));
    expect(good && good->local.ordered && to_json(good->driver.get()) == R"({ "batchSize" : { "$numberInt" : "5" } })",
           "option names should be converted, and local options kept back");
    expect(parse(nb::Nil).has_value(), "no options should be fine");

    const auto refused = [&](const LispVal v, const std::string& start) {
        const auto parsed = parse(v);
        expect(!parsed && parsed.error().message.starts_with(start),
               "expected \"" + start + "\", got \"" + (parsed ? "ok" : parsed.error().message) + "\"");
    };
    refused(option("limt", t.num(1)), "options: unknown option 'limt'; this operation takes projection, sort");
    refused(option("limit", t.num(-1)), "option limit: must be an integer, 0 or more");
    refused(option("ordered", t.num(1)), "option ordered: must be #t or #f");
    refused(t.num(1), "options: must be an alist");
    const LispVal cell = option("limit", t.num(1));
    t.rt.heap.try_get_as<ObjectKind::Cons, types::Cons>(nb::ops::payload(cell))->cdr = cell;
    refused(cell, "options: must be an alist");
    const auto sort = parse(option("sort", t.map({{t.str("a"), t.num(1)}, {t.str("b"), t.num(1)}})));
    expect(!sort && sort.error().ambiguous_order, "a two-key hash map should be refused for sort");
}

} // namespace

void mongodb_tests::bson_tests(const std::string& package_root) {
    test_round_trip();
    test_numbers();
    test_shapes();
    test_invalid();
    test_rooting(package_root);
    test_options();
}
