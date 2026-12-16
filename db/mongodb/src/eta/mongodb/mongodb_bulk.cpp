#include "eta/mongodb/mongodb_call.h"

namespace eta::mongodb_sidecar {

namespace {

enum class BulkKind { InsertOne, UpdateOne, UpdateMany, ReplaceOne, DeleteOne, DeleteMany };

constexpr std::pair<std::string_view, BulkKind> kBulkKinds[] = {
    {"insert-one", BulkKind::InsertOne},   {"update-one", BulkKind::UpdateOne},
    {"update-many", BulkKind::UpdateMany}, {"replace-one", BulkKind::ReplaceOne},
    {"delete-one", BulkKind::DeleteOne},   {"delete-many", BulkKind::DeleteMany},
};

struct BulkOperation {
    BulkKind kind{};
    BsonPtr filter;    ///< Null for an insert.
    BsonPtr document;  ///< The document, update or replacement. Null for a delete.
    BsonPtr options;   ///< Null for an insert.
};

[[nodiscard]] std::optional<BulkKind> kind_of(const RuntimeBinding& runtime,
                                              const std::vector<LispVal>* parts) {
    if (parts == nullptr || parts->empty() || !nb::ops::is_boxed((*parts)[0])
        || nb::ops::tag((*parts)[0]) != nb::Tag::Symbol) {
        return std::nullopt;
    }
    const auto name = runtime.intern_table->get_string(nb::ops::payload((*parts)[0]));
    if (!name) return std::nullopt;
    for (const auto& [text, kind] : kBulkKinds) {
        if (text == *name) return kind;
    }
    return std::nullopt;
}

/// `value` is #(kind argument ... [options]). `name` is "operation 3".
[[nodiscard]] std::expected<BulkOperation, RuntimeError> read_operation(
    Call& call, const LispVal value, const std::string& name) {
    static constexpr const char* kShape =
        ": must be a list such as (insert-one document), (update-one filter update), "
        "(replace-one filter document) or (delete-one filter), with options at the end";
    const auto* parts = vector_elements(call.runtime, value);
    const auto kind = kind_of(call.runtime, parts);
    if (!kind) return call.fail(category::kInvalidValue, name + kShape);

    const bool insert = *kind == BulkKind::InsertOne;
    const bool remove = *kind == BulkKind::DeleteOne || *kind == BulkKind::DeleteMany;
    const bool replace = *kind == BulkKind::ReplaceOne;
    const std::size_t required = insert || remove ? 2 : 3;
    if (parts->size() < required || parts->size() > required + (insert ? 0 : 1)) {
        return call.fail(category::kInvalidValue, name + kShape);
    }

    BulkOperation operation;
    operation.kind = *kind;
    if (insert) {
        auto document = new_document(call, (*parts)[1], name + " document");
        if (!document) return std::unexpected(document.error());
        operation.document = std::move(*document);
        return operation;
    }
    auto filter = write_filter(call, (*parts)[1], name + " filter");
    if (!filter) return std::unexpected(filter.error());
    operation.filter = std::move(*filter);
    if (!remove) {
        auto document = encode_document(call.runtime, (*parts)[2],
                                        name + (replace ? " replacement" : " update"),
                                        {.allow_array = !replace});
        if (!document) return call.fail(document.error());
        operation.document = std::move(*document);
    }
    auto options = parse_options(call.runtime,
                                 parts->size() > required ? (*parts)[required] : nb::Nil,
                                 remove ? bulk_delete_options() : bulk_update_options());
    if (!options) {
        options.error().message = name + " " + options.error().message;
        return call.fail(options.error());
    }
    operation.options = std::move(options->driver);
    return operation;
}

[[nodiscard]] bool append(mongoc_bulk_operation_t* bulk, const BulkOperation& operation,
                          bson_error_t* error) {
    const bson_t* filter = operation.filter.get();
    const bson_t* document = operation.document.get();
    const bson_t* options = operation.options.get();
    switch (operation.kind) {
        case BulkKind::InsertOne:
            return mongoc_bulk_operation_insert_with_opts(bulk, document, nullptr, error);
        case BulkKind::UpdateOne:
            return mongoc_bulk_operation_update_one_with_opts(bulk, filter, document, options, error);
        case BulkKind::UpdateMany:
            return mongoc_bulk_operation_update_many_with_opts(bulk, filter, document, options, error);
        case BulkKind::ReplaceOne:
            return mongoc_bulk_operation_replace_one_with_opts(bulk, filter, document, options, error);
        case BulkKind::DeleteOne:
            return mongoc_bulk_operation_remove_one_with_opts(bulk, filter, options, error);
        case BulkKind::DeleteMany:
            return mongoc_bulk_operation_remove_many_with_opts(bulk, filter, options, error);
    }
    return false;
}

} // namespace

/// (%mongo-bulk-write client db collection operations opts) -> hash map of the
/// counts "inserted", "matched", "modified", "deleted" and "upserted", and
/// "upsertedIds", a hash map from an operation's index to the new _id
PrimitiveResult primitive_bulk_write(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "bulk-write");
    const auto into = target(call, args);
    if (!into) return std::unexpected(into.error());
    const auto* values = vector_elements(runtime, args[3]);
    if (values == nullptr || values->empty()) {
        return call.fail(category::kInvalidValue, "there are no operations");
    }
    std::vector<BulkOperation> operations;
    operations.reserve(values->size());
    for (std::size_t i = 0; i < values->size(); ++i) {
        auto operation = read_operation(call, (*values)[i], "operation " + std::to_string(i));
        if (!operation) return std::unexpected(operation.error());
        operations.push_back(std::move(*operation));
    }
    auto options = parse_options(runtime, args[4], bulk_options());
    if (!options) return call.fail(options.error());

    Reply reply;
    {
        const auto run = Operation::begin(call, *options);
        if (!run) return std::unexpected(run.error());
        const auto collection = into->open(run->connection);
        const std::unique_ptr<mongoc_bulk_operation_t,
                              DriverDeleter<mongoc_bulk_operation_t, mongoc_bulk_operation_destroy>>
            bulk(mongoc_collection_create_bulk_operation_with_opts(
                collection.get(), options->driver.get()));
        bson_error_t error{};
        for (std::size_t i = 0; i < operations.size(); ++i) {
            if (append(bulk.get(), operations[i], &error)) continue;
            return call.fail(category::kInvalidValue,
                             "operation " + std::to_string(i) + ": " + error.message);
        }
        if (mongoc_bulk_operation_execute(bulk.get(), reply.out(), &error) == 0) {
            return call.fail(error, &reply.doc);
        }
    }

    ValueBuilder builder(runtime);
    std::vector<std::pair<LispVal, LispVal>> ids;
    bson_iter_t list;
    bson_iter_t item;
    if (bson_iter_init_find(&list, &reply.doc, "upserted") && bson_iter_recurse(&list, &item)) {
        while (bson_iter_next(&item)) {
            bson_iter_t index;
            bson_iter_t id;
            if (!bson_iter_recurse(&item, &index) || !bson_iter_find(&index, "index")
                || !bson_iter_recurse(&item, &id) || !bson_iter_find(&id, "_id")) {
                continue;
            }
            const auto key = builder.integer(bson_iter_as_int64(&index));
            if (!key) return key;
            const auto value = decode_value(builder, &id);
            if (!value) return value;
            ids.emplace_back(*key, *value);
        }
    }
    return string_map(builder, {
        {"inserted", builder.integer(reply.integer("nInserted"))},
        {"matched", builder.integer(reply.integer("nMatched"))},
        {"modified", builder.integer(reply.integer("nModified"))},
        {"deleted", builder.integer(reply.integer("nRemoved"))},
        {"upserted", builder.integer(reply.integer("nUpserted"))},
        {"upsertedIds", builder.hash_map(ids)},
    });
}

} // namespace eta::mongodb_sidecar
