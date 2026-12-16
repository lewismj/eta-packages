// The sidecar's entrypoint and the driver it links. Needs no server.

#include "mongodb_tests.h"

#include "eta/mongodb/mongodb_metadata.h"
#include "eta/mongodb/mongodb_value_builder.h"
#include "eta/mongodb/mongodb_value_helpers.h"
#include "eta/runtime/string_view.h"
#include "eta/runtime/types/primitive.h"

#include <mongoc/mongoc.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

extern "C" int eta_register_mongodb_extension_v1(const EtaNativeApiV1* api,
                                                 EtaExtensionInfoV1* out_info);

namespace {

using eta::mongodb_sidecar::ValueBuilder;
using mongodb_tests::expect;
using eta::runtime::memory::heap::Heap;
using eta::runtime::memory::intern::InternTable;
using eta::runtime::types::PrimitiveFunc;

struct Registered {
    std::string name;  ///< As eta.toml writes it: "%name/arity", "+" for rest args.
    PrimitiveFunc func;
};

struct Host {
    std::vector<Registered> primitives;
    std::vector<std::string> errors;
};

/// Copies the callable, as Eta does when it sets copies_callables_on_register.
int register_primitive(void* user_data, const char* name, const std::uint32_t arity,
                       const std::uint8_t has_rest, void* callable) {
    static_cast<Host*>(user_data)->primitives.push_back(Registered{
        .name = std::string(name) + "/" + std::to_string(arity) + (has_rest != 0 ? "+" : ""),
        .func = *static_cast<PrimitiveFunc*>(callable),
    });
    return ETA_NATIVE_STATUS_OK;
}

void report_error(void* user_data, const char* message) {
    static_cast<Host*>(user_data)->errors.emplace_back(message);
}

EtaNativeApiV1 make_api(Host& host, void* runtime_context) {
    EtaNativeApiV1 api{};
    api.struct_size = sizeof(EtaNativeApiV1);
    api.abi_id = ETA_NATIVE_ABI_ID_V1;
    api.user_data = &host;
    api.runtime_context = runtime_context;
    api.register_primitive = &register_primitive;
    api.report_error = &report_error;
    api.copies_callables_on_register = 1;
    return api;
}

/// The strings of eta.toml's `primitives = [ ... ]` array.
std::vector<std::string> declared_primitives(const std::string& manifest) {
    std::vector<std::string> names;
    const auto start = manifest.find("\nprimitives = [");
    if (start == std::string::npos) return names;
    const auto end = manifest.find("\n]", start);
    auto at = manifest.find('"', start);
    while (at < end) {
        const auto close = manifest.find('"', at + 1);
        names.push_back(manifest.substr(at + 1, close - at - 1));
        at = manifest.find('"', close + 1);
    }
    return names;
}

void test_entrypoint(const std::string& manifest) {
    Heap heap(1ull << 24);
    InternTable intern_table;
    eta::native::SidecarRuntimeBindingV1 binding{};
    binding.heap = &heap;
    binding.intern_table = &intern_table;

    Host host;
    const EtaNativeApiV1 api = make_api(host, &binding);
    EtaExtensionInfoV1 info{};
    expect(eta_register_mongodb_extension_v1(&api, &info) == ETA_NATIVE_STATUS_OK,
           "the entrypoint should register with a complete API");
    if (info.extension_id == nullptr || info.extension_version == nullptr
        || info.abi_id == nullptr) {
        expect(false, "the entrypoint should fill in the extension info");
        return;
    }

    const auto manifest_has = [&](const std::string& line) {
        return manifest.find("\n" + line + "\n") != std::string::npos;
    };
    expect(manifest_has("id = \"" + std::string(info.extension_id) + "\""),
           "eta.toml's native id should be the extension's");
    expect(manifest_has("version = \"" + std::string(info.extension_version) + "\""),
           "eta.toml's version should be the extension's");
    expect(manifest_has("abi = \"" + std::string(info.abi_id) + "\""),
           "eta.toml's native abi should be the extension's");

    std::vector<std::string> registered;
    for (const auto& primitive : host.primitives) registered.push_back(primitive.name);
    std::vector<std::string> declared = declared_primitives(manifest);
    std::ranges::sort(registered);
    std::ranges::sort(declared);
    expect(!declared.empty() && registered == declared,
           "eta.toml should declare exactly the primitives the sidecar registers");

    for (const auto& primitive : host.primitives) {
        if (primitive.name != "%mongo-version/0") continue;
        const auto result = primitive.func({});
        const auto text = result
            ? eta::runtime::StringView::try_from(*result, intern_table) : std::nullopt;
        expect(text && text->view() == eta::mongodb_sidecar::kDriverVersion,
               "%mongo-version should return the pinned driver version");
    }
}

void test_entrypoint_failures() {
    Host host;
    EtaNativeApiV1 no_runtime = make_api(host, nullptr);
    EtaExtensionInfoV1 info{};
    expect(eta_register_mongodb_extension_v1(&no_runtime, &info) == ETA_NATIVE_STATUS_ERROR
               && host.errors.size() == 1u && host.primitives.empty(),
           "without a runtime the entrypoint should report one error and register nothing");

    eta::native::SidecarRuntimeBindingV1 binding{};
    EtaNativeApiV1 no_register = make_api(host, &binding);
    no_register.register_primitive = nullptr;
    expect(eta_register_mongodb_extension_v1(&no_register, &info) == ETA_NATIVE_STATUS_ERROR
               && host.errors.size() == 2u,
           "without a register callback the entrypoint should report an error");
}

/// U5: no error from a failed connection contains any part of a password.
void test_connect_keeps_passwords_out() {
    mongodb_tests::TestRuntime rt;
    eta::native::SidecarRuntimeBindingV1 binding{};
    binding.heap = &rt.heap;
    binding.intern_table = &rt.intern_table;
    Host host;
    const EtaNativeApiV1 api = make_api(host, &binding);
    EtaExtensionInfoV1 info{};
    eta_register_mongodb_extension_v1(&api, &info);
    const auto find = [&](const std::string& name) {
        return std::ranges::find(host.primitives, name, &Registered::name)->func;
    };
    const PrimitiveFunc connect = find("%mongo-connect/2");
    const PrimitiveFunc ping = find("%mongo-ping/1");
    const PrimitiveFunc close = find("%mongo-close!/1");
    const PrimitiveFunc last_error = find("%mongo-last-error/1");

    for (const char* uri : {
             "mongodb://user:hunter2",                        // the host forgotten
             "mongodb://user:hun@ter2@host.invalid",                  // not escaped
             "mongodb://user:hun@ter2/x@host.invalid",
             "mongodb://user:hun@ter2?x@host.invalid",
             "mongodb://user:hunter2:x@host.invalid",
             "mongodb://user:hunter2/x@host.invalid",
             "mongodb://user:hunter2?x@host.invalid/",
             "mongodb://user:hunter2%@host.invalid",
             "mongodb://user:hunter2%zz@host.invalid",
             "mongodb://user:hunter2@host.invalid:99999",
             "mongodb://user:hunter2@",
             "mongodb://user:hunter2@host.invalid/?authMechanism=nope",
             "mongodb://user:hunter2@host.invalid/?tls=hunter2",
             "mongodb://host.invalid/?tls=false&tlsCertificateKeyFilePassword=hunter2",
             "mongodb://host.invalid/?authMechanism=MONGODB-X509&authMechanismProperties=hunter2",
             "mongodb+srv://user:hunter2@cluster.eta.invalid",
             "mongodb+srv://user:hunter2@nodots",
             "http://user:hunter2@host.invalid",
             "user:hunter2@host.invalid",
             "hunter2"}) {
        ValueBuilder builder(rt.binding);
        const auto option = *builder.cons(*builder.symbol("server-selection-timeout-ms"),
                                          *builder.integer(50));
        const std::vector arguments{*builder.string(uri),
                                    *builder.cons(option, eta::runtime::nanbox::Nil)};
        auto result = connect(arguments);
        const bool accepted = result.has_value();
        if (accepted) {
            // The driver is lenient about some of these. Then the error to
            // check is that of the first use.
            const std::vector client{*result};
            result = ping(client);
            (void)close(client);
            expect(!result, std::string(uri) + " should not reach a server");
            if (result) continue;
        }
        const auto* error = std::get_if<eta::runtime::error::VMError>(&result.error());
        const std::string text = error != nullptr ? error->message : "";
        expect(text.starts_with(accepted ? "mongo:ping: mongo:" : "mongo:connect: mongo:"), "unexpected error text: " + text);
        for (const char* part : {"hunter2", "ter2", "hun@"}) {
            expect(text.find(part) == std::string::npos, std::string(uri) + " leaks: " + text);
        }
        const std::vector no_client{eta::runtime::nanbox::False};
        const auto last = last_error(no_client);
        const auto kept = last ? eta::runtime::StringView::try_from(*last, rt.intern_table) : std::nullopt;
        expect(kept && kept->view() == text, "mongo:last-error should return the same text");
    }
}

/// The driver is built with the features the package promises. A missing one
/// is a build option that was renamed or ignored, not a runtime condition.
void test_driver_features() {
    bson_error_t error{};
    for (const char* text : {
             "mongodb://127.0.0.1:27017/?tls=true",
             "mongodb://user:pencil@127.0.0.1/?authMechanism=SCRAM-SHA-256"}) {
        mongoc_uri_t* uri = mongoc_uri_new_with_error(text, &error);
        mongoc_client_pool_t* pool =
            uri != nullptr ? mongoc_client_pool_new_with_error(uri, &error) : nullptr;
        expect(pool != nullptr, std::string(text) + ": " + error.message);
        if (pool != nullptr) mongoc_client_pool_destroy(pool);
        if (uri != nullptr) mongoc_uri_destroy(uri);
    }

    // .invalid never resolves, so this fails either way: with a DNS error if
    // the driver looked the name up, and another if it cannot do SRV lookups.
    mongoc_uri_t* uri = mongoc_uri_new_with_error("mongodb+srv://cluster.eta.invalid", &error);
    mongoc_client_pool_t* pool =
        uri != nullptr ? mongoc_client_pool_new_with_error(uri, &error) : nullptr;
    expect(uri != nullptr && pool == nullptr && error.domain == MONGOC_ERROR_STREAM
               && error.code == MONGOC_ERROR_STREAM_NAME_RESOLUTION,
           std::string("mongodb+srv:// should do a DNS lookup, got: ") + error.message);
    if (pool != nullptr) mongoc_client_pool_destroy(pool);
    if (uri != nullptr) mongoc_uri_destroy(uri);
}

} // namespace

void mongodb_tests::extension_tests(const std::string& package_root) {
    const std::string manifest = read_file(package_root + "/eta.toml");
    test_entrypoint(manifest);
    test_entrypoint_failures();
    test_connect_keeps_passwords_out();
    test_driver_features();
}
