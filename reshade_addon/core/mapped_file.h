#pragma once
// A file read through a mapping: what is read of it takes no memory of ours, and the system may drop the pages at any
// time. The file may be replaced or renamed meanwhile; the mapping keeps showing the one it was opened on.
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

class MappedView {
public:
    static std::shared_ptr<const MappedView> Open(const std::wstring& path) // null: not there, empty, or not mappable
    {
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return nullptr;
        std::shared_ptr<MappedView> v;
        LARGE_INTEGER n{};
        if (GetFileSizeEx(f, &n) && n.QuadPart > 0) {
            if (const HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
                if (const void* const at = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) {
                    v.reset(new MappedView);
                    v->at_ = static_cast<const uint8_t*>(at);
                    v->size_ = (size_t)n.QuadPart;
                }
                CloseHandle(m);
            }
        }
        CloseHandle(f);
        return v;
    }
    ~MappedView()
    {
        if (at_) UnmapViewOfFile(at_);
    }
    MappedView(const MappedView&) = delete;
    MappedView& operator=(const MappedView&) = delete;
    const uint8_t* data() const { return at_; }
    size_t size() const { return size_; }

private:
    MappedView() = default;
    const uint8_t* at_ = nullptr;
    size_t size_ = 0;
};

// Reads on through a mapped file; every read fails once one has gone past its end.
class MappedReader {
public:
    explicit MappedReader(std::shared_ptr<const MappedView> file)
        : file_(std::move(file))
    {}
    template <typename T> bool Get(T& v)
    {
        const uint8_t* const p = Take(sizeof v);
        if (p) memcpy(&v, p, sizeof v);
        return p != nullptr;
    }
    const uint8_t* Take(size_t n)
    {
        if (!file_ || n > file_->size() - at_) {
            file_.reset();
            return nullptr;
        }
        const uint8_t* const p = file_->data() + at_;
        at_ += n;
        return p;
    }
    const std::shared_ptr<const MappedView>& File() const { return file_; }

private:
    std::shared_ptr<const MappedView> file_;
    size_t at_ = 0;
};
