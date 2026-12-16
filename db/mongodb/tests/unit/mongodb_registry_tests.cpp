// Clients, cursors, errors and redaction (U5 and U6 in the plan). Needs no
// server: nothing here waits for one.

#include "mongodb_tests.h"

#include "eta/mongodb/mongodb_error.h"
#include "eta/mongodb/mongodb_registry.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace eta::mongodb_sidecar;
using namespace std::chrono_literals;
using mongodb_tests::expect;

std::shared_ptr<Client> make_client(const std::uint32_t max_in_use,
                                    const std::chrono::milliseconds wait) {
    mongoc_uri_t* uri = mongoc_uri_new("mongodb://127.0.0.1:1/?serverSelectionTimeoutMS=1");
    mongoc_client_pool_t* pool = mongoc_client_pool_new(uri);
    mongoc_uri_destroy(uri);
    return std::make_shared<Client>(pool, ClientLimits{max_in_use, wait, 1000ms});
}

void test_pool_limits() {
    const auto client = make_client(2, 50ms);
    {
        std::optional<Lease> first(*client->acquire());
        const auto second = client->acquire();
        const auto start = std::chrono::steady_clock::now();
        const auto third = client->acquire();
        const auto waited = std::chrono::steady_clock::now() - start;
        expect(second && !third && third.error() == AcquireError::Exhausted && waited >= 45ms
                   && waited < 5s,
               "a third client should be refused after the wait");
        std::thread releaser([&] {
            std::this_thread::sleep_for(10ms);
            first.reset();
        });
        expect(client->acquire().has_value(), "a client that is given back should be usable again");
        releaser.join();
    }

    const auto waiting = make_client(1, 60000ms);
    const auto held = waiting->acquire();
    std::thread closer([&] {
        std::this_thread::sleep_for(20ms);
        waiting->close();
    });
    const auto refused = waiting->acquire();
    closer.join();
    expect(!refused && refused.error() == AcquireError::Closed,
           "closing should wake a call that waits for a client");
}

void test_registry() {
    Registry registry;
    auto client = make_client(5, 50ms);
    const std::weak_ptr<Client> watch = client;
    const auto id = registry.add_client(std::move(client));
    const auto other = registry.add_client(make_client(1, 50ms));
    expect(id != other && registry.find_client(id) != nullptr, "clients should have their own ids");

    const auto open_cursor = [&](const std::uint64_t owner) {
        const auto c = registry.find_client(id);
        auto lease = c->acquire();
        mongoc_collection_t* collection = mongoc_client_get_collection(lease->get(), "d", "c");
        const BsonPtr filter(bson_new());
        mongoc_cursor_t* cursor =
            mongoc_collection_find_with_opts(collection, filter.get(), nullptr, nullptr);
        mongoc_collection_destroy(collection);
        return *registry.add_cursor(
            id, std::make_shared<Cursor>(c, Connection{std::move(*lease), nullptr}, cursor, owner, 1, DecodeOptions{}));
    };
    const auto mine = open_cursor(7);
    expect(registry.find_client(mine) == nullptr, "a cursor's id should not be a client's");
    expect(registry.find_cursor(mine, 7).has_value(), "the owner should find its cursor");
    expect(registry.find_cursor(mine, 8).error() == CursorError::WrongActor,
           "another runtime should be refused");
    registry.remove_cursor(mine);
    expect(registry.find_cursor(mine, 7).error() == CursorError::Closed,
           "a removed cursor should be closed");

    const auto second = open_cursor(7);
    expect(second > mine, "ids should not be used again");
    {
        // A call in another thread holds the client while it is closed.
        auto running = registry.find_client(id);
        auto lease = running->acquire();
        std::atomic<bool> closed{false};
        std::thread closer([&] { closed = registry.close_client(id); });
        closer.join();
        expect(closed && registry.find_client(id) == nullptr, "a closed client should be gone");
        expect(registry.find_cursor(second, 7).error() == CursorError::Closed,
               "closing a client should close its cursors");
        expect(!watch.expired() && lease->get() != nullptr && running->acquire().error() == AcquireError::Closed,
               "a running call should keep the pool, and get no more clients");
    }
    expect(watch.expired(), "the last call to finish should free the pool");
    expect(!registry.close_client(id), "closing twice should report that nothing was open");
    expect(registry.find_client(other) != nullptr, "other clients should stay open");
}

void test_cancel_tokens() {
    // No server is known, so the kills go nowhere and only the waiting counts.
    const auto client = make_client(1, 50ms);
    const auto held = client->acquire();  // the spare driver client is enough
    const BsonPtr lsid(bson_new());
    CancelToken token(client);
    expect(token.enter(lsid.get()) && !token.cancelled(), "a new token should let operations run");
    const auto start = std::chrono::steady_clock::now();
    expect(!token.cancel(120ms) && std::chrono::steady_clock::now() - start >= 120ms,
           "cancelling should report an operation that does not stop");
    expect(token.cancelled() && !token.enter(lsid.get()), "a cancelled token should stay cancelled");
    std::thread operation([&] {
        std::this_thread::sleep_for(20ms);
        token.leave(lsid.get());
    });
    expect(token.cancel(10000ms), "cancelling should end when the operation does");
    operation.join();
    expect(token.cancel(0ms), "cancelling again should find nothing running");

    Registry registry;
    const auto id = registry.add_client(client);
    const auto known = registry.add_token(id, std::make_shared<CancelToken>(client));
    expect(known && registry.find_token(*known) != nullptr && registry.find_token(id) == nullptr,
           "a token should be found by its own id");
    registry.close_client(id);
    expect(registry.find_token(*known) == nullptr, "closing a client should free its tokens");
    expect(registry.add_token(id, std::make_shared<CancelToken>(client)).error() == CursorError::Closed,
           "a closed client should give no tokens");
}

void test_errors() {
    const auto classify = [](const std::uint32_t domain, const std::uint32_t code,
                             const char* reply_json, const CallTiming timing = {}) {
        bson_error_t error{};
        bson_set_error(&error, domain, code, "%s", "text");
        const BsonPtr reply(reply_json == nullptr ? nullptr : bson_new_from_json(
            reinterpret_cast<const std::uint8_t*>(reply_json), -1, nullptr));
        return driver_error(error, reply.get(), timing);
    };
    const auto is = [](const MongoError& error, const char* category) {
        expect(std::string(error.category) == category,
               "expected " + std::string(category) + ", got " + error.category);
    };
    const auto duplicate = classify(MONGOC_ERROR_SERVER, 11000,
                                    R"({"writeErrors": [{"index": 3, "code": 11000}]})");
    is(duplicate, category::kDuplicateKey);
    expect(duplicate.message == "text (code 11000, index 3)" && duplicate.fields.size() == 2,
           "a write error should name the failing document: " + duplicate.message);
    const auto server = classify(MONGOC_ERROR_SERVER, 9, R"({"codeName": "FailedToParse"})");
    is(server, category::kServer);
    expect(error_text("find", server) == "mongo:find: mongo:server: text (code 9 FailedToParse)",
           "a server error should keep its code and name: " + error_text("find", server));
    is(classify(MONGOC_ERROR_SERVER, 50, nullptr), category::kTimeout);
    is(classify(MONGOC_ERROR_SERVER, 18, nullptr), category::kAuth);
    is(classify(MONGOC_ERROR_SERVER, 112, nullptr), category::kWriteConflict);
    is(classify(MONGOC_ERROR_SERVER, 251, R"({"errorLabels": ["TransientTransactionError"]})"),
       category::kWriteConflict);
    is(classify(MONGOC_ERROR_STREAM, MONGOC_ERROR_STREAM_SOCKET,
                R"({"errorLabels": ["TransientTransactionError"]})"),
       category::kWriteConflict);
    is(classify(MONGOC_ERROR_CLIENT, MONGOC_ERROR_CLIENT_AUTHENTICATE, nullptr), category::kAuth);
    is(classify(MONGOC_ERROR_SERVER_SELECTION, MONGOC_ERROR_SERVER_SELECTION_FAILURE, nullptr),
       category::kConnection);
    is(classify(MONGOC_ERROR_STREAM, MONGOC_ERROR_STREAM_SOCKET, nullptr, {1000ms, 1000ms}),
       category::kTimeout);
    is(classify(MONGOC_ERROR_STREAM, MONGOC_ERROR_STREAM_SOCKET, nullptr, {10ms, 1000ms}),
       category::kConnection);
    is(classify(MONGOC_ERROR_COMMAND, MONGOC_ERROR_COMMAND_INVALID_ARG, nullptr),
       category::kInvalidValue);
}

void test_display_uri() {
    const auto shows = [](const char* uri, const char* expected) {
        expect(display_uri(uri) == expected,
               std::string(uri) + " should show as " + expected + ", got " + display_uri(uri));
    };
    shows("mongodb://localhost", "mongodb://localhost");
    shows("mongodb://[::1]:27017,b.example:1/db?x=y", "mongodb://[::1]:27017,b.example:1");
    shows("mongodb://u:p@h1:1,h2/db?tls=true", "mongodb://***@h1:1,h2");
    shows("mongodb+srv://u:p@cluster.example", "mongodb+srv://***@cluster.example");
    shows("mongodb://u:p@ss/w?rd@host", "mongodb://***@host");
    shows("mongodb://user:hunter2", "mongodb://***");
    shows("user:hunter2@host", "***");
    const auto secrets = uri_secrets("mongodb://u:p%40ss@h/?tlsCertificateKeyFilePassword=abc", false);
    expect(contains_secret("xp@ssx", secrets) && contains_secret("p%40ss", secrets)
               && contains_secret("abc", secrets) && !contains_secret("u h tls", secrets),
           "a password should be known in both its forms");
}

} // namespace

void mongodb_tests::registry_tests(const std::string&) {
    test_pool_limits();
    test_registry();
    test_cancel_tokens();
    test_errors();
    test_display_uri();
}
