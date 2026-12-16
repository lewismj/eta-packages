#pragma once

/**
 * @file mongodb_value_helpers.h
 * @brief Runtime binding, error and value helpers for the MongoDB sidecar.
 */

#include "eta/native/runtime_binding.h"
#include "eta/native/sdk.h"
#include "eta/runtime/error.h"
#include "eta/runtime/factory.h"
#include "eta/runtime/nanbox.h"

#include <atomic>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace eta::mongodb_sidecar::detail {

using eta::runtime::error::RuntimeError;
using eta::runtime::error::RuntimeErrorCode;
using eta::runtime::error::VMError;
using eta::runtime::memory::heap::Heap;
using eta::runtime::memory::intern::InternTable;
using eta::runtime::nanbox::LispVal;

/// The runtime a primitive call allocates its results in.
struct RuntimeBinding {
    Heap* heap{nullptr};
    InternTable* intern_table{nullptr};
    /// Identifies the runtime for the life of the process. A heap's address
    /// does not: it can be used again after an actor exits.
    std::uint64_t serial{0};
};

[[nodiscard]] inline RuntimeError internal_error(std::string message) {
    return RuntimeError{VMError{RuntimeErrorCode::InternalError, std::move(message)}};
}

/// Read the runtime's heap and intern table from the native API table, and
/// give it a serial number.
[[nodiscard]] inline std::expected<RuntimeBinding, std::string> runtime_binding_from_api(
    const EtaNativeApiV1& api) {
    const auto* binding =
        static_cast<const eta::native::SidecarRuntimeBindingV1*>(api.runtime_context);
    if (binding == nullptr || binding->heap == nullptr || binding->intern_table == nullptr) {
        return std::unexpected(std::string("runtime heap/intern table is unavailable"));
    }
    static std::atomic<std::uint64_t> next_serial{1};
    return RuntimeBinding{.heap = binding->heap,
                          .intern_table = binding->intern_table,
                          .serial = next_serial.fetch_add(1)};
}

[[nodiscard]] inline std::expected<LispVal, RuntimeError> make_eta_string(
    const RuntimeBinding& runtime,
    const std::string_view text) {
    auto value = eta::runtime::memory::factory::make_string(
        *runtime.heap, *runtime.intern_table, std::string(text));
    if (!value) return std::unexpected(value.error());
    return *value;
}

} // namespace eta::mongodb_sidecar::detail
