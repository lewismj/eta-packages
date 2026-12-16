#pragma once

/**
 * @file mongodb_error.h
 * @brief Error categories, and keeping passwords out of messages.
 *
 * Every failure is a runtime error tagged with its category, so a program can
 * write (catch 'mongo:duplicate-key ...). The message starts with
 * "mongo:<operation>: <category>: ".
 */

#include "eta/mongodb/mongodb_value_helpers.h"

#include <mongoc/mongoc.h>

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace eta::mongodb_sidecar {

namespace category {
inline constexpr const char* kConnection = "mongo:connection";
inline constexpr const char* kAuth = "mongo:auth";
inline constexpr const char* kDuplicateKey = "mongo:duplicate-key";
inline constexpr const char* kWriteConflict = "mongo:write-conflict";
inline constexpr const char* kTimeout = "mongo:timeout";
inline constexpr const char* kInvalidValue = "mongo:invalid-value";
inline constexpr const char* kAmbiguousOrder = "mongo:ambiguous-order";
inline constexpr const char* kClosed = "mongo:closed";
inline constexpr const char* kWrongActor = "mongo:wrong-actor";
inline constexpr const char* kPoolExhausted = "mongo:pool-exhausted";
inline constexpr const char* kCancelled = "mongo:cancelled";
inline constexpr const char* kServer = "mongo:server";
} // namespace category

struct MongoError {
    const char* category{category::kServer};
    std::string message;
    std::vector<eta::runtime::error::VMErrorField> fields;  ///< code, code-name, index.
};

/// A driver call that failed: what it took, and the limits it ran under.
struct CallTiming {
    std::chrono::milliseconds elapsed{0};
    std::chrono::milliseconds socket_timeout{0};
};

/**
 * @brief Describe a failed driver call.
 * @param reply The server's reply, if there is one; it holds the error labels,
 *              the code's name and the index of a failed write.
 */
[[nodiscard]] MongoError driver_error(const bson_error_t& error, const bson_t* reply,
                                      CallTiming timing);

/// The text Eta sees: "mongo:find: mongo:server: ...".
[[nodiscard]] std::string error_text(std::string_view operation, const MongoError& error);

/// The URI as messages may show it: no user, password or options, and only
/// "mongodb://***" when the hosts do not look like hosts.
[[nodiscard]] std::string display_uri(std::string_view uri);

/**
 * @brief Texts from a URI that no message may contain.
 * @param pieces Also every part of them that a parser could report on its own.
 *               For URIs that failed to parse: an unescaped '@' or ':' in a
 *               password makes the parser see pieces of it as hosts and ports.
 */
[[nodiscard]] std::vector<std::string> uri_secrets(std::string_view uri, bool pieces);

[[nodiscard]] bool contains_secret(std::string_view text, const std::vector<std::string>& secrets);

/// Send the driver's log to stderr. The level is ETA_MONGODB_LOG, or warning.
void install_log_handler();

/// Set the level by name. Returns false for an unknown name.
bool set_log_level(std::string_view name);

/// While it lives, log lines from this thread that contain a secret are
/// replaced: the URI parser can log what it does not understand.
class LogSecretsGuard {
public:
    explicit LogSecretsGuard(const std::vector<std::string>& secrets);
    ~LogSecretsGuard();
    LogSecretsGuard(const LogSecretsGuard&) = delete;
    LogSecretsGuard& operator=(const LogSecretsGuard&) = delete;
};

} // namespace eta::mongodb_sidecar
