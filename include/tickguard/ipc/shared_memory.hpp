// POSIX shared memory (shm_open + mmap), identical on QNX and Linux.

#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

namespace tg::ipc {

class SharedMemory {
public:
    // Create (replacing any stale segment with the same name) and map read-write.
    static SharedMemory create(const std::string& name, std::size_t size) {
        shm_unlink(name.c_str());
        const int fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd == -1) {
            throw std::runtime_error("shm_open(create " + name + "): " + std::strerror(errno));
        }
        if (ftruncate(fd, static_cast<off_t>(size)) == -1) {
            const int error = errno;
            close(fd);
            shm_unlink(name.c_str());
            throw std::runtime_error("ftruncate(" + name + "): " + std::strerror(error));
        }
        return SharedMemory(name, fd, size, true);
    }

    // Map an existing segment read-write. Returns an empty object if it does not exist yet.
    static SharedMemory open(const std::string& name) {
        const int fd = shm_open(name.c_str(), O_RDWR, 0);
        if (fd == -1) {
            if (errno == ENOENT) {
                return SharedMemory();
            }
            throw std::runtime_error("shm_open(" + name + "): " + std::strerror(errno));
        }
        struct stat info {};
        if (fstat(fd, &info) == -1) {
            const int error = errno;
            close(fd);
            throw std::runtime_error("fstat(" + name + "): " + std::strerror(error));
        }
        if (info.st_size == 0) {  // created but not sized yet: treat as not ready
            close(fd);
            return SharedMemory();
        }
        return SharedMemory(name, fd, static_cast<std::size_t>(info.st_size), false);
    }

    SharedMemory() = default;
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;
    SharedMemory(SharedMemory&& other) noexcept { *this = std::move(other); }
    SharedMemory& operator=(SharedMemory&& other) noexcept {
        if (this != &other) {
            release();
            name_ = std::move(other.name_);
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0);
            owner_ = std::exchange(other.owner_, false);
        }
        return *this;
    }
    ~SharedMemory() { release(); }

    [[nodiscard]] bool valid() const noexcept { return data_ != nullptr; }
    [[nodiscard]] std::byte* data() const noexcept { return static_cast<std::byte*>(data_); }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    // Remove the name now; existing mappings stay valid until unmapped.
    void unlink() noexcept {
        if (owner_) {
            shm_unlink(name_.c_str());
            owner_ = false;
        }
    }

private:
    std::string name_;
    void* data_{nullptr};
    std::size_t size_{0};
    bool owner_{false};

    SharedMemory(std::string name, int fd, std::size_t size, bool owner) : name_(std::move(name)), owner_(owner) {
        void* mapping = size == 0 ? MAP_FAILED : mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int error = errno;
        close(fd);
        if (mapping == MAP_FAILED) {
            if (owner_) {
                shm_unlink(name_.c_str());
            }
            throw std::runtime_error("mmap(" + name_ + "): " + std::strerror(error));
        }
        data_ = mapping;
        size_ = size;
    }

    void release() noexcept {
        if (data_ != nullptr) {
            munmap(data_, size_);
            data_ = nullptr;
        }
        unlink();
    }
};

}  // namespace tg::ipc
