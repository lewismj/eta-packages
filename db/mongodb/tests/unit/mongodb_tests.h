#pragma once

// Shared by the unit tests. Usage: eta_mongodb_unit_tests <package folder>

#include "eta/mongodb/mongodb_value_helpers.h"
#include "eta/runtime/memory/mark_sweep_gc.h"

#include <span>
#include <string>

namespace mongodb_tests {

void expect(bool condition, const std::string& message);

/// Text mode: "\r\n" reads as "\n" on Windows.
std::string read_file(const std::string& path);

/// A runtime with a collector whose only roots are the external ones, so a
/// value that C++ code forgot to root does not survive a collection.
struct TestRuntime {
    eta::runtime::memory::heap::Heap heap{1ull << 28};
    eta::runtime::memory::intern::InternTable intern_table;
    eta::runtime::memory::gc::MarkSweepGC gc;
    eta::mongodb_sidecar::detail::RuntimeBinding binding{&heap, &intern_table, 1};

    TestRuntime() {
        heap.set_gc_callback([this] {
            gc.collect(heap, std::span<const eta::runtime::nanbox::LispVal>(heap.external_roots()));
        });
    }
    ~TestRuntime() { heap.set_gc_callback({}); }
};

void bson_tests(const std::string& package_root);
void columns_tests(const std::string& package_root);
void registry_tests(const std::string& package_root);
void extension_tests(const std::string& package_root);

} // namespace mongodb_tests
