#pragma once
#include <cstdint>
namespace duke {  // state: 116 bytes, as the Xbox kernel's own
void sha1_init(uint8_t* state);
void sha1_update(uint8_t* state, const uint8_t* data, uint32_t n);
void sha1_final(uint8_t* state, uint8_t digest[20]);
}
