#include "eta/mongodb/mongodb_bson.h"

#include "eta/runtime/numeric_value.h"
#include "eta/runtime/types/types.h"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

// Allocate Eta values only through ValueBuilder in this file. A unit test
// searches it for direct calls.

namespace eta::mongodb_sidecar {

namespace {

namespace nb = eta::runtime::nanbox;
namespace types = eta::runtime::types;
using detail::LispVal;
using detail::RuntimeBinding;
using eta::runtime::memory::heap::ObjectKind;

/// No argument may encode to more than this. The server's limit for one
/// document is 16 MB; this stops a value that contains itself many times over
/// from using all memory first.
constexpr std::uint32_t kMaxEncodedBytes = 64u << 20;
constexpr const char* kTooLarge = "is too large for a MongoDB document";

/// Documents from a server are never nested deeper than this.
constexpr int kMaxDecodeDepth = 250;

template <ObjectKind Kind, typename T>
[[nodiscard]] const T* heap_object(const RuntimeBinding& runtime, const LispVal value) {
    if (!nb::ops::is_boxed(value) || nb::ops::tag(value) != nb::Tag::HeapObject) return nullptr;
    return runtime.heap->try_get_as<Kind, T>(nb::ops::payload(value));
}

[[nodiscard]] const types::Cons* as_cons(const RuntimeBinding& runtime, const LispVal value) {
    return heap_object<ObjectKind::Cons, types::Cons>(runtime, value);
}

[[nodiscard]] bool is_symbol(const LispVal value) {
    return nb::ops::is_boxed(value) && nb::ops::tag(value) == nb::Tag::Symbol;
}

/// The text of a string or a symbol.
[[nodiscard]] std::optional<std::string_view> text_of(const RuntimeBinding& runtime,
                                                      const LispVal value) {
    if (!nb::ops::is_boxed(value)) return std::nullopt;
    const auto tag = nb::ops::tag(value);
    if (tag != nb::Tag::String && tag != nb::Tag::Symbol) return std::nullopt;
    const auto text = runtime.intern_table->get_string(nb::ops::payload(value));
    if (!text) return std::nullopt;
    return *text;
}

[[nodiscard]] bool valid_utf8(const std::string_view text, const bool allow_nul) {
    return bson_utf8_validate(text.data(), text.size(), allow_nul);
}

[[nodiscard]] bool fits_int32(const std::int64_t n) {
    return n >= std::numeric_limits<std::int32_t>::min()
        && n <= std::numeric_limits<std::int32_t>::max();
}

class Encoder {
public:
    Encoder(const RuntimeBinding& runtime, const std::string_view name)
        : runtime_(runtime), root_(name) {}

    [[nodiscard]] EncodeError take_error() { return std::move(error_); }

    bool top_document(bson_t* out, const LispVal v, const EncodeOptions options) {
        pipeline_ = options.pipeline;
        if (v == nb::Nil && options.nil_is_empty) return true;
        if (options.allow_array || options.pipeline) {
            if (const auto* vec = heap_object<ObjectKind::Vector, types::Vector>(runtime_, v)) {
                return array_body(out, vec->elements, 1);
            }
        }
        if (options.pipeline) return fail("must be a vector or a list of stages");
        if (options.order_matters && !check_order(v)) return false;
        if (const auto* map = heap_object<ObjectKind::HashMap, types::HashMap>(runtime_, v)) {
            return map_body(out, *map, 1);
        }
        if (as_cons(runtime_, v) != nullptr) {
            std::vector<LispVal> items;
            if (!list_items(v, items)) return false;
            if (is_alist(items)) return alist_body(out, items, 1);
        }
        return fail("must be a hash map or an alist with string or symbol keys");
    }

    bool check_order(const LispVal v) {
        const auto* map = heap_object<ObjectKind::HashMap, types::HashMap>(runtime_, v);
        if (map == nullptr || map->size <= 1) return true;
        fail("the order of the keys matters here and a hash map has none; use an alist, "
             "such as '((\"a\" . 1) (\"b\" . -1))");
        error_.ambiguous_order = true;
        return false;
    }

    /// Append `v` to a document that is `depth` levels deep.
    bool value(bson_t* out, const std::string_view key, const LispVal v, const int depth) {
        if (out->len > kMaxEncodedBytes) return fail(kTooLarge);
        const int klen = static_cast<int>(key.size());

        if (v == nb::Nil) return done(bson_append_null(out, key.data(), klen));
        if (v == nb::True) return done(bson_append_bool(out, key.data(), klen, true));
        if (v == nb::False) return done(bson_append_bool(out, key.data(), klen, false));

        if (const auto text = text_of(runtime_, v)) {
            if (!valid_utf8(*text, true)) return fail("the string is not valid UTF-8");
            if (text->size() > kMaxEncodedBytes) return fail(kTooLarge);
            return done(bson_append_utf8(
                out, key.data(), klen, text->data(), static_cast<int>(text->size())));
        }

        const auto number = eta::runtime::classify_numeric(v, *runtime_.heap);
        if (number.is_fixnum()) {
            if (fits_int32(number.int_val)) {
                return done(bson_append_int32(
                    out, key.data(), klen, static_cast<std::int32_t>(number.int_val)));
            }
            return done(bson_append_int64(out, key.data(), klen, number.int_val));
        }
        if (number.is_flonum()) {
            return done(bson_append_double(out, key.data(), klen, number.float_val));
        }

        if (const auto* bytes = heap_object<ObjectKind::ByteVector, types::ByteVector>(runtime_, v)) {
            return binary(out, key, 0, bytes->data);
        }
        if (const auto* vec = heap_object<ObjectKind::Vector, types::Vector>(runtime_, v)) {
            if (!vec->elements.empty() && is_symbol(vec->elements[0])) {
                const auto tag = text_of(runtime_, vec->elements[0]);
                if (tag && tag->starts_with("mongo:")) return tagged(out, key, *tag, vec->elements);
            }
            return nested(out, key, depth, true, [&](bson_t* child) {
                return array_body(child, vec->elements, depth + 1);
            });
        }
        if (const auto* map = heap_object<ObjectKind::HashMap, types::HashMap>(runtime_, v)) {
            return nested(out, key, depth, false, [&](bson_t* child) {
                return map_body(child, *map, depth + 1);
            });
        }
        if (as_cons(runtime_, v) != nullptr) {
            std::vector<LispVal> items;
            if (!list_items(v, items)) return false;
            const bool document = is_alist(items);
            return nested(out, key, depth, !document, [&](bson_t* child) {
                return document ? alist_body(child, items, depth + 1)
                                : array_body(child, items, depth + 1);
            });
        }
        return fail(std::string("cannot store ") + describe(v));
    }

private:
    struct Segment {
        std::string_view key;
        std::size_t index;
        bool is_index;
    };

    bool fail(const std::string_view reason) {
        std::string text = root_;
        for (const auto& segment : path_) {
            if (segment.is_index) {
                text += "[" + std::to_string(segment.index) + "]";
            } else {
                text += ".";
                // A key that is not text must not make the message invalid too.
                text += valid_utf8(segment.key, false) ? segment.key : std::string_view("?");
            }
        }
        error_.message = text + ": " + std::string(reason);
        return false;
    }

    bool done(const bool appended) { return appended || fail(kTooLarge); }

    [[nodiscard]] const char* describe(const LispVal v) const {
        if (!nb::ops::is_boxed(v)) return "a value of this type";
        if (nb::ops::tag(v) == nb::Tag::Char) return "a character; use a string";
        eta::runtime::memory::heap::HeapEntry entry;
        if (nb::ops::tag(v) == nb::Tag::HeapObject
            && runtime_.heap->try_get(nb::ops::payload(v), entry)) {
            switch (entry.header.kind) {
                case ObjectKind::Closure:
                case ObjectKind::Primitive:
                case ObjectKind::Continuation: return "a procedure";
                case ObjectKind::HashSet: return "a hash set; use a vector";
                case ObjectKind::Port: return "a port";
                case ObjectKind::Tensor: return "a tensor";
                default: break;
            }
        }
        return "a value of this type";
    }

    /// The elements of a proper list. Fails on an improper or a cyclic one.
    bool list_items(LispVal list, std::vector<LispVal>& items) {
        LispVal slow = list;
        while (list != nb::Nil) {
            const auto* cell = as_cons(runtime_, list);
            if (cell == nullptr) return fail("cannot store a pair that is not a list");
            items.push_back(cell->car);
            list = cell->cdr;
            if (items.size() % 2 == 0) {
                slow = as_cons(runtime_, slow)->cdr;
                if (slow == list && list != nb::Nil) return fail("the list is cyclic");
            }
        }
        return true;
    }

    [[nodiscard]] bool is_alist(const std::vector<LispVal>& items) const {
        return !items.empty() && std::ranges::all_of(items, [&](const LispVal item) {
            const auto* cell = as_cons(runtime_, item);
            return cell != nullptr && text_of(runtime_, cell->car).has_value();
        });
    }

    template <typename Body>
    bool nested(bson_t* out, const std::string_view key, const int depth, const bool array,
                Body&& body) {
        if (depth >= kMaxDepth) {
            return fail("is nested more than " + std::to_string(kMaxDepth) + " levels deep");
        }
        bson_t child;
        const int klen = static_cast<int>(key.size());
        if (!(array ? bson_append_array_unsafe_begin(out, key.data(), klen, &child)
                    : bson_append_document_begin(out, key.data(), klen, &child))) {
            return fail(kTooLarge);
        }
        const bool ok = body(&child);
        // Always ended, so that `out` can be destroyed after a failure.
        const bool ended = array ? bson_append_array_end(out, &child)
                                 : bson_append_document_end(out, &child);
        return ok && done(ended);
    }

    bool member(bson_t* out, const std::string_view key, const LispVal v, const int depth) {
        path_.push_back({key, 0, false});
        const bool ordered = key == "$sort" || (pipeline_ && key == "sortBy");
        const bool ok = valid_utf8(key, false)
            ? (!ordered || check_order(v)) && value(out, key, v, depth)
            : fail("the key is not valid UTF-8, or contains a NUL");
        path_.pop_back();
        return ok;
    }

    bool array_body(bson_t* out, const std::vector<LispVal>& items, const int depth) {
        for (std::size_t i = 0; i < items.size(); ++i) {
            char buffer[16];
            const char* key = nullptr;
            const std::size_t size = bson_uint32_to_string(
                static_cast<std::uint32_t>(i), &key, buffer, sizeof buffer);
            path_.push_back({{}, i, true});
            const bool ok = value(out, std::string_view(key, size), items[i], depth);
            path_.pop_back();
            if (!ok) return false;
        }
        return true;
    }

    bool alist_body(bson_t* out, const std::vector<LispVal>& items, const int depth) {
        for (const LispVal item : items) {
            const auto* cell = as_cons(runtime_, item);
            if (!member(out, *text_of(runtime_, cell->car), cell->cdr, depth)) return false;
        }
        return true;
    }

    bool map_body(bson_t* out, const types::HashMap& map, const int depth) {
        std::vector<std::pair<std::string_view, LispVal>> fields;
        fields.reserve(map.size);
        for (std::size_t i = 0; i < map.state.size(); ++i) {
            if (!types::hash_slot_occupied(map, i)) continue;
            const auto key = text_of(runtime_, map.keys[i]);
            if (!key) return fail("has a key that is not a string or a symbol");
            fields.emplace_back(*key, map.values[i]);
        }
        std::ranges::sort(fields, {}, &std::pair<std::string_view, LispVal>::first);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i > 0 && fields[i].first == fields[i - 1].first) {
                return fail("has the key \"" + std::string(fields[i].first)
                            + "\" twice, as a string and as a symbol");
            }
            if (!member(out, fields[i].first, fields[i].second, depth)) return false;
        }
        return true;
    }

    bool binary(bson_t* out, const std::string_view key, const std::int64_t subtype,
                const std::vector<std::uint8_t>& data) {
        if (data.size() > kMaxEncodedBytes) return fail(kTooLarge);
        static constexpr std::uint8_t kEmpty = 0;
        return done(bson_append_binary(out, key.data(), static_cast<int>(key.size()),
                                       static_cast<bson_subtype_t>(subtype),
                                       data.empty() ? &kEmpty : data.data(),
                                       static_cast<std::uint32_t>(data.size())));
    }

    /// A vector that starts with a mongo: symbol. Never stored as an array.
    bool tagged(bson_t* out, const std::string_view key, const std::string_view tag,
                const std::vector<LispVal>& parts) {
        const int klen = static_cast<int>(key.size());
        const std::size_t count = parts.size() - 1;

        const auto integer = [&](const std::size_t i, const std::int64_t low,
                                 const std::int64_t high) -> std::optional<std::int64_t> {
            const auto n = eta::runtime::classify_numeric(parts[i], *runtime_.heap);
            if (!n.is_fixnum() || n.int_val < low || n.int_val > high) return std::nullopt;
            return n.int_val;
        };
        const auto bytes = [&](const std::size_t i) -> const std::vector<std::uint8_t>* {
            const auto* bv =
                heap_object<ObjectKind::ByteVector, types::ByteVector>(runtime_, parts[i]);
            return bv != nullptr ? &bv->data : nullptr;
        };
        const auto text = [&](const std::size_t i) -> std::optional<std::string> {
            const auto t = is_symbol(parts[i]) ? std::nullopt : text_of(runtime_, parts[i]);
            if (!t) return std::nullopt;
            return std::string(*t);
        };
        constexpr auto kMin64 = std::numeric_limits<std::int64_t>::min();
        constexpr auto kMax64 = std::numeric_limits<std::int64_t>::max();
        constexpr std::int64_t kMax32u = std::numeric_limits<std::uint32_t>::max();

        if (tag == "mongo:oid") {
            const auto* b = count == 1 ? bytes(1) : nullptr;
            if (b == nullptr || b->size() != 12) return malformed(tag);
            bson_oid_t oid;
            bson_oid_init_from_data(&oid, b->data());
            return done(bson_append_oid(out, key.data(), klen, &oid));
        }
        if (tag == "mongo:decimal") {
            const auto* b = count == 1 ? bytes(1) : nullptr;
            if (b == nullptr || b->size() != 16) return malformed(tag);
            const auto decimal = decimal_from_bytes(b->data());
            return done(bson_append_decimal128(out, key.data(), klen, &decimal));
        }
        if (tag == "mongo:date") {
            const auto ms = count == 1 ? integer(1, kMin64, kMax64) : std::nullopt;
            return ms ? done(bson_append_date_time(out, key.data(), klen, *ms)) : malformed(tag);
        }
        if (tag == "mongo:int64") {
            const auto n = count == 1 ? integer(1, kMin64, kMax64) : std::nullopt;
            return n ? done(bson_append_int64(out, key.data(), klen, *n)) : malformed(tag);
        }
        if (tag == "mongo:binary") {
            const auto subtype = count == 2 ? integer(1, 0, 255) : std::nullopt;
            const auto* b = count == 2 ? bytes(2) : nullptr;
            return subtype && b != nullptr ? binary(out, key, *subtype, *b) : malformed(tag);
        }
        if (tag == "mongo:timestamp") {
            const auto t = count == 2 ? integer(1, 0, kMax32u) : std::nullopt;
            const auto i = count == 2 ? integer(2, 0, kMax32u) : std::nullopt;
            if (!t || !i) return malformed(tag);
            return done(bson_append_timestamp(out, key.data(), klen,
                                              static_cast<std::uint32_t>(*t),
                                              static_cast<std::uint32_t>(*i)));
        }
        if (tag == "mongo:regex") {
            const auto pattern = count == 2 ? text(1) : std::nullopt;
            const auto flags = count == 2 ? text(2) : std::nullopt;
            // BSON ends both with a NUL, so neither can contain one. The driver
            // drops flags it does not know, so refuse them here.
            if (!pattern || !flags || !valid_utf8(*pattern, false)
                || flags->find_first_not_of("ilmsux") != std::string::npos) {
                return malformed(tag);
            }
            return done(bson_append_regex(out, key.data(), klen, pattern->c_str(), flags->c_str()));
        }
        if (tag == "mongo:other") {
            const auto json = count == 1 ? text(1) : std::nullopt;
            return json ? other(out, key, *json) : malformed(tag);
        }
        return fail("cannot store a " + std::string(tag) + " value");
    }

    bool malformed(const std::string_view tag) {
        return fail("is not a well-formed " + std::string(tag) + " value");
    }

    /// Types Eta has no form for are held as canonical extended JSON.
    bool other(bson_t* out, const std::string_view key, const std::string& json) {
        const std::string text = "{\"v\":" + json + "}";
        bson_error_t error{};
        const BsonPtr doc(bson_new_from_json(reinterpret_cast<const std::uint8_t*>(text.data()),
                                             static_cast<ssize_t>(text.size()), &error));
        bson_iter_t iter;
        // One field only: the text must be one value, not `1, "w": 2`.
        if (!doc || bson_count_keys(doc.get()) != 1
            || !bson_iter_init_find(&iter, doc.get(), "v")) {
            return malformed("mongo:other");
        }
        return done(bson_append_value(
            out, key.data(), static_cast<int>(key.size()), bson_iter_value(&iter)));
    }

    const RuntimeBinding& runtime_;
    std::string root_;
    bool pipeline_{false};
    std::vector<Segment> path_;
    EncodeError error_;
};

ValueBuilder::Result too_deep() {
    return std::unexpected(detail::internal_error("mongo: a document is nested too deeply to read"));
}

ValueBuilder::Result corrupt() {
    return std::unexpected(detail::internal_error("mongo: a document from the server is corrupt"));
}

ValueBuilder::Result make_tagged(ValueBuilder& b, const std::string_view tag,
                                 const std::initializer_list<ValueBuilder::Result> parts) {
    const auto symbol = b.symbol(tag);
    if (!symbol) return symbol;
    std::vector<LispVal> elements{*symbol};
    for (const auto& part : parts) {
        if (!part) return part;
        elements.push_back(*part);
    }
    return b.vector(std::move(elements));
}

ValueBuilder::Result decode_other(ValueBuilder& b, bson_iter_t* iter) {
    const BsonPtr doc(bson_new());
    bson_append_value(doc.get(), "v", 1, bson_iter_value(iter));
    const std::unique_ptr<char, decltype(&bson_free)> json(
        bson_as_canonical_extended_json(doc.get(), nullptr), &bson_free);
    // `{ "v" : X }` -> X
    const std::string_view text = json != nullptr ? json.get() : "";
    const auto start = text.find(':');
    const auto end = text.rfind('}');
    if (start == std::string_view::npos || end == std::string_view::npos || end <= start) {
        return corrupt();
    }
    auto value = text.substr(start + 1, end - start - 1);
    while (value.starts_with(' ')) value.remove_prefix(1);
    while (value.ends_with(' ')) value.remove_suffix(1);
    return make_tagged(b, "mongo:other", {b.string(value)});
}

ValueBuilder::Result decode_any(ValueBuilder& b, bson_iter_t* iter, DecodeOptions options,
                                int depth);

ValueBuilder::Result decode_fields(ValueBuilder& b, bson_iter_t* iter,
                                   const DecodeOptions options, const int depth) {
    if (depth > kMaxDecodeDepth) return too_deep();
    std::vector<std::pair<LispVal, LispVal>> entries;
    while (bson_iter_next(iter)) {
        const auto key = b.string(std::string_view(bson_iter_key(iter), bson_iter_key_len(iter)));
        if (!key) return key;
        const auto value = decode_any(b, iter, options, depth);
        if (!value) return value;
        entries.emplace_back(*key, *value);
    }
    if (iter->err_off != 0) return corrupt();
    // '() would read as null, so an empty document is a hash map in both modes.
    if (!options.ordered || entries.empty()) return b.hash_map(entries);
    LispVal list = nb::Nil;
    for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry) {
        const auto pair = b.cons(entry->first, entry->second);
        if (!pair) return pair;
        const auto cell = b.cons(*pair, list);
        if (!cell) return cell;
        list = *cell;
    }
    return list;
}

ValueBuilder::Result decode_array(ValueBuilder& b, bson_iter_t* iter,
                                  const DecodeOptions options, const int depth) {
    if (depth > kMaxDecodeDepth) return too_deep();
    std::vector<LispVal> elements;
    while (bson_iter_next(iter)) {
        const auto value = decode_any(b, iter, options, depth);
        if (!value) return value;
        elements.push_back(*value);
    }
    if (iter->err_off != 0) return corrupt();
    return b.vector(std::move(elements));
}

ValueBuilder::Result decode_any(ValueBuilder& b, bson_iter_t* iter, const DecodeOptions options,
                                const int depth) {
    switch (bson_iter_type(iter)) {
        case BSON_TYPE_DOUBLE: return b.flonum(bson_iter_double(iter));
        case BSON_TYPE_UTF8: {
            std::uint32_t size = 0;
            const char* text = bson_iter_utf8(iter, &size);
            return b.string(std::string_view(text, size));
        }
        case BSON_TYPE_DOCUMENT:
        case BSON_TYPE_ARRAY: {
            bson_iter_t child;
            if (!bson_iter_recurse(iter, &child)) return corrupt();
            return bson_iter_type(iter) == BSON_TYPE_ARRAY
                ? decode_array(b, &child, options, depth + 1)
                : decode_fields(b, &child, options, depth + 1);
        }
        case BSON_TYPE_BINARY: {
            bson_subtype_t subtype = BSON_SUBTYPE_BINARY;
            std::uint32_t size = 0;
            const std::uint8_t* data = nullptr;
            bson_iter_binary(iter, &subtype, &size, &data);
            return make_tagged(b, "mongo:binary",
                               {b.integer(static_cast<std::int64_t>(subtype)), b.bytes(data, size)});
        }
        case BSON_TYPE_OID:
            return make_tagged(b, "mongo:oid", {b.bytes(bson_iter_oid(iter)->bytes, 12)});
        case BSON_TYPE_BOOL: return ValueBuilder::boolean(bson_iter_bool(iter));
        case BSON_TYPE_DATE_TIME:
            return make_tagged(b, "mongo:date", {b.integer(bson_iter_date_time(iter))});
        case BSON_TYPE_NULL: return nb::Nil;
        case BSON_TYPE_REGEX: {
            const char* flags = "";
            const char* pattern = bson_iter_regex(iter, &flags);
            return make_tagged(b, "mongo:regex", {b.string(pattern), b.string(flags)});
        }
        case BSON_TYPE_INT32: return b.integer(bson_iter_int32(iter));
        case BSON_TYPE_TIMESTAMP: {
            std::uint32_t t = 0;
            std::uint32_t i = 0;
            bson_iter_timestamp(iter, &t, &i);
            return make_tagged(b, "mongo:timestamp", {b.integer(t), b.integer(i)});
        }
        case BSON_TYPE_INT64: {
            const std::int64_t n = bson_iter_int64(iter);
            if (options.exact_types && fits_int32(n)) {
                return make_tagged(b, "mongo:int64", {b.integer(n)});
            }
            return b.integer(n);
        }
        case BSON_TYPE_DECIMAL128: {
            bson_decimal128_t decimal{};
            bson_iter_decimal128(iter, &decimal);
            std::uint8_t bytes[16];
            decimal_to_bytes(decimal, bytes);
            return make_tagged(b, "mongo:decimal", {b.bytes(bytes, sizeof bytes)});
        }
        default: return decode_other(b, iter);
    }
}

} // namespace

std::expected<BsonPtr, EncodeError> encode_document(const RuntimeBinding& runtime,
                                                    const LispVal value,
                                                    const std::string_view name,
                                                    const EncodeOptions options) {
    BsonPtr doc(bson_new());
    Encoder encoder(runtime, name);
    if (!encoder.top_document(doc.get(), value, options)) {
        return std::unexpected(encoder.take_error());
    }
    return doc;
}

std::expected<void, EncodeError> encode_field(const RuntimeBinding& runtime, bson_t* out,
                                              const std::string_view key, const LispVal value,
                                              const std::string_view name,
                                              const bool order_matters) {
    Encoder encoder(runtime, name);
    if ((order_matters && !encoder.check_order(value)) || !encoder.value(out, key, value, 1)) {
        return std::unexpected(encoder.take_error());
    }
    return {};
}

ValueBuilder::Result decode_document(ValueBuilder& builder, const bson_t* doc,
                                     const DecodeOptions options) {
    bson_iter_t iter;
    if (!bson_iter_init(&iter, doc)) return corrupt();
    return decode_fields(builder, &iter, options, 1);
}

ValueBuilder::Result decode_value(ValueBuilder& builder, bson_iter_t* iter,
                                  const DecodeOptions options) {
    return decode_any(builder, iter, options, 1);
}

void decimal_to_bytes(const bson_decimal128_t& value, std::uint8_t (&bytes)[16]) noexcept {
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::uint8_t>(value.low >> (8 * i));
        bytes[8 + i] = static_cast<std::uint8_t>(value.high >> (8 * i));
    }
}

bson_decimal128_t decimal_from_bytes(const std::uint8_t* bytes) noexcept {
    bson_decimal128_t value{};
    for (int i = 0; i < 8; ++i) {
        value.low |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
        value.high |= static_cast<std::uint64_t>(bytes[8 + i]) << (8 * i);
    }
    return value;
}

} // namespace eta::mongodb_sidecar
