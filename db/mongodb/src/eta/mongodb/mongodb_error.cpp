#include "eta/mongodb/mongodb_error.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace eta::mongodb_sidecar {

namespace {

[[nodiscard]] bool is_server_domain(const bson_error_t& error) {
    return error.domain == MONGOC_ERROR_SERVER || error.domain == MONGOC_ERROR_WRITE_CONCERN;
}

[[nodiscard]] const char* categorize(const bson_error_t& error, const bson_t* reply,
                                     const CallTiming timing) {
    // Also given to a lost connection in a transaction: trying again is right.
    if (reply != nullptr && mongoc_error_has_label(reply, "TransientTransactionError")) {
        return category::kWriteConflict;
    }
    if (is_server_domain(error)) {
        switch (error.code) {
            case 11000: case 11001: return category::kDuplicateKey;
            case 112: return category::kWriteConflict;
            case 50: case 262: return category::kTimeout;     // MaxTimeMSExpired, ExceededTimeLimit
            case 13: case 18: return category::kAuth;         // Unauthorized, AuthenticationFailed
            default: return category::kServer;
        }
    }
    switch (error.domain) {
        case MONGOC_ERROR_CLIENT:
            return error.code == MONGOC_ERROR_CLIENT_AUTHENTICATE ? category::kAuth
                                                                 : category::kConnection;
        case MONGOC_ERROR_SCRAM:
        case MONGOC_ERROR_SASL: return category::kAuth;
        case MONGOC_ERROR_STREAM:
            // The driver reports a socket timeout and a dropped connection the
            // same way, so tell them apart by how long the call took.
            if (error.code == MONGOC_ERROR_STREAM_SOCKET && timing.socket_timeout.count() > 0
                && timing.elapsed * 100 >= timing.socket_timeout * 95) {
                return category::kTimeout;
            }
            return category::kConnection;
        case MONGOC_ERROR_SERVER_SELECTION: return category::kConnection;
        case MONGOC_ERROR_TRANSACTION:
        case MONGOC_ERROR_BSON:
        case MONGOC_ERROR_NAMESPACE: return category::kInvalidValue;
        case MONGOC_ERROR_COMMAND:
            return error.code == MONGOC_ERROR_COMMAND_INVALID_ARG ? category::kInvalidValue
                                                                  : category::kServer;
        default: return category::kServer;
    }
}

[[nodiscard]] std::string percent_decode(const std::string_view text) {
    const auto hex = [](const char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
            out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

struct UriParts {
    std::string_view scheme;    ///< "mongodb://", or empty when there is none.
    std::string_view userinfo;  ///< Before the last '@', or empty.
    std::string_view hosts;
    std::string_view query;     ///< After '?'.
};

/// Splits for safety, not by the grammar: everything before the last '@' is
/// taken as credentials, whatever it contains.
[[nodiscard]] UriParts split_uri(std::string_view uri) {
    UriParts parts;
    if (const auto at = uri.find("://"); at != std::string_view::npos) {
        parts.scheme = uri.substr(0, at + 3);
        uri.remove_prefix(at + 3);
    }
    if (const auto at = uri.rfind('@'); at != std::string_view::npos) {
        parts.userinfo = uri.substr(0, at);
        uri.remove_prefix(at + 1);
    }
    if (const auto at = uri.find('?'); at != std::string_view::npos) {
        parts.query = uri.substr(at + 1);
        uri = uri.substr(0, at);
    }
    parts.hosts = uri.substr(0, uri.find('/'));
    return parts;
}

[[nodiscard]] bool all_digits(const std::string_view text) {
    return !text.empty()
        && std::ranges::all_of(text, [](const char c) { return c >= '0' && c <= '9'; });
}

/// host, host:27017 or [::1]:27017.
[[nodiscard]] bool looks_like_host(std::string_view host) {
    if (host.starts_with('[')) {
        const auto close = host.find(']');
        if (close == std::string_view::npos
            || host.substr(1, close - 1).find_first_not_of("0123456789abcdefABCDEF:.")
                != std::string_view::npos) {
            return false;
        }
        host.remove_prefix(close + 1);
        return host.empty() || (host.starts_with(':') && all_digits(host.substr(1)));
    }
    const auto colon = host.find(':');
    if (colon != std::string_view::npos && !all_digits(host.substr(colon + 1))) return false;
    const auto name = host.substr(0, colon);
    return !name.empty() && std::ranges::all_of(name, [](const char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || c == '.' || c == '-' || c == '_';
    });
}

template <typename Visit>
void split_each(std::string_view text, const std::string_view separators, Visit&& visit) {
    while (true) {
        const auto at = text.find_first_of(separators);
        visit(text.substr(0, at));
        if (at == std::string_view::npos) return;
        text.remove_prefix(at + 1);
    }
}

constexpr std::pair<std::string_view, mongoc_log_level_t> kLogLevels[] = {
    {"error", MONGOC_LOG_LEVEL_ERROR},     {"critical", MONGOC_LOG_LEVEL_CRITICAL},
    {"warning", MONGOC_LOG_LEVEL_WARNING}, {"message", MONGOC_LOG_LEVEL_MESSAGE},
    {"info", MONGOC_LOG_LEVEL_INFO},       {"debug", MONGOC_LOG_LEVEL_DEBUG},
    {"trace", MONGOC_LOG_LEVEL_TRACE},
};

std::atomic<int> g_log_level{MONGOC_LOG_LEVEL_WARNING};
thread_local const std::vector<std::string>* t_log_secrets = nullptr;

void log_line(const mongoc_log_level_t level, const char* domain, const char* message, void*) {
    if (static_cast<int>(level) > g_log_level.load(std::memory_order_relaxed)) return;
    const bool secret = t_log_secrets != nullptr && contains_secret(message, *t_log_secrets);
    std::fprintf(stderr, "[eta-mongodb] [%s] %s: %s\n", mongoc_log_level_str(level), domain,
                 secret ? "(a message about the URI, left out because it could contain a password)"
                        : message);
}

} // namespace

MongoError driver_error(const bson_error_t& error, const bson_t* reply, const CallTiming timing) {
    MongoError out;
    out.category = categorize(error, reply, timing);
    out.message = error.message[0] != '\0' ? error.message : "the driver gave no reason";
    const bool from_server = is_server_domain(error);
    if (from_server) out.fields.push_back({"code", static_cast<std::int64_t>(error.code)});

    std::string details = from_server ? "code " + std::to_string(error.code) : "";
    bson_iter_t iter;
    if (from_server && reply != nullptr && bson_iter_init_find(&iter, reply, "codeName")
        && BSON_ITER_HOLDS_UTF8(&iter)) {
        const std::string name = bson_iter_utf8(&iter, nullptr);
        details += " " + name;
        out.fields.push_back({"code-name", name});
    }
    bson_iter_t index;
    if (reply != nullptr && bson_iter_init(&iter, reply)
        && bson_iter_find_descendant(&iter, "writeErrors.0.index", &index)
        && BSON_ITER_HOLDS_INT(&index)) {
        const std::int64_t at = bson_iter_as_int64(&index);
        details += (details.empty() ? "" : ", ") + ("index " + std::to_string(at));
        out.fields.push_back({"index", at});
    }
    if (!details.empty()) out.message += " (" + details + ")";
    return out;
}

std::string error_text(const std::string_view operation, const MongoError& error) {
    return "mongo:" + std::string(operation) + ": " + error.category + ": " + error.message;
}

std::string display_uri(const std::string_view uri) {
    const UriParts parts = split_uri(uri);
    bool hosts_ok = parts.scheme == "mongodb://" || parts.scheme == "mongodb+srv://";
    if (!hosts_ok) return "***";
    split_each(parts.hosts, ",", [&](const std::string_view host) {
        hosts_ok = hosts_ok && looks_like_host(host);
    });
    return std::string(parts.scheme) + (parts.userinfo.empty() || !hosts_ok ? "" : "***@")
        + (hosts_ok ? std::string(parts.hosts) : "***");
}

std::vector<std::string> uri_secrets(const std::string_view uri, const bool pieces) {
    std::vector<std::string> secrets;
    const auto add = [&](const std::string_view text) {
        if (text.empty()) return;
        const std::string decoded = percent_decode(text);
        secrets.emplace_back(text);
        secrets.push_back(decoded);
        if (!pieces) return;
        for (const std::string_view whole : {text, std::string_view(decoded)}) {
            split_each(whole, ":@/?&=%,;#[] ", [&](const std::string_view piece) {
                if (!piece.empty()) secrets.emplace_back(piece);
            });
        }
    };

    const UriParts parts = split_uri(uri);
    if (const auto colon = parts.userinfo.find(':'); colon != std::string_view::npos) {
        add(parts.userinfo.substr(colon + 1));
    }
    // user:password with the @host forgotten looks like a host with an odd port.
    split_each(parts.hosts, ",", [&](const std::string_view host) {
        const auto colon = host.find(':');
        if (colon != std::string_view::npos && !looks_like_host(host)) add(host.substr(colon + 1));
    });
    split_each(parts.query, "&;", [&](const std::string_view option) {
        const auto equals = option.find('=');
        if (equals == std::string_view::npos) return;
        std::string name(option.substr(0, equals));
        std::ranges::transform(name, name.begin(), [](const char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        if (name.find("password") != std::string::npos || name == "authmechanismproperties") {
            add(option.substr(equals + 1));
        }
    });
    return secrets;
}

bool contains_secret(const std::string_view text, const std::vector<std::string>& secrets) {
    return std::ranges::any_of(secrets, [&](const std::string& secret) {
        return !secret.empty() && text.find(secret) != std::string_view::npos;
    });
}

void install_log_handler() {
    if (const char* level = std::getenv("ETA_MONGODB_LOG"); level != nullptr && level[0] != '\0') {
        if (!set_log_level(level)) {
            std::fprintf(stderr, "[eta-mongodb] [WARNING] ETA_MONGODB_LOG: unknown level '%s'\n", level);
        }
    }
    mongoc_log_set_handler(&log_line, nullptr);
}

bool set_log_level(const std::string_view name) {
    for (const auto& [level_name, level] : kLogLevels) {
        if (level_name != name) continue;
        g_log_level.store(static_cast<int>(level), std::memory_order_relaxed);
        return true;
    }
    return false;
}

LogSecretsGuard::LogSecretsGuard(const std::vector<std::string>& secrets) {
    t_log_secrets = &secrets;
}

LogSecretsGuard::~LogSecretsGuard() { t_log_secrets = nullptr; }

} // namespace eta::mongodb_sidecar
