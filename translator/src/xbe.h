// Reads an original Xbox executable (.xbe): header, sections, kernel import table, library versions.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace duke {

struct XbeSection {
    std::string name;
    uint32_t flags = 0, va = 0, vsize = 0, raw = 0, raw_size = 0;
    bool writable() const { return flags & 1; }
};

struct Xbe {
    std::vector<uint8_t> file;
    std::vector<uint8_t> image;  // the program as it lies in memory, from `base`
    uint32_t base = 0, image_size = 0, header_size = 0, entry = 0, thunks = 0, tls = 0, title_id = 0, timestamp = 0;
    std::u16string title;
    std::vector<XbeSection> sections;
    std::vector<uint32_t> imports;  // kernel export ordinals, in import table order

    // Returns an empty string on success, else what is wrong with the file.
    std::string load(std::vector<uint8_t> bytes);
    const XbeSection* section_at(uint32_t va) const;
    bool in_image(uint32_t va, uint32_t n = 1) const { return va >= base && uint64_t(va) + n <= uint64_t(base) + image.size(); }
    uint8_t u8(uint32_t va) const { return image[va - base]; }
    uint32_t u32(uint32_t va) const;
    // FNV-1a over the contents of the named sections: identifies the code, whatever the data or header say.
    // (Section flags do not help here: Xbox linkers mark .data and .rdata executable too.)
    uint64_t code_hash(const std::vector<std::string>& names) const;
};

}  // namespace duke
