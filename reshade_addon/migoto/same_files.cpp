#include "same_files.h"
#include "../core/fnv.h"
#include <algorithm>
#include <cstring>

namespace MigotoPort {

SameFiles g_same_files;

namespace {
// Nobody writes to the file while it is open here, but its folder can be renamed.
struct OpenFile {
    HANDLE h;
    explicit OpenFile(const std::wstring& path)
        : h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
              FILE_FLAG_SEQUENTIAL_SCAN, nullptr))
    {}
    ~OpenFile()
    {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    bool Identity(FileIdentity* identity) const
    {
        return h != INVALID_HANDLE_VALUE && GetFileIdentity(h, identity);
    }
    bool Read(void* to, size_t bytes) const
    {
        DWORD n = 0;
        return ReadFile(h, to, (DWORD)bytes, &n, nullptr) && n == bytes;
    }
};

// Textures of one size and format are files of one size, so a large library has hundreds that only their contents tell
// apart. Pieces from all over a file do that for nearly every one; those that agree in them are compared whole.
uint64_t Sample(const FileBytes& file)
{
    constexpr size_t kPieces = 64;
    constexpr size_t kPiece = 64;
    if (file.size <= kPieces * kPiece) return Fnv1a64(file.data.get(), file.size);
    const size_t step = (file.size - kPiece) / (kPieces - 1);
    uint64_t h = kFnv64Basis;
    for (size_t i = 0; i < kPieces; ++i) h = Fnv1a64(file.data.get() + i * step, kPiece, h);
    return h;
}

// The file with this identity, if it still is that, holds these bytes.
bool Holds(const std::wstring& path, const FileIdentity& identity, const FileBytes& bytes)
{
    constexpr size_t kPart = 1 << 20;
    const OpenFile file(path);
    FileIdentity now;
    if (!file.Identity(&now) || !(now == identity)) return false;
    const auto part = std::make_unique_for_overwrite<uint8_t[]>((std::min)(kPart, bytes.size));
    for (size_t at = 0; at < bytes.size; at += kPart) {
        const size_t n = (std::min)(kPart, bytes.size - at);
        if (!file.Read(part.get(), n) || memcmp(part.get(), bytes.data.get() + at, n)) return false;
    }
    return true;
}
} // namespace

FileBytes ReadWholeFile(const std::wstring& path)
{
    FileBytes out;
    const OpenFile file(path);
    if (!file.Identity(&out.identity) || !out.identity.size || out.identity.size > MAXDWORD) return out;
    auto data = std::make_unique_for_overwrite<uint8_t[]>((size_t)out.identity.size);
    if (!file.Read(data.get(), (size_t)out.identity.size)) return out;
    out.size = (size_t)out.identity.size;
    out.data = std::move(data);
    return out;
}

unsigned SameFiles::Find(const FileIdentity& identity, const std::wstring& path)
{
    const auto files = by_size_.find(identity.size);
    if (files == by_size_.end()) return 0;
    for (File& f : files->second) {
        if (!(f.identity == identity)) continue;
        if (f.path != path) f.path = path; // where it can be opened now: a folder above it was renamed
        return f.content;
    }
    return 0;
}

unsigned SameFiles::Known(const std::wstring& path)
{
    FileIdentity identity;
    if (!GetFileIdentity(path.c_str(), &identity)) return 0;
    std::lock_guard l(mutex_);
    return Find(identity, path);
}

unsigned SameFiles::ContentOf(const std::wstring& path, const FileBytes& file)
{
    const uint64_t sample = Sample(file);
    std::vector<File> like;
    {
        std::lock_guard l(mutex_);
        if (const unsigned known = Find(file.identity, path)) return known;
        for (const File& f : by_size_[file.size])
            if (f.sample == sample) like.push_back(f);
    }
    unsigned content = 0;
    unsigned other = 0;
    for (const File& f : like) {
        if (f.content == other) continue;
        compared_.fetch_add(1, std::memory_order_relaxed);
        if (Holds(f.path, f.identity, file)) {
            content = f.content;
            break;
        }
        other = f.content;
    }
    std::lock_guard l(mutex_);
    if (!content) content = ++contents_;
    by_size_[file.size].push_back({ path, file.identity, sample, content });
    return content;
}

} // namespace MigotoPort
