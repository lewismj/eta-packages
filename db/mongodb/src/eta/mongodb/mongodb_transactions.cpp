// Sessions, transactions and cancel tokens.

#include "eta/mongodb/mongodb_call.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <thread>

namespace eta::mongodb_sidecar {

namespace {

/// How long mongo:with-transaction keeps trying, as MongoDB's other clients do.
constexpr std::int64_t kRetryMs = 120000;

/// How long mongo:cancel! waits for the operations to stop.
constexpr std::chrono::milliseconds kCancelPatience{5000};

/// The session a primitive was given. Sets call.session and call.client.
[[nodiscard]] std::expected<std::int64_t, RuntimeError> open_session(Call& call,
                                                                     const LispVal value) {
    const auto id = call.integer(value, "session");
    if (!id) return id;
    auto session = Registry::instance().find_session(*id, call.runtime.serial);
    if (!session && session.error() == CursorError::WrongActor) {
        return call.fail(category::kWrongActor,
                         "a session can be used only by the actor that started it");
    }
    if (!session) return call.fail(category::kClosed, "the session has ended, or never started");
    call.client = (*session)->client;
    call.session = std::move(*session);
    return id;
}

using ReadConcernPtr = std::unique_ptr<
    mongoc_read_concern_t, DriverDeleter<mongoc_read_concern_t, mongoc_read_concern_destroy>>;
using WriteConcernPtr = std::unique_ptr<
    mongoc_write_concern_t, DriverDeleter<mongoc_write_concern_t, mongoc_write_concern_destroy>>;
using TransactionOptionsPtr = std::unique_ptr<
    mongoc_transaction_opt_t, DriverDeleter<mongoc_transaction_opt_t, mongoc_transaction_opts_destroy>>;

/// {"level": "snapshot"}. Returns false for anything else.
[[nodiscard]] bool apply_read_concern(bson_iter_t* value, mongoc_transaction_opt_t* options) {
    bson_iter_t field;
    if (!BSON_ITER_HOLDS_DOCUMENT(value) || !bson_iter_recurse(value, &field)) return false;
    const ReadConcernPtr concern(mongoc_read_concern_new());
    while (bson_iter_next(&field)) {
        if (std::string_view(bson_iter_key(&field)) != "level" || !BSON_ITER_HOLDS_UTF8(&field)
            || !mongoc_read_concern_set_level(concern.get(), bson_iter_utf8(&field, nullptr))) {
            return false;
        }
    }
    mongoc_transaction_opts_set_read_concern(options, concern.get());
    return true;
}

/// {"w": "majority" or a number, "j": true, "wtimeout": 1000}. Returns false
/// for anything else.
[[nodiscard]] bool apply_write_concern(bson_iter_t* value, mongoc_transaction_opt_t* options) {
    bson_iter_t field;
    if (!BSON_ITER_HOLDS_DOCUMENT(value) || !bson_iter_recurse(value, &field)) return false;
    const WriteConcernPtr concern(mongoc_write_concern_new());
    while (bson_iter_next(&field)) {
        const std::string_view key = bson_iter_key(&field);
        if (key == "w" && BSON_ITER_HOLDS_INT32(&field) && bson_iter_int32(&field) > 0) {
            mongoc_write_concern_set_w(concern.get(), bson_iter_int32(&field));
        } else if (key == "w" && BSON_ITER_HOLDS_UTF8(&field)) {
            const char* tag = bson_iter_utf8(&field, nullptr);
            if (std::string_view(tag) == "majority") {
                mongoc_write_concern_set_w(concern.get(), MONGOC_WRITE_CONCERN_W_MAJORITY);
            } else {
                mongoc_write_concern_set_wtag(concern.get(), tag);
            }
        } else if (key == "j" && BSON_ITER_HOLDS_BOOL(&field)) {
            mongoc_write_concern_set_journal(concern.get(), bson_iter_bool(&field));
        } else if (key == "wtimeout" && BSON_ITER_HOLDS_INT(&field)) {
            mongoc_write_concern_set_wtimeout_int64(concern.get(), bson_iter_as_int64(&field));
        } else {
            return false;
        }
    }
    mongoc_transaction_opts_set_write_concern(options, concern.get());
    return true;
}

} // namespace

/// (%mongo-session-start client opts) -> session id
PrimitiveResult primitive_session_start(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "session-start");
    const auto client_id = call.open_client(args[0]);
    if (!client_id) return std::unexpected(client_id.error());
    const auto options = parse_options(runtime, args[1], session_options());
    if (!options) return call.fail(options.error());

    const std::unique_ptr<mongoc_session_opt_t,
                          DriverDeleter<mongoc_session_opt_t, mongoc_session_opts_destroy>>
        driver_options(mongoc_session_opts_new());
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, options->driver.get(), "causalConsistency")) {
        mongoc_session_opts_set_causal_consistency(driver_options.get(), bson_iter_bool(&iter));
    }
    if (bson_iter_init_find(&iter, options->driver.get(), "snapshot")) {
        mongoc_session_opts_set_snapshot(driver_options.get(), bson_iter_bool(&iter));
    }

    auto lease = call.lease();
    if (!lease) return std::unexpected(lease.error());
    bson_error_t error{};
    mongoc_client_session_t* started =
        mongoc_client_start_session(lease->get(), driver_options.get(), &error);
    if (started == nullptr) return call.fail(error, nullptr);
    const auto id = Registry::instance().add_session(
        *client_id,
        std::make_shared<Session>(call.client, std::move(*lease), started, runtime.serial));
    if (!id) return call.fail(category::kClosed, "the client was closed");
    ValueBuilder builder(runtime);
    return builder.integer(*id);
}

/// (%mongo-session-end! session) -> #t, also when it has already ended. Aborts
/// an open transaction and closes the session's cursors.
PrimitiveResult primitive_session_end(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "session-end");
    const auto id = call.integer(args[0], "session");
    if (!id) return std::unexpected(id.error());
    const auto session = Registry::instance().find_session(*id, runtime.serial);
    if (!session && session.error() == CursorError::WrongActor) {
        return call.fail(category::kWrongActor,
                         "a session can be ended only by the actor that started it");
    }
    Registry::instance().remove_session(*id);
    return nb::True;
}

/// (%mongo-txn-start! session opts) -> #t
PrimitiveResult primitive_txn_start(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "transaction");
    if (const auto id = open_session(call, args[0]); !id) return std::unexpected(id.error());
    const auto options = parse_options(runtime, args[1], transaction_options());
    if (!options) return call.fail(options.error());

    const TransactionOptionsPtr driver_options(mongoc_transaction_opts_new());
    std::int64_t timeout = kRetryMs;
    bson_iter_t iter;
    for (bson_iter_init(&iter, options->driver.get()); bson_iter_next(&iter);) {
        const std::string_view key = bson_iter_key(&iter);
        if (key == "readConcern" && !apply_read_concern(&iter, driver_options.get())) {
            return call.fail(category::kInvalidValue,
                             "option read-concern: must be such as (hash-map \"level\" \"snapshot\")");
        }
        if (key == "writeConcern" && !apply_write_concern(&iter, driver_options.get())) {
            return call.fail(category::kInvalidValue,
                             "option write-concern: must be such as (hash-map \"w\" \"majority\"), "
                             "with w, j and wtimeout only");
        }
        if (key == "maxCommitTimeMS") {
            mongoc_transaction_opts_set_max_commit_time_ms(driver_options.get(),
                                                           bson_iter_as_int64(&iter));
        }
        if (key == "timeoutMS") timeout = std::min(bson_iter_as_int64(&iter), std::int64_t{86400000});
    }

    Usage usage;
    (void)usage.begin(call.session, nullptr);
    auto& retries = call.session->retries;
    if (retries.attempts++ == 0) retries.deadline = Clock::now() + std::chrono::milliseconds(timeout);
    retries.error.reset();
    bson_error_t error{};
    if (!mongoc_client_session_start_transaction(call.session->get(), driver_options.get(), &error)) {
        return call.fail(error, nullptr);
    }
    return nb::True;
}

/// (%mongo-txn-commit! session) -> #t
PrimitiveResult primitive_txn_commit(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "transaction");
    if (const auto id = open_session(call, args[0]); !id) return std::unexpected(id.error());
    Usage usage;
    (void)usage.begin(call.session, nullptr);
    while (true) {
        Reply reply;
        bson_error_t error{};
        call.start();
        if (mongoc_client_session_commit_transaction(call.session->get(), reply.out(), &error)) {
            call.session->retries.attempts = 0;
            return nb::True;
        }
        const bool unknown = mongoc_error_has_label(&reply.doc, "UnknownTransactionCommitResult");
        constexpr std::uint32_t kMaxTimeExpired = 50;
        if (unknown && error.code != kMaxTimeExpired
            && Clock::now() < call.session->retries.deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;  // committing twice is safe
        }
        if (unknown) {
            MongoError failure = driver_error(error, &reply.doc, {});
            failure.message += "; it is not known whether the transaction was committed";
            return call.fail(std::move(failure));
        }
        return call.fail(error, &reply.doc);
    }
}

/// (%mongo-txn-retry! session) -> #t when the transaction should be run again,
/// after a short wait. Raises the error it failed with when the time is up.
PrimitiveResult primitive_txn_retry(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "transaction");
    if (const auto id = open_session(call, args[0]); !id) return std::unexpected(id.error());
    Usage usage;
    (void)usage.begin(call.session, nullptr);
    if (mongoc_client_session_in_transaction(call.session->get())) {
        mongoc_client_session_abort_transaction(call.session->get(), nullptr);
    }
    const auto& retries = call.session->retries;
    thread_local std::minstd_rand random{std::random_device{}()};
    const double longest = std::min(500.0, 5.0 * std::pow(1.5, std::min(retries.attempts, 20)));
    const std::chrono::milliseconds wait(
        static_cast<std::int64_t>(std::uniform_real_distribution(0.0, longest)(random)));
    if (Clock::now() + wait >= retries.deadline) {
        MongoError failure = retries.error.value_or(
            MongoError{category::kWriteConflict, "another write got there first", {}});
        failure.message += "; gave up after " + std::to_string(retries.attempts)
            + (retries.attempts == 1 ? " attempt" : " attempts");
        return call.fail(std::move(failure));
    }
    std::this_thread::sleep_for(wait);
    return nb::True;
}

/// (%mongo-cancel-token client) -> token id
PrimitiveResult primitive_cancel_token(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "cancel-token");
    const auto client_id = call.open_client(args[0]);
    if (!client_id) return std::unexpected(client_id.error());
    const auto id = Registry::instance().add_token(*client_id,
                                                   std::make_shared<CancelToken>(call.client));
    if (!id) return call.fail(category::kClosed, "the client was closed");
    ValueBuilder builder(runtime);
    return builder.integer(*id);
}

/// (%mongo-cancel! token) -> #t, or #f when an operation was still running
/// after 5 s
PrimitiveResult primitive_cancel(const RuntimeBinding& runtime, const PrimitiveArgs args) {
    Call call(runtime, "cancel");
    const auto id = call.integer(args[0], "cancel token");
    if (!id) return std::unexpected(id.error());
    const auto token = Registry::instance().find_token(*id);
    if (!token) {
        return call.fail(category::kClosed, "not a cancel token, or its client is closed");
    }
    return ValueBuilder::boolean(token->cancel(kCancelPatience));
}

} // namespace eta::mongodb_sidecar
