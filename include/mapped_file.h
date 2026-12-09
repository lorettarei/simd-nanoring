#pragma once
// Read-only memory-mapped file (POSIX). The whole file is mapped once; the
// kernel pages it in on demand, so a multi-GB ITCH file costs no up-front copy.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

class MappedFile {
public:
    explicit MappedFile(const std::string& path) {
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) fail("open", path);
        struct stat st {};
        if (::fstat(fd, &st) != 0) {
            ::close(fd);
            fail("fstat", path);
        }
        size_ = static_cast<size_t>(st.st_size);
        if (size_ > 0) {
            void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
            if (p == MAP_FAILED) {
                ::close(fd);
                fail("mmap", path);
            }
            data_ = static_cast<const uint8_t*>(p);
            // Sequential scan: ask for aggressive read-ahead.
            ::madvise(const_cast<uint8_t*>(data_), size_, MADV_SEQUENTIAL);
        }
        ::close(fd);  // the mapping stays valid after close
    }

    ~MappedFile() {
        if (data_) ::munmap(const_cast<uint8_t*>(data_), size_);
    }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;

    [[noreturn]] static void fail(const char* what, const std::string& path) {
        throw std::runtime_error(std::string(what) + "(" + path + "): " + std::strerror(errno));
    }
};
