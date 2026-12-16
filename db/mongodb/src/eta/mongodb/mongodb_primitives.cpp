#include "eta/mongodb/mongodb_primitives.h"

#include "eta/mongodb/mongodb_call.h"
#include "eta/mongodb/mongodb_metadata.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace eta::mongodb_sidecar {

namespace {

/// Documents mongo:cursor-next returns when neither it nor the cursor says.
constexpr std::uint32_t kDefaultBatch = 1000;

using UriPtr = std::unique_ptr<mongoc_uri_t, DriverDeleter<mongoc_uri_t, mongoc_uri_destroy>>;

[[nodiscard]] std::optional<std::int64_t> option_integer(const bson_t* options, const char* key) {
    bson_iter_t iter;
    if (!bson_iter_init_find(&iter, options, key)) return std::nullopt;
    return bson_iter_as_int64(&iter);
}

// ---------------------------------------------------------------------------
// Connections

/// (%mongo-version) -> the MongoDB C driver's version, e.g. "2.6.1".
PrimitiveResult primitive_version(const RuntimeBinding& runtime, PrimitiveArgs) {
    return detail::make_eta_string(runtime, mongoc_get_version());
}

/// (%mongo-connect uri opts) -> client id. Contacts no server, except DNS for
/// mongodb+srv://.
PrimitiveResult primitive_connect(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "connect");
    const auto uri_text = call.text(args[0], "the URI");
    if (!uri_text) return std::unexpected(uri_text.error());
    const auto options = parse_options(runtime, args[1], connect_options());
    if (!options) return call.fail(options.error());

    const std::string shown = display_uri(*uri_text);
    const auto pieces = uri_secrets(*uri_text, true);
    const LogSecretsGuard guard(pieces);
    bson_error_t error{};

    // The driver would end the password at the first '@' and take the rest of
    // it for a host name, which later errors and log lines show.
    if (std::ranges::count(*uri_text, '@') > 1) {
        return call.fail(category::kInvalidValue,
                         shown + ": there is more than one @; write those in the user name, "
                                 "password or options as %40");
    }
    const UriPtr uri(mongoc_uri_new_with_error(uri_text->c_str(), &error));
    if (!uri) {
        return call.fail(category::kInvalidValue,
                         shown + ": "
                             + (contains_secret(error.message, pieces)
                                    ? "not a valid MongoDB URI. Characters such as : / ? # [ ] @ % "
                                      "in the user name or password must be percent-encoded"
                                    : std::string(error.message)));
    }

    bson_iter_t iter;
    for (bson_iter_init(&iter, options->driver.get()); bson_iter_next(&iter);) {
        const std::string key = bson_iter_key(&iter);
        bool set = true;
        if (key == "log-level") {
            if (!set_log_level(bson_iter_utf8(&iter, nullptr))) {
                return call.fail(category::kInvalidValue,
                                 "option log-level: must be error, critical, warning, message, "
                                 "info, debug or trace");
            }
        } else if (key == MONGOC_URI_APPNAME) {
            set = mongoc_uri_set_appname(uri.get(), bson_iter_utf8(&iter, nullptr));
        } else if (BSON_ITER_HOLDS_UTF8(&iter)) {
            set = mongoc_uri_set_option_as_utf8(uri.get(), key.c_str(), bson_iter_utf8(&iter, nullptr));
        } else {
            set = BSON_ITER_HOLDS_INT32(&iter)
                && mongoc_uri_set_option_as_int32(uri.get(), key.c_str(), bson_iter_int32(&iter));
        }
        if (!set) return call.fail(category::kInvalidValue, "the driver refused the option " + key);
    }

    ClientLimits limits;
    limits.max_in_use = static_cast<std::uint32_t>(
        std::max(1, mongoc_uri_get_option_as_int32(uri.get(), MONGOC_URI_MAXPOOLSIZE, 100)));
    const auto wait = mongoc_uri_get_option_as_int32(uri.get(), MONGOC_URI_WAITQUEUETIMEOUTMS, 0);
    if (wait > 0) limits.wait = std::chrono::milliseconds(wait);
    limits.socket_timeout = std::chrono::milliseconds(mongoc_uri_get_option_as_int32(
        uri.get(), MONGOC_URI_SOCKETTIMEOUTMS,
        static_cast<std::int32_t>(limits.socket_timeout.count())));

    call.start();
    mongoc_client_pool_t* pool = mongoc_client_pool_new_with_error(uri.get(), &error);
    if (pool == nullptr) {
        auto failure = driver_error(error, nullptr, {});
        if (contains_secret(failure.message, uri_secrets(*uri_text, false))) {
            failure.message = "the driver could not use this URI";
        }
        failure.message = shown + ": " + failure.message;
        return call.fail(std::move(failure));
    }
    // Server errors keep their own codes (domain MONGOC_ERROR_SERVER).
    mongoc_client_pool_set_error_api(pool, MONGOC_ERROR_API_VERSION_2);
    ValueBuilder builder(runtime);
    return builder.integer(
        Registry::instance().add_client(std::make_shared<Client>(pool, limits)));
}

/// (%mongo-close! client) -> #t, or #f when it was not open.
PrimitiveResult primitive_close(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "close");
    const auto id = call.integer(args[0], "client");
    if (!id) return std::unexpected(id.error());
    return ValueBuilder::boolean(Registry::instance().close_client(*id));
}

/// (%mongo-ping client) -> #t
PrimitiveResult primitive_ping(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "ping");
    if (const auto id = call.open_client(args[0]); !id) return std::unexpected(id.error());
    const auto lease = call.lease();
    if (!lease) return std::unexpected(lease.error());
    const BsonPtr command(BCON_NEW("ping", BCON_INT32(1)));
    Reply reply;
    bson_error_t error{};
    if (!mongoc_client_command_simple(lease->get(), "admin", command.get(), nullptr, reply.out(),
                                      &error)) {
        return call.fail(error, &reply.doc);
    }
    return nb::True;
}

/// (%mongo-command client db command opts) -> the reply document
PrimitiveResult primitive_command(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "command");
    if (const auto id = call.open_client(args[0]); !id) return std::unexpected(id.error());
    const auto db = call.text(args[1], "the database name");
    if (!db) return std::unexpected(db.error());
    const auto command = encode_document(runtime, args[2], "command", {.order_matters = true});
    if (!command) return call.fail(command.error());
    auto options = parse_options(runtime, args[3], command_options());
    if (!options) return call.fail(options.error());

    Reply reply;
    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        bson_error_t error{};
        if (!mongoc_client_command_with_opts(operation->client(), db->c_str(), command->get(),
                                             nullptr, options->driver.get(), reply.out(),
                                             &error)) {
            return call.fail(error, &reply.doc);
        }
    }
    ValueBuilder builder(runtime);
    return decode_document(builder, &reply.doc, options->local.decode());
}

/// (%mongo-last-error client-or-#f) -> text of the last error, or #f
PrimitiveResult primitive_last_error(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    std::string text;
    if (args[0] == nb::False) {
        text = last_error_text();
    } else {
        Call call(runtime, "last-error");
        if (const auto id = call.open_client(args[0]); !id) return std::unexpected(id.error());
        text = call.client->last_error();
    }
    if (text.empty()) return nb::False;
    return detail::make_eta_string(runtime, text);
}

// ---------------------------------------------------------------------------
// Writes

/// (%mongo-insert client db collection documents opts) -> vector of _ids
PrimitiveResult primitive_insert(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "insert");
    const auto into = target(call, args);
    if (!into) return std::unexpected(into.error());

    const auto* values = vector_elements(runtime, args[3]);
    if (values == nullptr || values->empty()) {
        return call.fail(category::kInvalidValue, "there are no documents to insert");
    }
    const bool one = values->size() == 1;
    std::vector<BsonPtr> documents;
    std::vector<const bson_t*> pointers;
    documents.reserve(values->size());
    for (std::size_t i = 0; i < values->size(); ++i) {
        auto document = new_document(
            call, (*values)[i], one ? "document" : "document " + std::to_string(i));
        if (!document) return std::unexpected(document.error());
        pointers.push_back(document->get());
        documents.push_back(std::move(*document));
    }
    auto options = parse_options(runtime, args[4], insert_options());
    if (!options) return call.fail(options.error());

    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        const auto collection = into->open(operation->connection);
        Reply reply;
        bson_error_t error{};
        const bool ok = one
            ? mongoc_collection_insert_one(
                  collection.get(), pointers[0], options->driver.get(), reply.out(), &error)
            : mongoc_collection_insert_many(collection.get(), pointers.data(), pointers.size(),
                                            options->driver.get(), reply.out(), &error);
        if (!ok) return call.fail(error, &reply.doc);
    }

    ValueBuilder builder(runtime);
    std::vector<LispVal> ids;
    ids.reserve(documents.size());
    for (const auto& document : documents) {
        bson_iter_t iter;
        bson_iter_init_find(&iter, document.get(), "_id");
        const auto id = decode_value(builder, &iter);
        if (!id) return id;
        ids.push_back(*id);
    }
    return builder.vector(std::move(ids));
}

/// (%mongo-update client db collection filter update opts)
/// -> hash map of "matched", "modified" and "upsertedId" (#f when none)
PrimitiveResult primitive_update(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "update");
    const auto into = target(call, args);
    if (!into) return std::unexpected(into.error());
    auto options = parse_options(runtime, args[5], update_options());
    if (!options) return call.fail(options.error());
    const LocalOptions& local = options->local;
    if (local.many && local.replace) {
        return call.fail(category::kInvalidValue, "only one document can be replaced at a time");
    }
    const auto filter = write_filter(call, args[3]);
    if (!filter) return std::unexpected(filter.error());
    const auto update = encode_document(runtime, args[4], local.replace ? "replacement" : "update",
                                        {.allow_array = !local.replace});
    if (!update) return call.fail(update.error());

    Reply reply;
    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        const auto collection = into->open(operation->connection);
        const auto run = local.replace ? &mongoc_collection_replace_one
            : local.many               ? &mongoc_collection_update_many
                                       : &mongoc_collection_update_one;
        bson_error_t error{};
        if (!run(collection.get(), filter->get(), update->get(), options->driver.get(),
                 reply.out(), &error)) {
            return call.fail(error, &reply.doc);
        }
    }

    ValueBuilder builder(runtime);
    LispVal upserted = nb::False;
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, &reply.doc, "upsertedId")) {
        const auto id = decode_value(builder, &iter);
        if (!id) return id;
        upserted = *id;
    }
    return string_map(builder, {
        {"matched", builder.integer(reply.integer("matchedCount"))},
        {"modified", builder.integer(reply.integer("modifiedCount"))},
        {"upsertedId", upserted},
    });
}

/// (%mongo-delete client db collection filter opts) -> number deleted
PrimitiveResult primitive_delete(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "delete");
    const auto from = target(call, args);
    if (!from) return std::unexpected(from.error());
    const auto filter = write_filter(call, args[3]);
    if (!filter) return std::unexpected(filter.error());
    auto options = parse_options(runtime, args[4], delete_options());
    if (!options) return call.fail(options.error());

    Reply reply;
    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        const auto collection = from->open(operation->connection);
        const auto run = options->local.many ? &mongoc_collection_delete_many
                                             : &mongoc_collection_delete_one;
        bson_error_t error{};
        if (!run(collection.get(), filter->get(), options->driver.get(), reply.out(), &error)) {
            return call.fail(error, &reply.doc);
        }
    }
    ValueBuilder builder(runtime);
    return builder.integer(reply.integer("deletedCount"));
}

/// (%mongo-collection-drop client db collection) -> #t, also when it was missing
PrimitiveResult primitive_collection_drop(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "drop-collection");
    const auto which = target(call, args);
    if (!which) return std::unexpected(which.error());
    const auto lease = call.lease();
    if (!lease) return std::unexpected(lease.error());
    const CollectionPtr collection(mongoc_client_get_collection(
        lease->get(), which->db.c_str(), which->collection.c_str()));
    bson_error_t error{};
    constexpr std::uint32_t kNamespaceNotFound = 26;
    if (!mongoc_collection_drop(collection.get(), &error) && error.code != kNamespaceNotFound) {
        return call.fail(error, nullptr);
    }
    return nb::True;
}

// ---------------------------------------------------------------------------
// Reads

/// (%mongo-count client db collection filter opts) -> count
PrimitiveResult primitive_count(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "count");
    const auto from = target(call, args);
    if (!from) return std::unexpected(from.error());
    const auto filter = encode_document(runtime, args[3], "filter", {.nil_is_empty = true});
    if (!filter) return call.fail(filter.error());
    auto options = parse_options(runtime, args[4], count_options());
    if (!options) return call.fail(options.error());
    const bool estimated = options->local.estimated;
    if (estimated) {
        options = parse_options(runtime, args[4], estimated_count_options());
        if (!options) return call.fail(options.error());
        if (bson_count_keys(filter->get()) != 0) {
            return call.fail(category::kInvalidValue, "an estimated count takes no filter");
        }
    }

    std::int64_t count = 0;
    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        const auto collection = from->open(operation->connection);
        Reply reply;
        bson_error_t error{};
        count = estimated
            ? mongoc_collection_estimated_document_count(
                  collection.get(), options->driver.get(), nullptr, reply.out(), &error)
            : mongoc_collection_count_documents(collection.get(), filter->get(),
                                                options->driver.get(), nullptr, reply.out(), &error);
        if (count < 0) return call.fail(error, &reply.doc);
    }
    ValueBuilder builder(runtime);
    return builder.integer(count);
}

/// Open a cursor with `make`, a driver call that takes a collection, and return
/// its id. The query itself is sent by the first cursor-next.
template <typename Make>
PrimitiveResult open_cursor(Call& call, const Target& from, ParsedOptions& options, Make&& make) {
    const auto batch = option_integer(options.driver.get(), "batchSize").value_or(0);
    if (batch > std::numeric_limits<std::int32_t>::max()) {
        return call.fail(category::kInvalidValue, "option batch-size: is too large");
    }
    auto operation = Operation::begin(call, options);
    if (!operation) return std::unexpected(operation.error());
    mongoc_cursor_t* cursor = nullptr;
    {
        // The cursor copies what it needs from the collection.
        const auto collection = from.open(operation->connection);
        cursor = make(collection.get());
    }
    const auto opened = std::make_shared<Cursor>(
        call.client, std::move(operation->connection), cursor, call.runtime.serial,
        batch > 0 ? static_cast<std::uint32_t>(batch) : kDefaultBatch, options.local.decode(),
        call.token);
    // Options the driver refuses show at once.
    bson_error_t error{};
    const bson_t* reply = nullptr;
    if (mongoc_cursor_error_document(cursor, &error, &reply)) return call.fail(error, reply);

    const auto id = Registry::instance().add_cursor(from.client_id, opened);
    if (!id) return call.fail(category::kClosed, "the client was closed");
    ValueBuilder builder(call.runtime);
    return builder.integer(*id);
}

/// (%mongo-find client db collection filter opts) -> cursor id
PrimitiveResult primitive_find(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "find");
    const auto from = target(call, args);
    if (!from) return std::unexpected(from.error());
    const auto filter = encode_document(runtime, args[3], "filter", {.nil_is_empty = true});
    if (!filter) return call.fail(filter.error());
    auto options = parse_options(runtime, args[4], find_options());
    if (!options) return call.fail(options.error());
    return open_cursor(call, *from, *options, [&](mongoc_collection_t* collection) {
        return mongoc_collection_find_with_opts(
            collection, filter->get(), options->driver.get(), nullptr);
    });
}

/// (%mongo-aggregate client db collection pipeline opts) -> cursor id
PrimitiveResult primitive_aggregate(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "aggregate");
    const auto from = target(call, args);
    if (!from) return std::unexpected(from.error());
    const auto pipeline = encode_document(runtime, args[3], "pipeline", {.pipeline = true});
    if (!pipeline) return call.fail(pipeline.error());
    auto options = parse_options(runtime, args[4], aggregate_options());
    if (!options) return call.fail(options.error());
    return open_cursor(call, *from, *options, [&](mongoc_collection_t* collection) {
        return mongoc_collection_aggregate(collection, MONGOC_QUERY_NONE, pipeline->get(),
                                           options->driver.get(), nullptr);
    });
}

/// (%mongo-distinct client db collection field filter opts) -> vector of values
PrimitiveResult primitive_distinct(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "distinct");
    const auto from = target(call, args);
    if (!from) return std::unexpected(from.error());
    const auto field = call.text(args[3], "the field");
    if (!field) return std::unexpected(field.error());
    const auto filter = encode_document(runtime, args[4], "filter", {.nil_is_empty = true});
    if (!filter) return call.fail(filter.error());
    auto options = parse_options(runtime, args[5], distinct_options());
    if (!options) return call.fail(options.error());

    const BsonPtr command(bson_new());
    BSON_APPEND_UTF8(command.get(), "distinct", from->collection.c_str());
    BSON_APPEND_UTF8(command.get(), "key", field->c_str());
    BSON_APPEND_DOCUMENT(command.get(), "query", filter->get());
    Reply reply;
    {
        const auto operation = Operation::begin(call, *options);
        if (!operation) return std::unexpected(operation.error());
        bson_error_t error{};
        if (!mongoc_client_read_command_with_opts(operation->client(), from->db.c_str(),
                                                  command.get(), nullptr, options->driver.get(),
                                                  reply.out(), &error)) {
            return call.fail(error, &reply.doc);
        }
    }
    ValueBuilder builder(runtime);
    bson_iter_t iter;
    if (!bson_iter_init_find(&iter, &reply.doc, "values") || !BSON_ITER_HOLDS_ARRAY(&iter)) {
        return builder.vector({});
    }
    return decode_value(builder, &iter, options->local.decode());
}

// ---------------------------------------------------------------------------
// Names and indexes

/// The driver's list of names, as a vector of strings. Frees `names`.
PrimitiveResult names_to_vector(Call& call, char** names, const bson_error_t& error) {
    if (names == nullptr) return call.fail(error, nullptr);
    const std::unique_ptr<char*, void (*)(char**)> owned(names, &bson_strfreev);
    ValueBuilder builder(call.runtime);
    std::vector<LispVal> values;
    for (char** name = names; *name != nullptr; ++name) {
        const auto value = builder.string(*name);
        if (!value) return value;
        values.push_back(*value);
    }
    return builder.vector(std::move(values));
}

/// (%mongo-list-databases client) -> vector of names
PrimitiveResult primitive_list_databases(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "list-databases");
    if (const auto id = call.open_client(args[0]); !id) return std::unexpected(id.error());
    const auto lease = call.lease();
    if (!lease) return std::unexpected(lease.error());
    bson_error_t error{};
    char** names = mongoc_client_get_database_names_with_opts(lease->get(), nullptr, &error);
    return names_to_vector(call, names, error);
}

/// (%mongo-list-collections client db) -> vector of names
PrimitiveResult primitive_list_collections(const RuntimeBinding& runtime,
                                           const PrimitiveArgs args) {
    Call call(runtime, "list-collections");
    if (const auto id = call.open_client(args[0]); !id) return std::unexpected(id.error());
    const auto db = call.text(args[1], "the database name");
    if (!db) return std::unexpected(db.error());
    if (db->empty()) return call.fail(category::kInvalidValue, "the database name is empty");
    const auto lease = call.lease();
    if (!lease) return std::unexpected(lease.error());
    const std::unique_ptr<mongoc_database_t,
                          DriverDeleter<mongoc_database_t, mongoc_database_destroy>>
        database(mongoc_client_get_database(lease->get(), db->c_str()));
    bson_error_t error{};
    char** names = mongoc_database_get_collection_names_with_opts(database.get(), nullptr, &error);
    return names_to_vector(call, names, error);
}

/// (%mongo-index-create client db collection keys opts) -> the index's name
PrimitiveResult primitive_index_create(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "create-index");
    const auto on = target(call, args);
    if (!on) return std::unexpected(on.error());
    const auto keys = encode_document(runtime, args[3], "keys", {.order_matters = true});
    if (!keys) return call.fail(keys.error());
    if (bson_count_keys(keys->get()) == 0) {
        return call.fail(category::kInvalidValue, "keys: names no field");
    }
    auto options = parse_options(runtime, args[4], index_options());
    if (!options) return call.fail(options.error());
    if (!bson_has_field(options->driver.get(), "name")) {
        // The name every MongoDB client gives: "sym_1_px_-1".
        char* name = mongoc_collection_keys_to_index_string(keys->get());
        if (name == nullptr) {
            return call.fail(category::kInvalidValue,
                             "keys: each must be 1, -1 or an index type such as \"text\"");
        }
        BSON_APPEND_UTF8(options->driver.get(), "name", name);
        bson_free(name);
    }
    bson_iter_t iter;
    bson_iter_init_find(&iter, options->driver.get(), "name");
    const std::string name = bson_iter_utf8(&iter, nullptr);
    const std::unique_ptr<mongoc_index_model_t,
                          DriverDeleter<mongoc_index_model_t, mongoc_index_model_destroy>>
        model(mongoc_index_model_new(keys->get(), options->driver.get()));
    {
        // The options above describe the index. These are the command's.
        ParsedOptions run{BsonPtr(bson_new()), options->local};
        const auto operation = Operation::begin(call, run);
        if (!operation) return std::unexpected(operation.error());
        const auto collection = on->open(operation->connection);
        mongoc_index_model_t* const models[] = {model.get()};
        Reply reply;
        bson_error_t error{};
        if (!mongoc_collection_create_indexes_with_opts(collection.get(), models, 1,
                                                        run.driver.get(), reply.out(), &error)) {
            return call.fail(error, &reply.doc);
        }
    }
    return detail::make_eta_string(runtime, name);
}

/// (%mongo-index-drop client db collection name) -> #t
PrimitiveResult primitive_index_drop(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "drop-index");
    const auto on = target(call, args);
    if (!on) return std::unexpected(on.error());
    const auto name = call.text(args[3], "the index name");
    if (!name) return std::unexpected(name.error());
    if (name->empty() || *name == "*") {
        return call.fail(category::kInvalidValue, "name one index; \"*\" is refused here");
    }
    const auto lease = call.lease();
    if (!lease) return std::unexpected(lease.error());
    const CollectionPtr collection(mongoc_client_get_collection(
        lease->get(), on->db.c_str(), on->collection.c_str()));
    bson_error_t error{};
    if (!mongoc_collection_drop_index_with_opts(collection.get(), name->c_str(), nullptr, &error)) {
        return call.fail(error, nullptr);
    }
    return nb::True;
}

// ---------------------------------------------------------------------------
// Cursors

[[nodiscard]] std::unexpected<RuntimeError> cursor_failure(Call& call, const CursorError error) {
    if (error == CursorError::WrongActor) {
        return call.fail(category::kWrongActor,
                         "a cursor can be used only by the actor that opened it");
    }
    return call.fail(category::kClosed, "the cursor is closed, or was never open");
}

/// (%mongo-cursor-next cursor n) -> vector of up to n documents, or #f at the
/// end, which closes the cursor. For n = 0 the cursor's batch size applies.
PrimitiveResult primitive_cursor_next(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "cursor-next");
    const auto id = call.integer(args[0], "cursor");
    if (!id) return std::unexpected(id.error());
    const auto wanted = call.integer(args[1], "the number of documents");
    if (!wanted) return std::unexpected(wanted.error());
    if (*wanted < 0) {
        return call.fail(category::kInvalidValue, "the number of documents must be 0 or more");
    }
    Registry& registry = Registry::instance();
    const auto cursor = registry.find_cursor(*id, runtime.serial);
    if (!cursor) return cursor_failure(call, cursor.error());
    call.client = (*cursor)->client;
    call.session = (*cursor)->session();
    call.token = (*cursor)->token;
    Usage usage;
    if ((*cursor)->get() != nullptr && !usage.begin(call.session, call.token)) {
        registry.remove_cursor(*id);
        return call.fail(category::kCancelled, "its cancel token is already cancelled");
    }
    const DecodeOptions decode = (*cursor)->decode;
    const std::int64_t limit = *wanted > 0 ? *wanted : (*cursor)->batch_size;

    ValueBuilder batch(runtime);
    std::vector<LispVal> documents;
    mongoc_cursor_t* const driver_cursor = (*cursor)->get();
    while (driver_cursor != nullptr && static_cast<std::int64_t>(documents.size()) < limit) {
        const bson_t* doc = nullptr;
        call.start();
        if (!mongoc_cursor_next(driver_cursor, &doc)) {
            bson_error_t error{};
            const bson_t* reply = nullptr;
            if (mongoc_cursor_error_document(driver_cursor, &error, &reply)) {
                const auto failure = call.fail(error, reply);  // reads `reply`, the cursor's
                registry.remove_cursor(*id);
                return failure;
            }
            (*cursor)->finish();
            break;
        }
        PrimitiveResult value;
        {
            // Its own builder, so that the batch keeps one root per document
            // and not one for every value in it.
            ValueBuilder one(runtime);
            value = decode_document(one, doc, decode);
        }
        if (!value) {
            registry.remove_cursor(*id);  // the document is lost, so is the cursor
            return value;
        }
        documents.push_back(batch.keep(*value));
    }
    if (documents.empty()) {
        registry.remove_cursor(*id);
        return nb::False;
    }
    return batch.vector(std::move(documents));
}

/// (%mongo-cursor-close! cursor) -> #t, also when it is already closed
PrimitiveResult primitive_cursor_close(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "cursor-close");
    const auto id = call.integer(args[0], "cursor");
    if (!id) return std::unexpected(id.error());
    Registry& registry = Registry::instance();
    const auto cursor = registry.find_cursor(*id, runtime.serial);
    if (!cursor && cursor.error() == CursorError::WrongActor) {
        return cursor_failure(call, cursor.error());
    }
    registry.remove_cursor(*id);
    return nb::True;
}

// ---------------------------------------------------------------------------
// ObjectIds and decimals. No client needed.

[[nodiscard]] const std::vector<std::uint8_t>* bytes_of(const RuntimeBinding& runtime,
                                                        const LispVal value,
                                                        const std::size_t size) {
    if (!nb::ops::is_boxed(value) || nb::ops::tag(value) != nb::Tag::HeapObject) return nullptr;
    const auto* bytes =
        runtime.heap->try_get_as<ObjectKind::ByteVector, types::ByteVector>(nb::ops::payload(value));
    return bytes != nullptr && bytes->data.size() == size ? &bytes->data : nullptr;
}

/// (%mongo-oid-parse text) -> 12 bytes
PrimitiveResult primitive_oid_parse(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "oid");
    const auto text = call.text(args[0], "an ObjectId");
    if (!text) return std::unexpected(text.error());
    if (!bson_oid_is_valid(text->data(), text->size())) {
        return call.fail(category::kInvalidValue, "an ObjectId is 24 hexadecimal digits");
    }
    bson_oid_t oid;
    bson_oid_init_from_string(&oid, text->c_str());
    ValueBuilder builder(runtime);
    return builder.bytes(oid.bytes, sizeof oid.bytes);
}

/// (%mongo-oid-new) -> 12 bytes of a new ObjectId
PrimitiveResult primitive_oid_new(const RuntimeBinding& runtime, PrimitiveArgs) {
    bson_oid_t oid;
    bson_oid_init(&oid, nullptr);
    ValueBuilder builder(runtime);
    return builder.bytes(oid.bytes, sizeof oid.bytes);
}

/// (%mongo-oid->string bytes) -> 24 hexadecimal digits
PrimitiveResult primitive_oid_to_string(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    const auto* bytes = bytes_of(runtime, args[0], 12);
    if (bytes == nullptr) {
        return Call(runtime, "oid->string").fail(category::kInvalidValue, "not an ObjectId");
    }
    bson_oid_t oid;
    bson_oid_init_from_data(&oid, bytes->data());
    char text[25];
    bson_oid_to_string(&oid, text);
    return detail::make_eta_string(runtime, text);
}

/// (%mongo-oid-timestamp bytes) -> when it was made, in epoch milliseconds
PrimitiveResult primitive_oid_timestamp(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    const auto* bytes = bytes_of(runtime, args[0], 12);
    if (bytes == nullptr) {
        return Call(runtime, "oid-timestamp").fail(category::kInvalidValue, "not an ObjectId");
    }
    bson_oid_t oid;
    bson_oid_init_from_data(&oid, bytes->data());
    ValueBuilder builder(runtime);
    return builder.integer(static_cast<std::int64_t>(bson_oid_get_time_t(&oid)) * 1000);
}

/// (%mongo-decimal-parse text) -> 16 bytes
PrimitiveResult primitive_decimal_parse(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "decimal");
    const auto text = call.text(args[0], "a decimal");
    if (!text) return std::unexpected(text.error());
    bson_decimal128_t decimal;
    if (!bson_decimal128_from_string(text->c_str(), &decimal)) {
        return call.fail(category::kInvalidValue,
                         "\"" + *text + "\" is not a number a Decimal128 can hold exactly");
    }
    std::uint8_t bytes[16];
    decimal_to_bytes(decimal, bytes);
    ValueBuilder builder(runtime);
    return builder.bytes(bytes, sizeof bytes);
}

/// (%mongo-decimal->string bytes) -> text such as "1.10"
PrimitiveResult primitive_decimal_to_string(const RuntimeBinding& runtime,
                                            const PrimitiveArgs args) {
    const auto* bytes = bytes_of(runtime, args[0], 16);
    if (bytes == nullptr) {
        return Call(runtime, "decimal->string").fail(category::kInvalidValue, "not a decimal");
    }
    const auto decimal = decimal_from_bytes(bytes->data());
    char text[BSON_DECIMAL128_STRING];
    bson_decimal128_to_string(&decimal, text);
    return detail::make_eta_string(runtime, text);
}

// ---------------------------------------------------------------------------
// Registration

struct PrimitiveSpec {
    const char* name;
    std::uint32_t arity;
    std::uint8_t has_rest;
    PrimitiveResult (*fn)(const RuntimeBinding&, PrimitiveArgs);
};

/// Every primitive of the sidecar. eta.toml's [native] primitives must list
/// the same ones.
constexpr PrimitiveSpec kPrimitives[] = {
    {"%mongo-version", 0u, 0u, &primitive_version},
    {"%mongo-connect", 2u, 0u, &primitive_connect},
    {"%mongo-close!", 1u, 0u, &primitive_close},
    {"%mongo-ping", 1u, 0u, &primitive_ping},
    {"%mongo-command", 4u, 0u, &primitive_command},
    {"%mongo-last-error", 1u, 0u, &primitive_last_error},
    {"%mongo-insert", 5u, 0u, &primitive_insert},
    {"%mongo-update", 6u, 0u, &primitive_update},
    {"%mongo-delete", 5u, 0u, &primitive_delete},
    {"%mongo-collection-drop", 3u, 0u, &primitive_collection_drop},
    {"%mongo-count", 5u, 0u, &primitive_count},
    {"%mongo-find", 5u, 0u, &primitive_find},
    {"%mongo-aggregate", 5u, 0u, &primitive_aggregate},
    {"%mongo-distinct", 6u, 0u, &primitive_distinct},
    {"%mongo-find-columns", 6u, 0u, &primitive_find_columns},
    {"%mongo-bulk-write", 5u, 0u, &primitive_bulk_write},
    {"%mongo-list-databases", 1u, 0u, &primitive_list_databases},
    {"%mongo-list-collections", 2u, 0u, &primitive_list_collections},
    {"%mongo-index-create", 5u, 0u, &primitive_index_create},
    {"%mongo-index-drop", 4u, 0u, &primitive_index_drop},
    {"%mongo-session-start", 2u, 0u, &primitive_session_start},
    {"%mongo-session-end!", 1u, 0u, &primitive_session_end},
    {"%mongo-txn-start!", 2u, 0u, &primitive_txn_start},
    {"%mongo-txn-commit!", 1u, 0u, &primitive_txn_commit},
    {"%mongo-txn-retry!", 1u, 0u, &primitive_txn_retry},
    {"%mongo-cancel-token", 1u, 0u, &primitive_cancel_token},
    {"%mongo-cancel!", 1u, 0u, &primitive_cancel},
    {"%mongo-cursor-next", 2u, 0u, &primitive_cursor_next},
    {"%mongo-cursor-close!", 1u, 0u, &primitive_cursor_close},
    {"%mongo-oid-new", 0u, 0u, &primitive_oid_new},
    {"%mongo-oid-parse", 1u, 0u, &primitive_oid_parse},
    {"%mongo-oid->string", 1u, 0u, &primitive_oid_to_string},
    {"%mongo-oid-timestamp", 1u, 0u, &primitive_oid_timestamp},
    {"%mongo-decimal-parse", 1u, 0u, &primitive_decimal_parse},
    {"%mongo-decimal->string", 1u, 0u, &primitive_decimal_to_string},
};

/// One runtime's callables, at addresses that stay valid while they are held.
using BoundPrimitives = std::unique_ptr<PrimitiveFunc[]>;

/// Keyed by runtime context, and kept only for a host that does not copy the
/// callables as they are registered (no copies_callables_on_register). A
/// later runtime at the same address replaces the entry.
std::mutex g_bound_mutex;
std::unordered_map<const void*, BoundPrimitives> g_bound;

void report_error(const EtaNativeApiV1* api, const std::string& message) {
    if (api != nullptr && api->report_error != nullptr) {
        api->report_error(api->user_data, message.c_str());
    }
}

/// The driver is initialised once per process. It is never cleaned up:
/// mongoc_cleanup() while the library unloads at exit could wait for driver
/// threads that Windows has already stopped.
void init_driver_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        install_log_handler();
        mongoc_init();
        // Names this package in the server's connection log.
        mongoc_handshake_data_append("eta-mongodb", kExtensionVersion, nullptr);
    });
}

} // namespace

int register_mongodb_primitives(const EtaNativeApiV1* api) {
    if (api == nullptr || api->register_primitive == nullptr) {
        report_error(api, "mongodb sidecar requires register_primitive callback support");
        return ETA_NATIVE_STATUS_ERROR;
    }
    const auto runtime = detail::runtime_binding_from_api(*api);
    if (!runtime) {
        report_error(api, "mongodb sidecar: " + runtime.error());
        return ETA_NATIVE_STATUS_ERROR;
    }

    init_driver_once();

    auto bound = std::make_unique<PrimitiveFunc[]>(std::size(kPrimitives));
    for (std::size_t i = 0; i < std::size(kPrimitives); ++i) {
        const PrimitiveSpec& spec = kPrimitives[i];
        bound[i] = [binding = *runtime, fn = spec.fn](const PrimitiveArgs args) -> PrimitiveResult {
            return fn(binding, args);
        };
        if (api->register_primitive(
                api->user_data, spec.name, spec.arity, spec.has_rest, &bound[i])
            != ETA_NATIVE_STATUS_OK) {
            return ETA_NATIVE_STATUS_ERROR;
        }
    }

    const bool host_copies = ETA_NATIVE_API_V1_HAS_FIELD(api, copies_callables_on_register)
        && api->copies_callables_on_register != 0;
    if (!host_copies) {
        const std::lock_guard<std::mutex> guard(g_bound_mutex);
        g_bound.insert_or_assign(api->runtime_context, std::move(bound));
    }
    return ETA_NATIVE_STATUS_OK;
}

} // namespace eta::mongodb_sidecar
