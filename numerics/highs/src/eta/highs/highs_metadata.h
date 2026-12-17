#pragma once

/**
 * @file highs_metadata.h
 * @brief Compile-time metadata constants for the HiGHS sidecar package.
 */

#include "eta/native/sdk.h"

namespace eta::highs_sidecar {

/// Extension identifier, as eta.toml's [native] id gives it.
inline constexpr const char* kExtensionId = "eta.highs.sidecar";

/// Package version. The build reads it from eta.toml.
inline constexpr const char* kExtensionVersion = ETA_HIGHS_PACKAGE_VERSION;

/// Native ABI identifier expected by this sidecar package.
inline constexpr const char* kNativeAbi = ETA_NATIVE_ABI_ID_V1;

} // namespace eta::highs_sidecar
