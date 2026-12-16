#pragma once

/**
 * @file mongodb_metadata.h
 * @brief Compile-time metadata constants for the MongoDB sidecar package.
 */

#include "eta/native/sdk.h"

namespace eta::mongodb_sidecar {

/// Extension identifier, as eta.toml's [native] id gives it.
inline constexpr const char* kExtensionId = "eta.mongodb.sidecar";

/// Package version. The build reads it from eta.toml.
inline constexpr const char* kExtensionVersion = ETA_MONGODB_PACKAGE_VERSION;

/// Pinned MongoDB C driver version (cmake/FetchMongoC.cmake).
inline constexpr const char* kDriverVersion = ETA_MONGODB_DRIVER_VERSION;

/// Native ABI identifier expected by this sidecar package.
inline constexpr const char* kNativeAbi = ETA_NATIVE_ABI_ID_V1;

} // namespace eta::mongodb_sidecar
