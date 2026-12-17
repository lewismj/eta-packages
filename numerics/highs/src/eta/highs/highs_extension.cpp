#include "eta/highs/highs_metadata.h"
#include "eta/highs/highs_primitives.h"

namespace {

void fill_extension_info(EtaExtensionInfoV1* out_info) {
    if (out_info == nullptr) return;
    out_info->struct_size = sizeof(EtaExtensionInfoV1);
    out_info->abi_id = eta::highs_sidecar::kNativeAbi;
    out_info->extension_id = eta::highs_sidecar::kExtensionId;
    out_info->extension_version = eta::highs_sidecar::kExtensionVersion;
}

} // namespace

extern "C" ETA_NATIVE_EXPORT int eta_register_highs_extension_v1(const EtaNativeApiV1* api,
                                                                   EtaExtensionInfoV1* out_info) {
    fill_extension_info(out_info);
    return eta::highs_sidecar::register_highs_primitives(api);
}
