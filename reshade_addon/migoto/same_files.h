#pragma once
// Which files of the Mods hold the same bytes, for the texture loader (port_vars.cpp).
#include "ResourceLoading.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace MigotoPort {

struct FileBytes { // a file as it was read
    std::unique_ptr<uint8_t[]> data; // null: it was not
    size_t size = 0;
    FileIdentity identity;
};
FileBytes ReadWholeFile(const std::wstring& path);

// Every content has a number, which all files that hold it have in common.
class SameFiles {
public:
    // Of the file that is there now, without reading it; 0 if it was not here yet or has been written to since.
    unsigned Known(const std::wstring& path);
    unsigned ContentOf(const std::wstring& path, const FileBytes& file);
    unsigned Compared() const { return compared_.load(std::memory_order_relaxed); } // files read again for this

private:
    struct File {
        std::wstring path;
        FileIdentity identity;
        uint64_t sample;
        unsigned content;
    };
    unsigned Find(const FileIdentity& identity, const std::wstring& path); // under mutex_

    std::mutex mutex_; // not held while files are read
    std::unordered_map<uint64_t, std::vector<File>> by_size_; // under mutex_
    unsigned contents_ = 0; // under mutex_
    std::atomic<unsigned> compared_{ 0 };
};
extern SameFiles g_same_files;

} // namespace MigotoPort
