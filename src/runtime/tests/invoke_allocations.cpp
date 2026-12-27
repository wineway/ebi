// x86-64 Itanium ABI symbols used by the production static archive.
// Interrupt the first selected allocation only. No fault hooks are
// exported by the runtime or installed in any embedding application.
#include <cstddef>
#include <new>
extern "C" {
int fail_new;
void* __real__Znwm(std::size_t);
void* __real__Znam(std::size_t);
void* __wrap__Znwm(std::size_t n) {
    if (fail_new & 2) {
        fail_new = 0;
        throw std::bad_alloc{};
    }
    return __real__Znwm(n);
}
void* __wrap__Znam(std::size_t n) {
    if (fail_new & 1) {
        fail_new = 0;
        throw std::bad_alloc{};
    }
    return __real__Znam(n);
}
}
