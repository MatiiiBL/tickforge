#include <exception>
#include <type_traits>
#include <utility>

#include "test_util.hpp"

namespace test {

namespace {
int failures = 0;
}

std::vector<Case>& registry() {
    static std::vector<Case> cases;
    return cases;
}

void report_failure(const char* file, int line, const std::string& message) {
    ++failures;
    std::cerr << "    " << file << ':' << line << ": " << message << '\n';
}

}  // namespace test

// usage: model_tests [SUITE]
int main(int argc, char** argv) {
    const std::string filter = argc > 1 ? argv[1] : "";
    int ran = 0;
    int failed = 0;
    for (const auto& test_case : test::registry()) {
        if (!filter.empty() && test_case.suite != filter) {
            continue;
        }
        const int before = test::failures;
        try {
            test_case.run();
        } catch (const std::exception& error) {
            test::report_failure(test_case.name.c_str(), 0, std::string("exception: ") + error.what());
        }
        const bool ok = test::failures == before;
        std::cout << (ok ? "ok    " : "FAIL  ") << test_case.suite << '.' << test_case.name << '\n';
        ++ran;
        failed += ok ? 0 : 1;
    }
    std::cout << ran - failed << '/' << ran << " passed\n";
    return failed == 0 && ran > 0 ? 0 : 1;  // An empty suite is a failure, not a pass.
}
