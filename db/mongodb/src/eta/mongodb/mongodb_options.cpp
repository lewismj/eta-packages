#include "eta/mongodb/mongodb_options.h"

#include "eta/runtime/numeric_value.h"
#include "eta/runtime/types/types.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace eta::mongodb_sidecar {

namespace {

namespace nb = eta::runtime::nanbox;
namespace types = eta::runtime::types;
using detail::LispVal;
using detail::RuntimeBinding;
using eta::runtime::memory::heap::ObjectKind;
using enum OptionKind;

constexpr OptionSpec kConnect[] = {
    {"app-name", MONGOC_URI_APPNAME, Text},
    {"max-pool-size", MONGOC_URI_MAXPOOLSIZE, Count},
    {"wait-queue-timeout-ms", MONGOC_URI_WAITQUEUETIMEOUTMS, Count},
    {"server-selection-timeout-ms", MONGOC_URI_SERVERSELECTIONTIMEOUTMS, Count},
    {"connect-timeout-ms", MONGOC_URI_CONNECTTIMEOUTMS, Count},
    {"socket-timeout-ms", MONGOC_URI_SOCKETTIMEOUTMS, Count},
    {"tls-ca-file", MONGOC_URI_TLSCAFILE, Text},
    {"log-level", "log-level", Text},
};

constexpr OptionSpec kFind[] = {
    {"projection", "projection", Any},
    {"sort", "sort", Ordered},
    {"skip", "skip", Count},
    {"limit", "limit", Count},
    {"batch-size", "batchSize", Count},
    {"max-time-ms", "maxTimeMS", Count},
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"let", "let", Any},
    {"allow-disk-use", "allowDiskUse", Bool},
    {"read-concern", "readConcern", Any},
    {"ordered", nullptr, Bool, &LocalOptions::ordered},
    {"exact-types", nullptr, Bool, &LocalOptions::exact_types},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kInsert[] = {
    {"ordered", "ordered", Bool},
    {"bypass-document-validation", "bypassDocumentValidation", Bool},
    {"comment", "comment", Any},
    {"write-concern", "writeConcern", Any},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kUpdate[] = {
    {"upsert", "upsert", Bool},
    {"array-filters", "arrayFilters", Any},
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"let", "let", Any},
    {"bypass-document-validation", "bypassDocumentValidation", Bool},
    {"write-concern", "writeConcern", Any},
    {"many", nullptr, Bool, &LocalOptions::many},
    {"replace", nullptr, Bool, &LocalOptions::replace},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kDelete[] = {
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"let", "let", Any},
    {"write-concern", "writeConcern", Any},
    {"many", nullptr, Bool, &LocalOptions::many},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kCount[] = {
    {"skip", "skip", Count},
    {"limit", "limit", Count},
    {"max-time-ms", "maxTimeMS", Count},
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"read-concern", "readConcern", Any},
    {"estimated", nullptr, Bool, &LocalOptions::estimated},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kEstimatedCount[] = {
    {"max-time-ms", "maxTimeMS", Count},
    {"comment", "comment", Any},
    {"read-concern", "readConcern", Any},
    {"estimated", nullptr, Bool, &LocalOptions::estimated},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kCommand[] = {
    {"ordered", nullptr, Bool, &LocalOptions::ordered},
    {"exact-types", nullptr, Bool, &LocalOptions::exact_types},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kAggregate[] = {
    {"batch-size", "batchSize", Count},
    {"max-time-ms", "maxTimeMS", Count},
    {"allow-disk-use", "allowDiskUse", Bool},
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"let", "let", Any},
    {"read-concern", "readConcern", Any},
    {"write-concern", "writeConcern", Any},
    {"bypass-document-validation", "bypassDocumentValidation", Bool},
    {"ordered", nullptr, Bool, &LocalOptions::ordered},
    {"exact-types", nullptr, Bool, &LocalOptions::exact_types},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kDistinct[] = {
    {"max-time-ms", "maxTimeMS", Count},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"read-concern", "readConcern", Any},
    {"exact-types", nullptr, Bool, &LocalOptions::exact_types},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

/// Those of a find, without the ones that shape documents.
constexpr OptionSpec kColumns[] = {
    {"sort", "sort", Ordered},
    {"skip", "skip", Count},
    {"limit", "limit", Count},
    {"batch-size", "batchSize", Count},
    {"max-time-ms", "maxTimeMS", Count},
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
    {"comment", "comment", Any},
    {"let", "let", Any},
    {"allow-disk-use", "allowDiskUse", Bool},
    {"read-concern", "readConcern", Any},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kIndex[] = {
    {"name", "name", Text},
    {"unique", "unique", Bool},
    {"sparse", "sparse", Bool},
    {"hidden", "hidden", Bool},
    {"expire-after-seconds", "expireAfterSeconds", Count},
    {"partial-filter-expression", "partialFilterExpression", Any},
    {"collation", "collation", Any},
    {"weights", "weights", Any},
    {"default-language", "default_language", Text},
    {"wildcard-projection", "wildcardProjection", Any},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kBulk[] = {
    {"ordered", "ordered", Bool},
    {"comment", "comment", Any},
    {"let", "let", Any},
    {"write-concern", "writeConcern", Any},
    {"session", nullptr, Id, nullptr, &LocalOptions::session},
    {"cancel", nullptr, Id, nullptr, &LocalOptions::cancel},
};

constexpr OptionSpec kBulkUpdate[] = {
    {"upsert", "upsert", Bool},
    {"array-filters", "arrayFilters", Any},
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
};

constexpr OptionSpec kBulkDelete[] = {
    {"hint", "hint", Ordered},
    {"collation", "collation", Any},
};

constexpr OptionSpec kSession[] = {
    {"causal-consistency", "causalConsistency", Bool},
    {"snapshot", "snapshot", Bool},
};

constexpr OptionSpec kTransaction[] = {
    {"read-concern", "readConcern", Any},
    {"write-concern", "writeConcern", Any},
    {"max-commit-time-ms", "maxCommitTimeMS", Count},
    {"timeout-ms", "timeoutMS", Count},
};

[[nodiscard]] bool is_text(const LispVal value, const bool allow_symbol) {
    return nb::ops::is_boxed(value)
        && (nb::ops::tag(value) == nb::Tag::String
            || (allow_symbol && nb::ops::tag(value) == nb::Tag::Symbol));
}

template <ObjectKind Kind, typename T>
[[nodiscard]] const T* heap_object(const RuntimeBinding& runtime, const LispVal value) {
    if (!nb::ops::is_boxed(value) || nb::ops::tag(value) != nb::Tag::HeapObject) return nullptr;
    return runtime.heap->try_get_as<Kind, T>(nb::ops::payload(value));
}

[[nodiscard]] std::unexpected<EncodeError> error(std::string message) {
    return std::unexpected(EncodeError{std::move(message), false});
}

/// The (name, value) pairs of the alist.
[[nodiscard]] std::expected<std::vector<std::pair<std::string_view, LispVal>>, EncodeError>
option_pairs(const RuntimeBinding& runtime, LispVal value) {
    static constexpr const char* kShape =
        "options: must be an alist such as '((limit . 10)), with symbol keys";
    std::vector<std::pair<std::string_view, LispVal>> pairs;
    const auto add = [&](const LispVal key, const LispVal option) {
        if (!is_text(key, true)) return false;
        const auto name = runtime.intern_table->get_string(nb::ops::payload(key));
        if (!name) return false;
        // A repeated name is an error, which also ends a cyclic list.
        if (std::ranges::any_of(pairs, [&](const auto& pair) { return pair.first == *name; })) {
            return false;
        }
        pairs.emplace_back(*name, option);
        return true;
    };

    while (value != nb::Nil) {
        const auto* cell = heap_object<ObjectKind::Cons, types::Cons>(runtime, value);
        const auto* pair = cell != nullptr
            ? heap_object<ObjectKind::Cons, types::Cons>(runtime, cell->car) : nullptr;
        if (pair == nullptr) return error(kShape);
        if (!add(pair->car, pair->cdr)) {
            return error(std::string(kShape) + " and each name once");
        }
        value = cell->cdr;
    }
    return pairs;
}

} // namespace

std::span<const OptionSpec> connect_options() { return kConnect; }
std::span<const OptionSpec> find_options() { return kFind; }
std::span<const OptionSpec> insert_options() { return kInsert; }
std::span<const OptionSpec> update_options() { return kUpdate; }
std::span<const OptionSpec> delete_options() { return kDelete; }
std::span<const OptionSpec> count_options() { return kCount; }
std::span<const OptionSpec> estimated_count_options() { return kEstimatedCount; }
std::span<const OptionSpec> command_options() { return kCommand; }
std::span<const OptionSpec> aggregate_options() { return kAggregate; }
std::span<const OptionSpec> distinct_options() { return kDistinct; }
std::span<const OptionSpec> columns_options() { return kColumns; }
std::span<const OptionSpec> index_options() { return kIndex; }
std::span<const OptionSpec> bulk_options() { return kBulk; }
std::span<const OptionSpec> bulk_update_options() { return kBulkUpdate; }
std::span<const OptionSpec> bulk_delete_options() { return kBulkDelete; }
std::span<const OptionSpec> session_options() { return kSession; }
std::span<const OptionSpec> transaction_options() { return kTransaction; }

std::expected<ParsedOptions, EncodeError> parse_options(const RuntimeBinding& runtime,
                                                        const LispVal value,
                                                        const std::span<const OptionSpec> specs) {
    const auto pairs = option_pairs(runtime, value);
    if (!pairs) return std::unexpected(pairs.error());

    ParsedOptions out{BsonPtr(bson_new()), {}};
    for (const auto& [name, option] : *pairs) {
        const auto spec = std::ranges::find_if(
            specs, [&](const OptionSpec& s) { return name == s.name; });
        if (spec == specs.end()) {
            std::string known;
            for (const auto& s : specs) known += (known.empty() ? "" : ", ") + std::string(s.name);
            return error("options: unknown option '" + std::string(name)
                         + "'; this operation takes " + known);
        }
        const std::string label = "option " + std::string(name);
        switch (spec->kind) {
            case Bool:
                if (option != nb::True && option != nb::False) {
                    return error(label + ": must be #t or #f");
                }
                break;
            case Count: {
                const auto n = eta::runtime::classify_numeric(option, *runtime.heap);
                if (!n.is_fixnum() || n.int_val < 0) {
                    return error(label + ": must be an integer, 0 or more");
                }
                break;
            }
            case Text:
                if (!is_text(option, false)) return error(label + ": must be a string");
                break;
            case Id: {
                const auto n = eta::runtime::classify_numeric(option, *runtime.heap);
                if (!n.is_fixnum() || n.int_val < 1) {
                    return error(label + ": must be one that was opened for this client");
                }
                out.local.*(spec->id) = n.int_val;
                continue;
            }
            case Any:
            case Ordered: break;
        }
        if (spec->local != nullptr) {
            out.local.*(spec->local) = option == nb::True;
            continue;
        }
        const auto encoded = encode_field(
            runtime, out.driver.get(), spec->driver_name, option, label, spec->kind == Ordered);
        if (!encoded) return std::unexpected(encoded.error());
    }
    return out;
}

} // namespace eta::mongodb_sidecar
