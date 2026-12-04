#include <QCoreApplication>
#include <cstring>
#include "test_harness.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    for (auto& c : uni_test::registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        int before = uni_test::failures();
        try { c.fn(); } catch (const std::exception& e) { std::printf("    EXCEPTION %s\n", e.what()); ++uni_test::failures(); }
        std::printf("[%s] %s\n", uni_test::failures() == before ? " ok " : "FAIL", c.name);
        ++ran;
    }
    std::printf("%d tests, %d failures\n", ran, uni_test::failures());
    return uni_test::failures() ? 1 : 0;
}
