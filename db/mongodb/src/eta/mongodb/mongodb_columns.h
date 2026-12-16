#pragma once

/**
 * @file mongodb_columns.h
 * @brief Collects one field of many documents into a column of one type.
 */

#include "eta/mongodb/mongodb_bson.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace eta::mongodb_sidecar {

/// The type is the narrowest that holds every value seen: int < double, and
/// date only among dates. Any other value, or mix, makes the column text, in
/// which integers that had already become doubles read "1.0".
class Column {
public:
    explicit Column(std::string path) : path_(std::move(path)) {}

    /// Add the document's value. A missing field and a null are #f.
    void add(const bson_t* doc);

    /// (name type values), with type one of the symbols int, double, date (epoch
    /// milliseconds) and string.
    [[nodiscard]] ValueBuilder::Result build(ValueBuilder& builder) const;

private:
    enum class Type : std::uint8_t { None, Int, Double, Date, Text };

    [[nodiscard]] static Type type_of(const bson_iter_t* iter);
    void widen(Type to);

    std::string path_;
    Type type_{Type::None};
    std::vector<bool> present_;
    std::vector<std::int64_t> integers_;  ///< Int and Date.
    std::vector<double> doubles_;
    std::vector<std::string> texts_;
};

/// A projection of these paths only. MongoDB projects a field of an array's
/// elements, not one element, so "fills.0.px" needs "fills.px".
[[nodiscard]] BsonPtr columns_projection(const std::vector<std::string>& paths);

} // namespace eta::mongodb_sidecar
