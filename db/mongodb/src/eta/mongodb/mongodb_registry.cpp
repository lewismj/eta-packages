#include "eta/mongodb/mongodb_registry.h"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

namespace eta::mongodb_sidecar {

Lease::~Lease() {
    if (client_ != nullptr) owner_->release(client_);
}

Client::Client(mongoc_client_pool_t* pool, const ClientLimits limits)
    : pool_(pool), limits_(limits) {
    mongoc_client_pool_max_size(pool_, limits_.max_in_use + 1);
}

Client::~Client() { mongoc_client_pool_destroy(pool_); }

std::expected<Lease, AcquireError> Client::acquire() {
    {
        std::unique_lock lock(mutex_);
        const bool ready = freed_.wait_for(
            lock, limits_.wait, [this] { return closed_ || in_use_ < limits_.max_in_use; });
        if (closed_) return std::unexpected(AcquireError::Closed);
        if (!ready) return std::unexpected(AcquireError::Exhausted);
        ++in_use_;
    }
    // Does not wait: the driver's pool is larger than in_use_ can get.
    return Lease(shared_from_this(), mongoc_client_pool_pop(pool_));
}

void Client::release(mongoc_client_t* client) noexcept {
    mongoc_client_pool_push(pool_, client);
    {
        const std::lock_guard lock(mutex_);
        --in_use_;
    }
    freed_.notify_one();
}

void Client::close() {
    {
        const std::lock_guard lock(mutex_);
        closed_ = true;
    }
    freed_.notify_all();
}

void Client::command_everywhere(const bson_t* command) {
    const std::lock_guard lock(spare_mutex_);
    // Does not wait: the pool has one more than max_in_use.
    mongoc_client_t* const client = mongoc_client_pool_pop(pool_);
    std::size_t count = 0;
    mongoc_server_description_t** const servers = mongoc_client_get_server_descriptions(client, &count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::string_view type = mongoc_server_description_type(servers[i]);
        if (type != "RSPrimary" && type != "RSSecondary" && type != "Mongos"
            && type != "Standalone" && type != "LoadBalancer") {
            continue;
        }
        bson_t reply;
        bson_error_t error;
        mongoc_client_command_simple_with_server_id(
            client, "admin", command, nullptr, mongoc_server_description_id(servers[i]), &reply,
            &error);
        bson_destroy(&reply);
    }
    mongoc_server_descriptions_destroy_all(servers, count);
    mongoc_client_pool_push(pool_, client);
}

void Client::set_last_error(const std::string& message) {
    const std::lock_guard lock(mutex_);
    last_error_ = message;
}

std::string Client::last_error() const {
    const std::lock_guard lock(mutex_);
    return last_error_;
}

bool CancelToken::enter(const bson_t* lsid) {
    const std::lock_guard lock(mutex_);
    if (cancelled_) return false;
    running_.push_back(lsid);
    return true;
}

void CancelToken::leave(const bson_t* lsid) noexcept {
    const std::lock_guard lock(mutex_);
    running_.erase(std::ranges::find(running_, lsid));
    if (running_.empty()) idle_.notify_all();
}

bool CancelToken::cancelled() const {
    const std::lock_guard lock(mutex_);
    return cancelled_;
}

bool CancelToken::cancel(const std::chrono::milliseconds patience) {
    const auto deadline = std::chrono::steady_clock::now() + patience;
    std::unique_lock lock(mutex_);
    cancelled_ = true;
    while (!running_.empty()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        // Again each time round: a kill can reach the server before the
        // operation it is meant for.
        const BsonPtr command(bson_new());
        bson_t sessions;
        bson_append_array_unsafe_begin(command.get(), "killSessions", -1, &sessions);
        for (std::size_t i = 0; i < running_.size(); ++i) {
            bson_append_document(&sessions, std::to_string(i).c_str(), -1, running_[i]);
        }
        bson_append_array_end(command.get(), &sessions);
        client->command_everywhere(command.get());
        idle_.wait_for(lock, std::chrono::milliseconds(50), [this] { return running_.empty(); });
    }
    return true;
}

bool Usage::begin(const std::shared_ptr<Session>& session,
                  const std::shared_ptr<CancelToken>& token) {
    if (session) lock_ = std::unique_lock(session->mutex);
    if (!token) return true;
    const bson_t* lsid = mongoc_client_session_get_lsid(session->get());
    if (!token->enter(lsid)) return false;
    lsid_ = lsid;
    token_ = token;
    return true;
}

Registry& Registry::instance() {
    static Registry* const registry = new Registry;  // never destroyed: see the header
    return *registry;
}

std::int64_t Registry::add_client(std::shared_ptr<Client> client) {
    const std::lock_guard lock(mutex_);
    const std::int64_t id = next_id_++;
    clients_.emplace(id, std::move(client));
    return id;
}

std::shared_ptr<Client> Registry::find_client(const std::int64_t id) const {
    const std::lock_guard lock(mutex_);
    const auto found = clients_.find(id);
    return found != clients_.end() ? found->second : nullptr;
}

bool Registry::close_client(const std::int64_t id) {
    // Destroyed after the lock is released: closing a cursor or a pool talks to
    // the server.
    std::shared_ptr<Client> client;
    std::vector<std::shared_ptr<void>> opened;
    {
        const std::lock_guard lock(mutex_);
        const auto found = clients_.find(id);
        if (found == clients_.end()) return false;
        client = std::move(found->second);
        clients_.erase(found);
        const auto take = [&](auto& table) {
            std::erase_if(table, [&](auto& entry) {
                if (entry.second.client_id != id) return false;
                opened.push_back(std::move(entry.second.item));
                return true;
            });
        };
        take(cursors_);
        take(sessions_);
        take(tokens_);
    }
    client->close();
    return true;
}

template <typename T>
std::expected<std::int64_t, CursorError> Registry::add(Table<T>& table,
                                                       const std::int64_t client_id,
                                                       std::shared_ptr<T> item) {
    const std::lock_guard lock(mutex_);
    if (!clients_.contains(client_id)) return std::unexpected(CursorError::Closed);
    const std::int64_t id = next_id_++;
    table.emplace(id, Entry<T>{client_id, std::move(item)});
    return id;
}

template <typename T>
std::expected<std::shared_ptr<T>, CursorError> Registry::find(const Table<T>& table,
                                                              const std::int64_t id,
                                                              const std::uint64_t runtime) const {
    const std::lock_guard lock(mutex_);
    const auto found = table.find(id);
    if (found == table.end()) return std::unexpected(CursorError::Closed);
    if (found->second.item->owner != runtime) return std::unexpected(CursorError::WrongActor);
    return found->second.item;
}

std::expected<std::int64_t, CursorError> Registry::add_cursor(const std::int64_t client_id,
                                                              std::shared_ptr<Cursor> cursor) {
    return add(cursors_, client_id, std::move(cursor));
}

std::expected<std::shared_ptr<Cursor>, CursorError> Registry::find_cursor(
    const std::int64_t id, const std::uint64_t runtime) const {
    return find(cursors_, id, runtime);
}

void Registry::remove_cursor(const std::int64_t id) {
    std::shared_ptr<Cursor> cursor;  // destroyed after the lock is released
    const std::lock_guard lock(mutex_);
    const auto found = cursors_.find(id);
    if (found == cursors_.end()) return;
    cursor = std::move(found->second.item);
    cursors_.erase(found);
}

std::expected<std::int64_t, CursorError> Registry::add_session(const std::int64_t client_id,
                                                               std::shared_ptr<Session> session) {
    return add(sessions_, client_id, std::move(session));
}

std::expected<std::shared_ptr<Session>, CursorError> Registry::find_session(
    const std::int64_t id, const std::uint64_t runtime) const {
    return find(sessions_, id, runtime);
}

void Registry::remove_session(const std::int64_t id) {
    std::shared_ptr<Session> session;  // these are destroyed after the lock is released
    std::vector<std::shared_ptr<Cursor>> cursors;
    const std::lock_guard lock(mutex_);
    const auto found = sessions_.find(id);
    if (found == sessions_.end()) return;
    session = std::move(found->second.item);
    sessions_.erase(found);
    std::erase_if(cursors_, [&](auto& entry) {
        if (entry.second.item->session() != session) return false;
        cursors.push_back(std::move(entry.second.item));
        return true;
    });
}

std::expected<std::int64_t, CursorError> Registry::add_token(const std::int64_t client_id,
                                                             std::shared_ptr<CancelToken> token) {
    return add(tokens_, client_id, std::move(token));
}

std::shared_ptr<CancelToken> Registry::find_token(const std::int64_t id) const {
    const std::lock_guard lock(mutex_);
    const auto found = tokens_.find(id);
    return found != tokens_.end() ? found->second.item : nullptr;
}

} // namespace eta::mongodb_sidecar
