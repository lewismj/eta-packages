#pragma once

/**
 * @file mongodb_bson.h
 * @brief Converts Eta values to BSON and back.
 *
 * BSON types Eta has no type for are tagged vectors such as
 * #(mongo:oid <bytes>). The full mapping is in
 * docs/plan/mongodb_sidecar_plan.md, section 6.3.
 */

#include "eta/mongodb/mongodb_value_builder.h"
#include "eta/mongodb/mongodb_value_helpers.h"

#include <mongoc/mongoc.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace eta::mongodb_sidecar {

struct BsonDeleter {
    void operator()(bson_t* doc) const noexcept { bson_destroy(doc); }
};
using BsonPtr = std::unique_ptr<bson_t, BsonDeleter>;

/// Levels of nesting a document may have: the server's own limit.
inline constexpr int kMaxDepth = 100;

/// Why a value could not be stored, and where in the argument it is.
struct EncodeError {
    std::string message;          ///< "filter.qty[2]: cannot store a procedure"
    bool ambiguous_order{false};  ///< A hash map where the order of keys matters.
};

struct EncodeOptions {
    bool nil_is_empty{false};   ///< '() is an empty document, not an error.
    bool allow_array{false};    ///< A vector is allowed: an update pipeline.
    bool order_matters{false};  ///< Refuse a hash map with more than one key.
    bool pipeline{false};       ///< A vector of aggregation stages, and nothing else.
};

/**
 * @brief Convert a hash map or alist to a BSON document.
 * @param name What the argument is called in errors, such as "filter".
 *
 * A hash map's keys are written in sorted order, so equal maps always give
 * equal documents. An alist keeps its own order. Under "$sort", and "sortBy" in
 * a pipeline, a hash map with more than one key is refused at any depth.
 */
[[nodiscard]] std::expected<BsonPtr, EncodeError> encode_document(
    const detail::RuntimeBinding& runtime,
    detail::LispVal value,
    std::string_view name,
    EncodeOptions options = {});

/// Append one value to `out` under `key`. Errors name it as `name`.
[[nodiscard]] std::expected<void, EncodeError> encode_field(
    const detail::RuntimeBinding& runtime,
    bson_t* out,
    std::string_view key,
    detail::LispVal value,
    std::string_view name,
    bool order_matters = false);

struct DecodeOptions {
    bool ordered{false};      ///< Documents become alists, in stored order.
    bool exact_types{false};  ///< An int64 that fits int32 is #(mongo:int64 n).
};

/// The results are rooted in `builder`.
[[nodiscard]] ValueBuilder::Result decode_document(
    ValueBuilder& builder, const bson_t* doc, DecodeOptions options = {});
[[nodiscard]] ValueBuilder::Result decode_value(
    ValueBuilder& builder, bson_iter_t* iter, DecodeOptions options = {});

/// A Decimal128 as the 16 bytes BSON stores, and back.
void decimal_to_bytes(const bson_decimal128_t& value, std::uint8_t (&bytes)[16]) noexcept;
[[nodiscard]] bson_decimal128_t decimal_from_bytes(const std::uint8_t* bytes) noexcept;

} // namespace eta::mongodb_sidecar
