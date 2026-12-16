#pragma once

/**
 * @file mongodb_registry.h
 * @brief The process's open clients, sessions, cursors and cancel tokens, by
 *        numeric id.
 *
 * Ids are plain numbers, so actors can send them to each other. One counter
 * serves all of them and never repeats, so a stale id, or a cursor's id used as
 * a client's, is simply not found.
 *
 * The registry and what is in it are never destroyed at process exit: the
 * driver's monitoring threads could not be joined while a library unloads.
 */

#include "eta/mongodb/mongodb_bson.h"
#include "eta/mongodb/mongodb_error.h"

#include <mongoc/mongoc.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eta::mongodb_sidecar {

class Client;

/// A driver client borrowed from a pool. Returned when the lease is destroyed.
class Lease {
public:
    Lease(std::shared_ptr<Client> owner, mongoc_client_t* client) noexcept
        : owner_(std::move(owner)), client_(client) {}
    Lease(Lease&& other) noexcept
        : owner_(std::move(other.owner_)), client_(std::exchange(other.client_, nullptr)) {}
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease& operator=(Lease&&) = delete;
    ~Lease();

    [[nodiscard]] mongoc_client_t* get() const noexcept { return client_; }

private:
    std::shared_ptr<Client> owner_;
    mongoc_client_t* client_;
};

struct ClientLimits {
    std::uint32_t max_in_use{100};
    std::chrono::milliseconds wait{30000};           ///< For a free client.
    std::chrono::milliseconds socket_timeout{300000};
};

enum class AcquireError { Closed, Exhausted };

/// One mongo:connect: a driver pool, and the count of its clients in use.
class Client : public std::enable_shared_from_this<Client> {
public:
    /// Takes ownership of `pool`. Sets its size one above `limits.max_in_use`:
    /// the spare is for cancelling an operation when every other is busy.
    Client(mongoc_client_pool_t* pool, ClientLimits limits);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    /// Wait for a free client. The driver's own pool would wait forever.
    [[nodiscard]] std::expected<Lease, AcquireError> acquire();

    /// No more leases. Those already given stay valid.
    void close();

    [[nodiscard]] const ClientLimits& limits() const noexcept { return limits_; }

    /// Run a command on every server that holds data, on the spare driver
    /// client. Errors are ignored: the caller sees whether it had an effect.
    void command_everywhere(const bson_t* command);

    void set_last_error(const std::string& message);
    [[nodiscard]] std::string last_error() const;

private:
    friend class Lease;
    void release(mongoc_client_t* client) noexcept;

    mongoc_client_pool_t* pool_;
    ClientLimits limits_;
    mutable std::mutex mutex_;
    std::condition_variable freed_;
    std::uint32_t in_use_{0};
    bool closed_{false};
    std::string last_error_;
    std::mutex spare_mutex_;  ///< Held while the spare driver client is in use.
};

/// A server session, with the driver client it belongs to: everything done in
/// the session has to use that client.
class Session {
public:
    /// Takes ownership of `session`, a session of the leased driver client.
    Session(std::shared_ptr<Client> client, Lease lease, mongoc_client_session_t* session,
            std::uint64_t owner)
        : client(std::move(client)), owner(owner), lease_(std::move(lease)), session_(session) {}
    /// Aborts a transaction that is still open.
    ~Session() { mongoc_client_session_destroy(session_); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] mongoc_client_t* driver_client() const noexcept { return lease_.get(); }
    [[nodiscard]] mongoc_client_session_t* get() const noexcept { return session_; }

    const std::shared_ptr<Client> client;
    const std::uint64_t owner;  ///< The serial of the runtime that opened it.

    /// Held while the driver client is in use. Only its owner uses a session,
    /// but closing the client from another actor closes the session's cursors.
    std::recursive_mutex mutex;

    /// The state of mongo:with-transaction's retries.
    struct Retries {
        std::chrono::steady_clock::time_point deadline{};
        int attempts{0};
        std::optional<MongoError> error;  ///< Why the last attempt has to be repeated.
    };
    Retries retries;

private:
    Lease lease_;
    mongoc_client_session_t* session_;
};

/// Stops the operations that were given it, from any actor.
class CancelToken {
public:
    explicit CancelToken(std::shared_ptr<Client> client) : client(std::move(client)) {}

    /// An operation starts in the session `lsid`, which must stay valid until
    /// leave(). Returns false when the token is already cancelled.
    [[nodiscard]] bool enter(const bson_t* lsid);

    /// The operation has returned. Waits for a kill that is on its way, so that
    /// it cannot hit the session's next user.
    void leave(const bson_t* lsid) noexcept;

    /// Refuse new operations, and make the server stop those that run.
    /// Returns false when one was still running after `patience`.
    bool cancel(std::chrono::milliseconds patience);

    [[nodiscard]] bool cancelled() const;

    const std::shared_ptr<Client> client;

private:
    mutable std::mutex mutex_;
    std::condition_variable idle_;
    bool cancelled_{false};
    std::vector<const bson_t*> running_;
};

/// Exclusive use of a session and a token for one driver call. Either may be
/// missing.
class Usage {
public:
    Usage() = default;
    Usage(Usage&&) = default;
    Usage& operator=(Usage&&) = delete;
    ~Usage() { if (token_) token_->leave(lsid_); }

    /// Returns false when the token is already cancelled.
    [[nodiscard]] bool begin(const std::shared_ptr<Session>& session,
                             const std::shared_ptr<CancelToken>& token);

private:
    std::unique_lock<std::recursive_mutex> lock_;
    std::shared_ptr<CancelToken> token_;  // moved from, so left once
    const bson_t* lsid_{nullptr};
};

/// What an operation runs on: a borrowed driver client, or a session's.
struct Connection {
    std::optional<Lease> lease;
    std::shared_ptr<Session> session;
    [[nodiscard]] mongoc_client_t* get() const noexcept {
        return session ? session->driver_client() : lease->get();
    }
};

/// An open cursor. It keeps its driver client, because the server that holds
/// the cursor must get every request for more.
class Cursor {
public:
    Cursor(std::shared_ptr<Client> client, Connection connection, mongoc_cursor_t* cursor,
           std::uint64_t owner, std::uint32_t batch_size, DecodeOptions decode,
           std::shared_ptr<CancelToken> token = nullptr)
        : client(std::move(client)), owner(owner), batch_size(batch_size), decode(decode),
          token(std::move(token)),
          open_(std::make_unique<Open>(std::move(connection), cursor)) {}

    /// Null once everything has been read.
    [[nodiscard]] mongoc_cursor_t* get() const noexcept { return open_ ? open_->cursor : nullptr; }

    /// The session it reads in. Null outside one, and once everything is read.
    [[nodiscard]] std::shared_ptr<Session> session() const {
        return open_ ? open_->connection.session : nullptr;
    }

    /// Everything has been read: give the driver client back now.
    void finish() { open_.reset(); }

    const std::shared_ptr<Client> client;
    const std::uint64_t owner;  ///< The serial of the runtime that opened it.
    const std::uint32_t batch_size;
    const DecodeOptions decode;
    const std::shared_ptr<CancelToken> token;  ///< Null when it was given none.

private:
    struct Open {
        Open(Connection on, mongoc_cursor_t* c) : connection(std::move(on)), cursor(c) {}
        ~Open() {  // before the connection ends
            std::unique_lock<std::recursive_mutex> lock;
            if (connection.session) lock = std::unique_lock(connection.session->mutex);
            mongoc_cursor_destroy(cursor);
        }
        Open(const Open&) = delete;
        Open& operator=(const Open&) = delete;
        Connection connection;
        mongoc_cursor_t* cursor;
    };
    std::unique_ptr<Open> open_;
};

/// Why a cursor or a session cannot be used.
enum class CursorError { Closed, WrongActor };

class Registry {
public:
    /// The process's registry.
    static Registry& instance();

    [[nodiscard]] std::int64_t add_client(std::shared_ptr<Client> client);
    /// Null when the id is not an open client's.
    [[nodiscard]] std::shared_ptr<Client> find_client(std::int64_t id) const;
    /// Close a client, and all that was opened on it. Calls that are running finish first.
    /// Returns false when the id is not an open client's.
    bool close_client(std::int64_t id);

    /// Returns nothing when the client was closed in the meantime.
    [[nodiscard]] std::expected<std::int64_t, CursorError> add_cursor(
        std::int64_t client_id, std::shared_ptr<Cursor> cursor);
    [[nodiscard]] std::expected<std::shared_ptr<Cursor>, CursorError> find_cursor(
        std::int64_t id, std::uint64_t runtime) const;
    void remove_cursor(std::int64_t id);

    [[nodiscard]] std::expected<std::int64_t, CursorError> add_session(
        std::int64_t client_id, std::shared_ptr<Session> session);
    [[nodiscard]] std::expected<std::shared_ptr<Session>, CursorError> find_session(
        std::int64_t id, std::uint64_t runtime) const;
    /// Also closes the cursors that were opened in the session.
    void remove_session(std::int64_t id);

    [[nodiscard]] std::expected<std::int64_t, CursorError> add_token(
        std::int64_t client_id, std::shared_ptr<CancelToken> token);
    /// Null when the id is not a token of an open client.
    [[nodiscard]] std::shared_ptr<CancelToken> find_token(std::int64_t id) const;

private:
    template <typename T>
    struct Entry {
        std::int64_t client_id;
        std::shared_ptr<T> item;
    };
    template <typename T>
    using Table = std::unordered_map<std::int64_t, Entry<T>>;

    template <typename T>
    std::expected<std::int64_t, CursorError> add(Table<T>& table, std::int64_t client_id,
                                                 std::shared_ptr<T> item);
    template <typename T>
    std::expected<std::shared_ptr<T>, CursorError> find(const Table<T>& table, std::int64_t id,
                                                        std::uint64_t runtime) const;

    mutable std::mutex mutex_;  ///< Held to look ids up, never across a driver call.
    std::int64_t next_id_{1};
    std::unordered_map<std::int64_t, std::shared_ptr<Client>> clients_;
    Table<Cursor> cursors_;
    Table<Session> sessions_;
    Table<CancelToken> tokens_;
};

} // namespace eta::mongodb_sidecar
