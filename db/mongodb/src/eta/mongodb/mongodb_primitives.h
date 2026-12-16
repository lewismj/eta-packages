#pragma once

/**
 * @file mongodb_primitives.h
 * @brief Primitive registration for the MongoDB native sidecar.
 */

#include "eta/native/sdk.h"

namespace eta::mongodb_sidecar {

/**
 * @brief Register the sidecar's primitives through the Eta sidecar C ABI.
 *
 * Called once for each runtime (the main VM and every actor VM) that binds
 * the sidecar. The primitives it registers allocate on that runtime's heap.
 */
int register_mongodb_primitives(const EtaNativeApiV1* api);

} // namespace eta::mongodb_sidecar
