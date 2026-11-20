#include "whp_runtime.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
namespace {
struct arguments { int operation; double input, result; int error; } args;
int payload(void *pointer) {
    auto &a = *static_cast<arguments *>(pointer);
    errno = 0;
    switch (a.operation) {
    case 0: { double (*volatile fn)(double) = std::sin; a.result = fn(a.input); break; }
    case 1: { double (*volatile fn)(double) = std::cos; a.result = fn(a.input); break; }
    case 2: { double (*volatile fn)(double) = std::tan; a.result = fn(a.input); break; }
    case 3: { double (*volatile fn)(double) = std::exp2; a.result = fn(a.input); break; }
    case 4: { double (*volatile fn)(double) = std::log2; a.result = fn(a.input); break; }
    case 5: errno = 0; a.result = errno; break;
    case 6: a.result = std::fprintf(stderr, "WHP resident diagnostic %.3f\n", a.input); break;
    default: return 2;
    }
    a.error = errno;
    return 0;
}
}

int main(int argc, char **argv) {
    args.operation = argc > 1 ? std::atoi(argv[1]) : 0;
    args.input = argc > 2 ? std::atof(argv[2]) : 0.75;
    payload(&args);
    const double expected = args.result;
    const int expected_error = args.error;
    args.result = 0; args.error = 0;
    if (!whp::initialize() || !whp::add_runtime_modules()) return 1;
    const int result = whp::enter(payload, &args);
    std::printf("WHP CRT operation=%d input=%.17g output=%.17g status=%d\n",
                args.operation, args.input, args.result, result);
    const bool stopped = whp::shutdown();
    const bool matched = args.error == expected_error &&
        (std::memcmp(&expected, &args.result, sizeof(double)) == 0 ||
         (std::isnan(expected) && std::isnan(args.result)));
    return result == 0 && stopped && matched ? 0 : 1;
}
