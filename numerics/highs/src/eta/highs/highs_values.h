#pragma once

/**
 * @file highs_values.h
 * @brief Reads Eta values into C++ and builds Eta values from it.
 *
 * Both report trouble by throwing: a ModelError for an argument of the wrong
 * shape, EtaError for a failure of the runtime. The wrapper around every
 * primitive turns them into Eta errors (highs_primitives.cpp).
 */

#include "eta/highs/highs_model.h"
#include "eta/native/runtime_binding.h"
#include "eta/native/sdk.h"
#include "eta/runtime/error.h"
#include "eta/runtime/factory.h"
#include "eta/runtime/hash_table_ops.h"
#include "eta/runtime/nanbox.h"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace eta::highs_sidecar {

using eta::runtime::error::RuntimeError;
using eta::runtime::memory::heap::Heap;
using eta::runtime::memory::intern::InternTable;
using eta::runtime::nanbox::LispVal;

/// The runtime a primitive call reads from and allocates in.
struct RuntimeBinding {
    void* context{nullptr};
    EtaAllocNativeObjectFnV1 alloc_native_object{nullptr};
    EtaGetNativeObjectFnV1 get_native_object{nullptr};
    Heap* heap{nullptr};
    InternTable* intern_table{nullptr};
};

struct EtaError {
    RuntimeError error;
};

template <typename T>
[[nodiscard]] T take(std::expected<T, RuntimeError> value) {
    if (!value) throw EtaError{std::move(value.error())};
    return std::move(*value);
}

// ---------------------------------------------------------------------------
// Reading. `what` names the value in the error.

/// The elements of a list or vector.
[[nodiscard]] std::vector<LispVal> elements(const RuntimeBinding& rt, LispVal value,
                                            const std::string& what);
[[nodiscard]] bool is_vector(const RuntimeBinding& rt, LispVal value);
/// The two halves of a pair, if it is one.
[[nodiscard]] std::optional<std::pair<LispVal, LispVal>> as_pair(const RuntimeBinding& rt,
                                                                 LispVal value);
[[nodiscard]] double number(const RuntimeBinding& rt, LispVal value, const std::string& what);
/// A number, or #f for `none`.
[[nodiscard]] double limit(const RuntimeBinding& rt, LispVal value, double none,
                           const std::string& what);
[[nodiscard]] int index(const RuntimeBinding& rt, LispVal value, const std::string& what);
[[nodiscard]] std::vector<double> numbers(const RuntimeBinding& rt, LispVal value,
                                          const std::string& what);
[[nodiscard]] std::vector<int> indices(const RuntimeBinding& rt, LispVal value,
                                       const std::string& what);
/// The text of a symbol or string, or nothing.
[[nodiscard]] std::optional<std::string> text_of(const RuntimeBinding& rt, LispVal value);
[[nodiscard]] std::string text(const RuntimeBinding& rt, LispVal value, const std::string& what);

// ---------------------------------------------------------------------------
// Building

/// Roots everything it makes until it is gone: any allocation can run a
/// collection, which does not see values held only in C++.
class ValueBuilder {
public:
    explicit ValueBuilder(const RuntimeBinding& rt)
        : rt_(rt), roots_(rt.heap->make_external_root_frame()) {}
    ValueBuilder(const ValueBuilder&) = delete;
    ValueBuilder& operator=(const ValueBuilder&) = delete;

    [[nodiscard]] static LispVal boolean(const bool value) noexcept {
        return value ? eta::runtime::nanbox::True : eta::runtime::nanbox::False;
    }
    [[nodiscard]] LispVal integer(const std::int64_t value) {
        return keep(take(eta::runtime::memory::factory::make_fixnum(*rt_.heap, value)));
    }
    [[nodiscard]] LispVal real(const double value) {
        return take(eta::runtime::memory::factory::make_flonum(value));
    }
    /// #f for nothing, and for an infinity, which is how a missing limit reads.
    [[nodiscard]] LispVal real_or_false(std::optional<double> value);
    [[nodiscard]] LispVal reals(const std::vector<double>& values);
    [[nodiscard]] LispVal symbol(const std::string_view name) {
        return keep(take(eta::runtime::memory::factory::make_symbol(*rt_.intern_table,
                                                                    std::string(name))));
    }
    [[nodiscard]] LispVal string(const std::string_view value) {
        return keep(take(eta::runtime::memory::factory::make_string(
            *rt_.heap, *rt_.intern_table, std::string(value))));
    }
    [[nodiscard]] LispVal vector(std::vector<LispVal> values) {
        return keep(take(
            eta::runtime::memory::factory::make_vector(*rt_.heap, std::move(values))));
    }
    [[nodiscard]] LispVal cons(const LispVal car, const LispVal cdr) {
        return keep(take(eta::runtime::memory::factory::make_cons(*rt_.heap, car, cdr)));
    }
    [[nodiscard]] LispVal list(const std::vector<LispVal>& values);
    /// A hash map with symbols for keys.
    [[nodiscard]] LispVal hash_map(
        const std::vector<std::pair<std::string_view, LispVal>>& entries);

private:
    LispVal keep(const LispVal value) {
        roots_.push(value);
        return value;
    }

    RuntimeBinding rt_;
    Heap::ExternalRootFrame roots_;
};

} // namespace eta::highs_sidecar
