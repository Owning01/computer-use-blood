// Tiny C anchor so Blood's Ffi linker includes the package C toolchain cleanly.
#include <stdint.h>
int32_t cu_shim_version(void) { return 100; }
