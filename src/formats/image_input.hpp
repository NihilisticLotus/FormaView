#pragma once
#include "formaview/pro_image.hpp"
#include <algorithm>
#include <fstream>
#include <span>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace formaview::imaging {
// Read-only file mapping is virtual address space, not an owned full-file copy.
// Codec reads fault in only the requested compressed chunks. The caller keeps
// its read lease and validates the source stamp before publishing a result.
class ImageInput {
public:
  ImageInput() = default;
  ImageInput(const ImageInput &) = delete;
  ImageInput &operator=(const ImageInput &) = delete;
  ~ImageInput() { release_mapping(); }
  void detach_mapping(std::stop_token stop) {
    if (!mapped_)
      return;
    std::vector<std::byte> snapshot;
    snapshot.reserve(length_);
    constexpr std::size_t chunk = 1024 * 1024;
    while (snapshot.size() < length_) {
      if (stop.stop_requested())
        throw skeletal::Failure(ErrorCode::Cancelled, "Image cache copy cancelled");
      const auto offset = snapshot.size();
      const auto count = std::min(chunk, length_ - offset);
      snapshot.insert(snapshot.end(), mapped_ + offset, mapped_ + offset + count);
    }
    owned_.swap(snapshot);
    release_mapping();
  }
private:
  void release_mapping() {
#ifdef _WIN32
    if (mapped_)
      UnmapViewOfFile(mapped_);
    if (mapping_)
      CloseHandle(mapping_);
    if (file_ != INVALID_HANDLE_VALUE)
      CloseHandle(file_);
    mapping_ = nullptr;
    file_ = INVALID_HANDLE_VALUE;
#else
    if (mapped_)
      munmap(const_cast<std::byte *>(mapped_), length_);
    if (file_ >= 0)
      close(file_);
    file_ = -1;
#endif
    mapped_ = nullptr;
    length_ = 0;
  }
public:
  void map(const std::filesystem::path &path) {
    release_mapping();
#ifdef _WIN32
    file_ = CreateFileW(path.c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER n{};
    if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &n) ||
        n.QuadPart <= 0 || static_cast<std::uint64_t>(n.QuadPart) > SIZE_MAX) {
      release_mapping();
      fail();
    }
    length_ = static_cast<std::size_t>(n.QuadPart);
    mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping_) {
      release_mapping();
      fail();
    }
    mapped_ = static_cast<const std::byte *>(
        MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
#else
    file_ = ::open(path.c_str(), O_RDONLY);
    struct stat s{};
    if (file_ < 0 || fstat(file_, &s) || s.st_size <= 0 ||
        static_cast<std::uint64_t>(s.st_size) > SIZE_MAX) {
      release_mapping();
      fail();
    }
    length_ = static_cast<std::size_t>(s.st_size);
    auto *p = mmap(nullptr, length_, PROT_READ, MAP_PRIVATE, file_, 0);
    if (p != MAP_FAILED)
      mapped_ = static_cast<const std::byte *>(p);
#endif
    if (!mapped_) {
      release_mapping();
      fail();
    }
  }
  void resize(std::size_t n) { owned_.resize(n); }
  const std::byte *data() const { return mapped_ ? mapped_ : owned_.data(); }
  std::byte *writable_data() {
    if (mapped_)
      throw skeletal::Failure(ErrorCode::Internal,
                              "Cannot write through read-only image mapping");
    return owned_.data();
  }
  std::size_t size() const { return mapped_ ? length_ : owned_.size(); }
  std::size_t resident_bytes() const { return owned_.size(); }
  const std::byte &at(std::size_t n) const {
    if (n >= size())
      throw skeletal::Failure(ErrorCode::InvalidArgument,
                              "Truncated image header");
    return data()[n];
  }
  operator std::span<const std::byte>() const { return {data(), size()}; }

private:
  [[noreturn]] static void fail() {
    throw skeletal::Failure(ErrorCode::Io, "Cannot map image input");
  }
  std::vector<std::byte> owned_;
  const std::byte *mapped_{};
  std::size_t length_{};
#ifdef _WIN32
  HANDLE file_{INVALID_HANDLE_VALUE}, mapping_{};
#else
  int file_{-1};
#endif
};
} // namespace formaview::imaging
