#include <stddef.h>
#include <stdint.h>
#include <string.h>

// A native reservation needs a physical address. A variable-length array in
// this live caller supplies it even when ASan relocates fixed-size locals.
void ebi_test_native_slots(size_t bytes, void (*run)(uint8_t*)) {
    _Alignas(64) uint8_t slots[bytes];
    memset(slots, 0, bytes);
    run(slots);
}
