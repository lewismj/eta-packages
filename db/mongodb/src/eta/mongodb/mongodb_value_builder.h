#pragma once

/**
 * @file mongodb_value_builder.h
 * @brief Builds Eta values that stay rooted until the builder is gone.
 *
 * Any heap allocation can run a collection, and the collector does not see
 * values held only in C++ locals. The codec therefore allocates only through
 * this class, which roots everything it returns.
 */

#include "eta/mongodb/mongodb_value_helpers.h"
#include "eta/runtime/factory.h"
#include "eta/runtime/hash_table_ops.h"
#include "eta/runtime/nanbox.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace eta::mongodb_sidecar {

class ValueBuilder {
public:
    using Value = eta::runtime::nanbox::LispVal;
    using Result = std::expected<Value, detail::RuntimeError>;

    /// Builders on one heap must be destroyed in the reverse of the order they
    /// were made in, as scopes do.
    explicit ValueBuilder(const detail::RuntimeBinding& runtime)
        : runtime_(runtime), roots_(runtime.heap->make_external_root_frame()) {}

    ValueBuilder(const ValueBuilder&) = delete;
    ValueBuilder& operator=(const ValueBuilder&) = delete;

    [[nodiscard]] const detail::RuntimeBinding& runtime() const noexcept { return runtime_; }

    /// Root a value made elsewhere, such as by an inner builder.
    Value keep(const Value value) {
        roots_.push(value);
        return value;
    }

    [[nodiscard]] static Value boolean(const bool value) noexcept {
        return value ? eta::runtime::nanbox::True : eta::runtime::nanbox::False;
    }

    [[nodiscard]] Result integer(const std::int64_t value) {
        return rooted(eta::runtime::memory::factory::make_fixnum(*runtime_.heap, value));
    }

    [[nodiscard]] Result flonum(const double value) {
        return rooted(eta::runtime::memory::factory::make_flonum(value));
    }

    [[nodiscard]] Result string(const std::string_view text) {
        return rooted(eta::runtime::memory::factory::make_string(
            *runtime_.heap, *runtime_.intern_table, std::string(text)));
    }

    [[nodiscard]] Result symbol(const std::string_view name) {
        return rooted(eta::runtime::memory::factory::make_symbol(
            *runtime_.intern_table, std::string(name)));
    }

    [[nodiscard]] Result bytes(const std::uint8_t* data, const std::size_t size) {
        return rooted(eta::runtime::memory::factory::make_bytevector(
            *runtime_.heap, std::vector<std::uint8_t>(data, data + size)));
    }

    /// The elements must be rooted: made by this builder, or kept by it.
    [[nodiscard]] Result vector(std::vector<Value> elements) {
        return rooted(eta::runtime::memory::factory::make_vector(
            *runtime_.heap, std::move(elements)));
    }

    /// Both values must be rooted.
    [[nodiscard]] Result cons(const Value car, const Value cdr) {
        return rooted(eta::runtime::memory::factory::make_cons(*runtime_.heap, car, cdr));
    }

    /// The keys and values must be rooted. Of two equal keys, the later wins.
    [[nodiscard]] Result hash_map(const std::vector<std::pair<Value, Value>>& entries) {
        namespace table = eta::runtime::hash_table;
        auto map = table::build_from_entries(
            *runtime_.heap, *runtime_.intern_table, entries, table::process_seed(), "mongo");
        if (!map) return std::unexpected(map.error());
        return rooted(eta::runtime::memory::factory::make_hash_map(
            *runtime_.heap, std::move(*map)));
    }

private:
    Result rooted(Result value) {
        if (value && needs_root(*value)) roots_.push(*value);
        return value;
    }

    /// Numbers held in the value itself need no root. A column of a million of
    /// them would otherwise keep a million roots.
    [[nodiscard]] static bool needs_root(const Value value) noexcept {
        namespace nb = eta::runtime::nanbox;
        return nb::ops::is_boxed(value) && nb::ops::tag(value) != nb::Tag::Fixnum;
    }

    detail::RuntimeBinding runtime_;
    detail::Heap::ExternalRootFrame roots_;
};

} // namespace eta::mongodb_sidecar
