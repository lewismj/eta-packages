#include "mongodb_tests.h"

#include <fstream>
#include <iostream>
#include <iterator>

namespace {
int g_failures = 0;
}

void mongodb_tests::expect(const bool condition, const std::string& message) {
    if (condition) return;
    std::cerr << "FAILED: " << message << '\n';
    ++g_failures;
}

std::string mongodb_tests::read_file(const std::string& path) {
    std::ifstream file(path);
    std::string text{std::istreambuf_iterator<char>(file), {}};
    expect(!text.empty(), "cannot read " + path);
    return text;
}

int main(const int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: eta_mongodb_unit_tests <package folder>\n";
        return 2;
    }
    mongodb_tests::extension_tests(argv[1]);  // first: it initialises the driver
    mongodb_tests::bson_tests(argv[1]);
    mongodb_tests::columns_tests(argv[1]);
    mongodb_tests::registry_tests(argv[1]);
    return g_failures == 0 ? 0 : 1;
}
