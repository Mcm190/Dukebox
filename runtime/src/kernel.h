#pragma once
#include <dukebox/runtime.h>
namespace duke {
constexpr u32 kKernelBase = 0xFFFE0000u, kKernelSize = 0x1000;  // where imported functions appear to live
void kernel_init(const Program& p);
u32 kernel_import(u32 ordinal);          // what the import table holds for this export
void kernel_call(DukeCtx* c, u32 ordinal);
}
