#include "eta/mongodb/mongodb_columns.h"

#include "eta/mongodb/mongodb_call.h"

#include <algorithm>
#include <charconv>
#include <memory>

namespace eta::mongodb_sidecar {

namespace {

[[nodiscard]] bool all_digits(const std::string_view text) {
    return !text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos;
}

/// The shortest text that reads back as the same double: "2.0", "0.1", "nan".
[[nodiscard]] std::string double_text(const double value) {
    char buffer[40];
    const auto end = std::to_chars(buffer, buffer + sizeof buffer, value).ptr;
    std::string text(buffer, end);
    if (text.find_first_not_of("-0123456789") == std::string::npos) text += ".0";
    return text;
}

[[nodiscard]] std::string value_text(const bson_iter_t* iter) {
    switch (bson_iter_type(iter)) {
        case BSON_TYPE_UTF8: {
            std::uint32_t size = 0;
            const char* text = bson_iter_utf8(iter, &size);
            return {text, size};
        }
        case BSON_TYPE_INT32:
        case BSON_TYPE_INT64: return std::to_string(bson_iter_as_int64(iter));
        case BSON_TYPE_DOUBLE: return double_text(bson_iter_double(iter));
        case BSON_TYPE_DATE_TIME: return std::to_string(bson_iter_date_time(iter));
        case BSON_TYPE_BOOL: return bson_iter_bool(iter) ? "true" : "false";
        case BSON_TYPE_OID: {
            char text[25];
            bson_oid_to_string(bson_iter_oid(iter), text);
            return text;
        }
        case BSON_TYPE_DECIMAL128: {
            bson_decimal128_t value;
            bson_iter_decimal128(iter, &value);
            char text[BSON_DECIMAL128_STRING];
            bson_decimal128_to_string(&value, text);
            return text;
        }
        default: break;
    }
    const BsonPtr doc(bson_new());
    bson_append_iter(doc.get(), "v", 1, iter);
    const std::unique_ptr<char, void (*)(void*)> json(
        bson_as_relaxed_extended_json(doc.get(), nullptr), &bson_free);
    // { "v" : <value> }
    const std::string_view text = json ? json.get() : "";
    const auto colon = text.find(" : ");
    if (colon == std::string_view::npos || !text.ends_with(" }")) return std::string(text);
    return std::string(text.substr(colon + 3, text.size() - colon - 5));
}

} // namespace

Column::Type Column::type_of(const bson_iter_t* iter) {
    switch (bson_iter_type(iter)) {
        case BSON_TYPE_INT32:
        case BSON_TYPE_INT64: return Type::Int;
        case BSON_TYPE_DOUBLE: return Type::Double;
        case BSON_TYPE_DATE_TIME: return Type::Date;
        default: return Type::Text;
    }
}

void Column::widen(const Type to) {
    const std::size_t rows = present_.size();
    if (type_ == Type::None) {
        // Nothing but missing values so far.
        if (to == Type::Double) doubles_.resize(rows);
        else if (to == Type::Text) texts_.resize(rows);
        else integers_.resize(rows);
    } else if (to == Type::Double) {
        doubles_.reserve(rows);
        for (const std::int64_t n : integers_) doubles_.push_back(static_cast<double>(n));
        integers_ = {};
    } else {
        texts_.resize(rows);
        for (std::size_t i = 0; i < rows; ++i) {
            if (!present_[i]) continue;
            texts_[i] = type_ == Type::Double ? double_text(doubles_[i]) : std::to_string(integers_[i]);
        }
        integers_ = {};
        doubles_ = {};
    }
    type_ = to;
}

void Column::add(const bson_t* doc) {
    bson_iter_t iter;
    bson_iter_t value;
    const bool found = bson_iter_init(&iter, doc)
        && bson_iter_find_descendant(&iter, path_.c_str(), &value)
        && !BSON_ITER_HOLDS_NULL(&value) && !BSON_ITER_HOLDS_UNDEFINED(&value);
    if (found) {
        const Type type = type_of(&value);
        const bool fits = type == type_ || type_ == Type::Text
            || (type_ == Type::Double && type == Type::Int);
        if (type_ == Type::None || (type_ == Type::Int && type == Type::Double)) widen(type);
        else if (!fits) widen(Type::Text);
    }
    present_.push_back(found);
    switch (type_) {
        case Type::None: break;
        case Type::Int: integers_.push_back(found ? bson_iter_as_int64(&value) : 0); break;
        case Type::Date: integers_.push_back(found ? bson_iter_date_time(&value) : 0); break;
        case Type::Double: doubles_.push_back(found ? bson_iter_as_double(&value) : 0); break;
        case Type::Text: texts_.push_back(found ? value_text(&value) : std::string()); break;
    }
}

ValueBuilder::Result Column::build(ValueBuilder& builder) const {
    std::vector<ValueBuilder::Value> values;
    values.reserve(present_.size());
    for (std::size_t i = 0; i < present_.size(); ++i) {
        if (!present_[i]) {
            values.push_back(ValueBuilder::boolean(false));
            continue;
        }
        const auto value = type_ == Type::Double ? builder.flonum(doubles_[i])
            : type_ == Type::Text                ? builder.string(texts_[i])
                                                 : builder.integer(integers_[i]);
        if (!value) return value;
        values.push_back(*value);
    }
    const auto vector = builder.vector(std::move(values));
    if (!vector) return vector;
    const auto name = builder.string(path_);
    if (!name) return name;
    const auto type = builder.symbol(type_ == Type::Int      ? "int"
                                     : type_ == Type::Double ? "double"
                                     : type_ == Type::Date   ? "date"
                                                             : "string");
    if (!type) return type;
    auto list = builder.cons(*vector, eta::runtime::nanbox::Nil);
    if (list) list = builder.cons(*type, *list);
    if (list) list = builder.cons(*name, *list);
    return list;
}

BsonPtr columns_projection(const std::vector<std::string>& paths) {
    std::vector<std::string> fields;
    for (const std::string& path : paths) {
        std::string field;
        for (std::size_t start = 0; start <= path.size();) {
            const std::size_t end = std::min(path.find('.', start), path.size());
            const std::string part = path.substr(start, end - start);
            if (field.empty()) field = part;
            else if (!all_digits(part)) field += "." + part;
            start = end + 1;
        }
        if (std::ranges::find(fields, field) == fields.end()) fields.push_back(std::move(field));
    }
    BsonPtr projection(bson_new());
    bool id = false;
    for (const std::string& field : fields) {
        id = id || field == "_id" || field.starts_with("_id.");
        // "a" already brings "a.b", and the server refuses both together.
        const bool covered = std::ranges::any_of(fields, [&](const std::string& other) {
            return field.starts_with(other + ".");
        });
        if (!covered) BSON_APPEND_INT32(projection.get(), field.c_str(), 1);
    }
    if (!id) BSON_APPEND_INT32(projection.get(), "_id", 0);
    return projection;
}

/// (%mongo-find-columns client db collection filter paths opts)
/// -> list of (path type values), one for each path
PrimitiveResult primitive_find_columns(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "find-columns");
    const auto from = target(call, args);
    if (!from) return std::unexpected(from.error());
    const auto filter = encode_document(runtime, args[3], "filter", {.nil_is_empty = true});
    if (!filter) return call.fail(filter.error());
    const auto* names = vector_elements(runtime, args[4]);
    if (names == nullptr || names->empty()) {
        return call.fail(category::kInvalidValue, "there are no columns to read");
    }
    std::vector<std::string> paths;
    for (const LispVal name : *names) {
        auto path = call.text(name, "a column");
        if (!path) return std::unexpected(path.error());
        if (path->empty() || path->front() == '.' || path->back() == '.' || path->front() == '$'
            || path->find("..") != std::string::npos) {
            return call.fail(category::kInvalidValue,
                             "\"" + *path + "\" is not a field's name or path");
        }
        paths.push_back(std::move(*path));
    }
    auto options = parse_options(runtime, args[5], columns_options());
    if (!options) return call.fail(options.error());
    BSON_APPEND_DOCUMENT(options->driver.get(), "projection", columns_projection(paths).get());

    std::vector<Column> columns;
    for (const auto& path : paths) columns.emplace_back(path);
    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        const auto collection = from->open(operation->connection);
        const std::unique_ptr<mongoc_cursor_t, DriverDeleter<mongoc_cursor_t, mongoc_cursor_destroy>>
            cursor(mongoc_collection_find_with_opts(collection.get(), filter->get(),
                                                    options->driver.get(), nullptr));
        const bson_t* doc = nullptr;
        while (mongoc_cursor_next(cursor.get(), &doc)) {
            for (Column& column : columns) column.add(doc);
            call.start();
        }
        bson_error_t error{};
        const bson_t* reply = nullptr;
        if (mongoc_cursor_error_document(cursor.get(), &error, &reply)) {
            return call.fail(error, reply);
        }
    }

    ValueBuilder builder(runtime);
    LispVal result = nb::Nil;
    while (!columns.empty()) {
        const auto column = columns.back().build(builder);
        if (!column) return column;
        columns.pop_back();  // frees its memory before the next is built
        const auto list = builder.cons(*column, result);
        if (!list) return list;
        result = *list;
    }
    return result;
}

} // namespace eta::mongodb_sidecar
