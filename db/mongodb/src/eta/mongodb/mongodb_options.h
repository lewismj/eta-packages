#pragma once

/**
 * @file mongodb_options.h
 * @brief The options each operation takes, and their names in the driver.
 *
 * Eta programs write '((batch-size . 500) (sort . (("px" . -1)))). Names that
 * an operation does not know are errors, so a typo is not silently ignored.
 */

#include "eta/mongodb/mongodb_bson.h"

#include <cstdint>
#include <expected>
#include <span>

namespace eta::mongodb_sidecar {

enum class OptionKind : std::uint8_t {
    Bool,
    Count,      ///< An integer, 0 or more.
    Text,
    Any,        ///< Any value; the server checks it.
    Id,         ///< The id of a session or a cancel token.
    Ordered,    ///< A document whose keys must be in order, or a string.
};

/// Options the sidecar acts on itself. They are not sent to the server.
struct LocalOptions {
    bool many{false};
    bool replace{false};
    bool estimated{false};
    bool ordered{false};
    bool exact_types{false};
    std::int64_t session{0};  ///< 0 is none.
    std::int64_t cancel{0};
    [[nodiscard]] DecodeOptions decode() const { return {ordered, exact_types}; }
};

struct OptionSpec {
    const char* name;                         ///< As Eta programs write it.
    const char* driver_name;                  ///< Null for a local option.
    OptionKind kind;
    bool LocalOptions::* local{nullptr};
    std::int64_t LocalOptions::* id{nullptr};
};

[[nodiscard]] std::span<const OptionSpec> connect_options();
[[nodiscard]] std::span<const OptionSpec> find_options();
[[nodiscard]] std::span<const OptionSpec> insert_options();
[[nodiscard]] std::span<const OptionSpec> update_options();
[[nodiscard]] std::span<const OptionSpec> delete_options();
[[nodiscard]] std::span<const OptionSpec> count_options();
[[nodiscard]] std::span<const OptionSpec> estimated_count_options();
[[nodiscard]] std::span<const OptionSpec> command_options();
[[nodiscard]] std::span<const OptionSpec> aggregate_options();
[[nodiscard]] std::span<const OptionSpec> distinct_options();
[[nodiscard]] std::span<const OptionSpec> columns_options();
[[nodiscard]] std::span<const OptionSpec> index_options();
[[nodiscard]] std::span<const OptionSpec> bulk_options();
[[nodiscard]] std::span<const OptionSpec> bulk_update_options();
[[nodiscard]] std::span<const OptionSpec> bulk_delete_options();
[[nodiscard]] std::span<const OptionSpec> session_options();
[[nodiscard]] std::span<const OptionSpec> transaction_options();

struct ParsedOptions {
    BsonPtr driver;  ///< Never null.
    LocalOptions local;
};

/// `value` is '() or an alist with symbol or string keys.
[[nodiscard]] std::expected<ParsedOptions, EncodeError> parse_options(
    const detail::RuntimeBinding& runtime,
    detail::LispVal value,
    std::span<const OptionSpec> specs);

} // namespace eta::mongodb_sidecar
