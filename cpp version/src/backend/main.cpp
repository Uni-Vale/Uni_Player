#include "backend_app.h"

int main(int argc, char** argv) {
    uni::BackendOptions options;
    int exitCode = 0;
    if (!uni::parseBackendArgs(argc, argv, options, exitCode)) return exitCode;
    return uni::runBackend(argc, argv, options);
}
