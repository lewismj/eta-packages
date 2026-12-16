#pragma once

/**
 * @file mongodb_call.h
 * @brief What every primitive needs: its arguments, its connection, its errors.
 *
 * Every primitive follows the same order: convert all arguments to BSON, then
 * take a connection, then call the driver, then build the result. So a bad
 * argument never leaves a half-finished operation, and no Eta value is used
 * while a call waits for the server.
 */

#include "eta/mongodb/mongodb_bson.h"
#include "eta/mongodb/mongodb_error.h"
#include "eta/mongodb/mongodb_options.h"
#include "eta/mongodb/mongodb_registry.h"
#include "eta/mongodb/mongodb_value_builder.h"
#include "eta/mongodb/mongodb_value_helpers.h"

#include "eta/runtime/numeric_value.h"
#include "eta/runtime/string_view.h"
#include "eta/runtime/types/primitive.h"
#include "eta/runtime/types/types.h"

#include <mongoc/mongoc.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace eta::mongodb_sidecar {

namespace nb = eta::runtime::nanbox;
namespace types = eta::runtime::types;
using detail::LispVal;
using detail::RuntimeBinding;
using detail::RuntimeError;
using eta::runtime::memory::heap::ObjectKind;
using eta::runtime::types::PrimitiveArgs;
using eta::runtime::types::PrimitiveFunc;
using PrimitiveResult = std::expected<LispVal, RuntimeError>;
using Clock = std::chrono::steady_clock;

template <typename T, void (*Destroy)(T*)>
struct DriverDeleter {
    void operator()(T* object) const noexcept { Destroy(object); }
};
using CollectionPtr = std::unique_ptr<
    mongoc_collection_t, DriverDeleter<mongoc_collection_t, mongoc_collection_destroy>>;

/// A bson_t the driver fills in. It sets it even when the call fails.
struct Reply {
    Reply() { bson_init(&doc); }
    ~Reply() { bson_destroy(&doc); }
    Reply(const Reply&) = delete;
    Reply& operator=(const Reply&) = delete;
    /// For driver functions that initialise the reply themselves.
    bson_t* out() {
        bson_destroy(&doc);
        return &doc;
    }
    [[nodiscard]] std::int64_t integer(const char* key) const {
        bson_iter_t iter;
        return bson_iter_init_find(&iter, &doc, key) ? bson_iter_as_int64(&iter) : 0;
    }
    bson_t doc;
};

/// One primitive call: its name in messages, its runtime and its client.
class Call {
public:
    Call(const RuntimeBinding& runtime, const char* operation)
        : runtime(runtime), operation_(operation) {}

    [[nodiscard]] std::unexpected<RuntimeError> fail(MongoError error);

    [[nodiscard]] std::unexpected<RuntimeError> fail(const char* category, std::string message) {
        return fail(MongoError{category, std::move(message), {}});
    }

    [[nodiscard]] std::unexpected<RuntimeError> fail(const EncodeError& error) {
        return fail(error.ambiguous_order ? category::kAmbiguousOrder : category::kInvalidValue,
                    error.message);
    }

    /// The driver call that began at the last start() failed.
    [[nodiscard]] std::unexpected<RuntimeError> fail(const bson_error_t& error,
                                                     const bson_t* reply) {
        CallTiming timing;
        timing.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_);
        if (client) timing.socket_timeout = client->limits().socket_timeout;
        MongoError failure = driver_error(error, reply, timing);
        if (token && token->cancelled()) {
            failure.category = category::kCancelled;
            failure.message = "the operation was cancelled: " + failure.message;
        }
        return fail(std::move(failure));
    }

    void start() { start_ = Clock::now(); }

    [[nodiscard]] std::expected<std::int64_t, RuntimeError> integer(const LispVal value,
                                                                    const char* what) {
        const auto n = eta::runtime::classify_numeric(value, *runtime.heap);
        if (!n.is_fixnum()) return fail(category::kInvalidValue, std::string(what) + " must be an integer");
        return n.int_val;
    }

    [[nodiscard]] std::expected<std::string, RuntimeError> text(const LispVal value,
                                                                const char* what) {
        const auto view = eta::runtime::StringView::try_from(value, *runtime.intern_table);
        if (!view) return fail(category::kInvalidValue, std::string(what) + " must be a string");
        if (!bson_utf8_validate(view->data(), view->size(), false)) {
            return fail(category::kInvalidValue,
                        std::string(what) + " must be valid UTF-8 without NULs");
        }
        return std::string(view->view());
    }

    /// Look up the client a primitive was given. Sets `client`.
    [[nodiscard]] std::expected<std::int64_t, RuntimeError> open_client(const LispVal value) {
        const auto id = integer(value, "client");
        if (!id) return id;
        client = Registry::instance().find_client(*id);
        if (!client) return fail(category::kClosed, "the client is closed, or was never open");
        return id;
    }

    [[nodiscard]] std::expected<Lease, RuntimeError> lease() {
        auto lease = client->acquire();
        if (lease) {
            start();
            return std::move(*lease);
        }
        if (lease.error() == AcquireError::Closed) {
            return fail(category::kClosed, "the client was closed");
        }
        return fail(category::kPoolExhausted,
                    "all " + std::to_string(client->limits().max_in_use)
                        + " connections were busy for "
                        + std::to_string(client->limits().wait.count())
                        + " ms; close cursors that are no longer needed, or raise max-pool-size");
    }

    const RuntimeBinding& runtime;
    std::shared_ptr<Client> client;
    std::shared_ptr<Session> session;   ///< Set while an operation runs in one.
    std::shared_ptr<CancelToken> token; ///< Set while an operation runs with one.

private:
    const char* operation_;
    Clock::time_point start_{Clock::now()};
};

/// The connection an operation runs on, and its exclusive use of the session and
/// cancel token it was given.
class Operation {
public:
    /// Takes the options `session` and `cancel` into account: names the session
    /// in options.driver, and fails when the token is already cancelled.
    [[nodiscard]] static std::expected<Operation, RuntimeError> begin(Call& call,
                                                                      ParsedOptions& options);

    [[nodiscard]] mongoc_client_t* client() const noexcept { return connection.get(); }

    Connection connection;

    /// Declared after `connection`, so that it ends first.
    Usage usage;
};

/// The client, database and collection most primitives start with.
struct Target {
    std::int64_t client_id;
    std::string db;
    std::string collection;

    [[nodiscard]] CollectionPtr open(const Connection& connection) const {
        return CollectionPtr(
            mongoc_client_get_collection(connection.get(), db.c_str(), collection.c_str()));
    }
};

[[nodiscard]] inline std::expected<Target, RuntimeError> target(Call& call, const PrimitiveArgs args) {
    const auto id = call.open_client(args[0]);
    if (!id) return std::unexpected(id.error());
    auto db = call.text(args[1], "the database name");
    if (!db) return std::unexpected(db.error());
    auto collection = call.text(args[2], "the collection name");
    if (!collection) return std::unexpected(collection.error());
    if (db->empty() || collection->empty()) {
        return call.fail(category::kInvalidValue, "a database or collection name is empty");
    }
    return Target{*id, std::move(*db), std::move(*collection)};
}

/// The elements of an Eta vector, or null when `value` is none.
[[nodiscard]] inline const std::vector<LispVal>* vector_elements(const RuntimeBinding& runtime,
                                                                 const LispVal value) {
    if (!nb::ops::is_boxed(value) || nb::ops::tag(value) != nb::Tag::HeapObject) return nullptr;
    const auto* vector =
        runtime.heap->try_get_as<ObjectKind::Vector, types::Vector>(nb::ops::payload(value));
    return vector != nullptr ? &vector->elements : nullptr;
}

/// The filter of a write. '() is refused: it is what an empty list or a failed
/// lookup gives, and it would match every document.
[[nodiscard]] std::expected<BsonPtr, RuntimeError> write_filter(
    Call& call, LispVal value, std::string_view name = "filter");

/// The document to insert, with a new ObjectId in front if it has no _id.
[[nodiscard]] std::expected<BsonPtr, RuntimeError> new_document(
    Call& call, LispVal value, std::string_view name);

/// A hash map with string keys. The values must be rooted in `builder`.
[[nodiscard]] PrimitiveResult string_map(
    ValueBuilder& builder, const std::vector<std::pair<const char*, PrimitiveResult>>& fields);

/// Text of the last error in the process, or empty.
[[nodiscard]] std::string last_error_text();

// Primitives that have files of their own.
PrimitiveResult primitive_bulk_write(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_find_columns(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_session_start(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_session_end(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_txn_start(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_txn_commit(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_txn_retry(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_cancel_token(const RuntimeBinding& runtime, PrimitiveArgs args);
PrimitiveResult primitive_cancel(const RuntimeBinding& runtime, PrimitiveArgs args);

} // namespace eta::mongodb_sidecar
