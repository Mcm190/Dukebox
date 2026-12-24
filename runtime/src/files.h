#pragma once
#include <dukebox/runtime.h>

#include <cstdio>
#include <filesystem>
#include <memory>

namespace duke {

struct DirEntry { std::string name; u64 size = 0, time = 0; bool dir = false; };

// An open file or folder, on the disc or on the hard disk.
struct File {
    std::string path;  // as the console names it
    u64 pos = 0;
    bool delete_on_close = false;
    ~File();
    size_t read(void* to, size_t n);
    size_t write(const void* from, size_t n);
    void flush();
    u64 size() const;
    u64 time() const;
    bool is_dir() const { return dir; }
    void truncate(u64 n);
    u32 rename_to(const std::string& name);
    bool next_entry(const std::string& mask, bool restart, DirEntry* out);

    const Disc::Entry* on_disc = nullptr;
    std::filesystem::path host;
    std::FILE* f = nullptr;
    bool dir = false, device = false;
    std::vector<DirEntry> listing;
    size_t next = 0;
    bool listed = false;
};

u32 file_open(const std::string& name, u32 access, u32 disposition, u32 options, std::shared_ptr<File>* out, u32* info);
u32 file_stat(const std::string& name, DirEntry* out);
bool fs_link_target(const std::string& name, std::string* target);

}  // namespace duke
