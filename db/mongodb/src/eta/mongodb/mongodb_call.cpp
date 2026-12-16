#include "eta/mongodb/mongodb_call.h"

#include <mutex>

namespace eta::mongodb_sidecar {

namespace {

std::mutex g_last_error_mutex;
std::string g_last_error;

} // namespace

std::string last_error_text() {
    const std::lock_guard lock(g_last_error_mutex);
    return g_last_error;
}

std::unexpected<RuntimeError> Call::fail(MongoError error) {
    std::string text = error_text(operation_, error);
    {
        const std::lock_guard lock(g_last_error_mutex);
        g_last_error = text;
    }
    if (client) client->set_last_error(text);
    if (session && error.category == std::string_view(category::kWriteConflict)) {
        session->retries.error = error;
    }
    return std::unexpected(eta::runtime::error::make_tagged_error(
        error.category, std::move(text), std::move(error.fields)));
}

std::expected<Operation, RuntimeError> Operation::begin(Call& call, ParsedOptions& options) {
    const LocalOptions& local = options.local;
    Registry& registry = Registry::instance();
    Operation operation;
    bson_error_t error{};

    std::shared_ptr<CancelToken> token;
    if (local.cancel != 0) {
        token = registry.find_token(local.cancel);
        if (!token || token->client != call.client) {
            return call.fail(category::kInvalidValue,
                             "option cancel: is not a cancel token of this client");
        }
    }

    if (local.session != 0) {
        auto session = registry.find_session(local.session, call.runtime.serial);
        if (!session && session.error() == CursorError::WrongActor) {
            return call.fail(category::kWrongActor,
                             "a session can be used only by the actor that started it");
        }
        if (!session) return call.fail(category::kClosed, "the session has ended, or never started");
        if ((*session)->client != call.client) {
            return call.fail(category::kInvalidValue, "option session: belongs to another client");
        }
        operation.connection.session = std::move(*session);
        call.start();
    } else {
        auto lease = call.lease();
        if (!lease) return std::unexpected(lease.error());
        if (token) {
            // The server stops operations by session, so this one needs its own.
            mongoc_client_session_t* own =
                mongoc_client_start_session(lease->get(), nullptr, &error);
            if (own == nullptr) return call.fail(error, nullptr);
            operation.connection.session = std::make_shared<Session>(
                call.client, std::move(*lease), own, call.runtime.serial);
        } else {
            operation.connection.lease.emplace(std::move(*lease));
        }
    }

    const auto& session = operation.connection.session;
    if (!operation.usage.begin(session, token)) {
        return call.fail(category::kCancelled, "its cancel token is already cancelled");
    }
    if (session && !mongoc_client_session_append(session->get(), options.driver.get(), &error)) {
        return call.fail(error, nullptr);
    }
    call.session = session;
    call.token = std::move(token);
    return operation;
}

std::expected<BsonPtr, RuntimeError> write_filter(Call& call, const LispVal value,
                                                  const std::string_view name) {
    if (value == nb::Nil) {
        return call.fail(category::kInvalidValue,
                         std::string(name)
                             + ": '() is refused here because it would match every document; "
                               "if that is intended, write (hash-map)");
    }
    auto filter = encode_document(call.runtime, value, name);
    if (!filter) return call.fail(filter.error());
    return std::move(*filter);
}

std::expected<BsonPtr, RuntimeError> new_document(Call& call, const LispVal value,
                                                  const std::string_view name) {
    auto document = encode_document(call.runtime, value, name);
    if (!document) return call.fail(document.error());
    if (bson_has_field(document->get(), "_id")) return std::move(*document);
    bson_oid_t id;
    bson_oid_init(&id, nullptr);
    BsonPtr with_id(bson_new());
    BSON_APPEND_OID(with_id.get(), "_id", &id);
    bson_concat(with_id.get(), document->get());
    return with_id;
}

PrimitiveResult string_map(ValueBuilder& builder,
                           const std::vector<std::pair<const char*, PrimitiveResult>>& fields) {
    std::vector<std::pair<LispVal, LispVal>> entries;
    for (const auto& [name, value] : fields) {
        if (!value) return value;
        const auto key = builder.string(name);
        if (!key) return key;
        entries.emplace_back(*key, *value);
    }
    return builder.hash_map(entries);
}

} // namespace eta::mongodb_sidecar
