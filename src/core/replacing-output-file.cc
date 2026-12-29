// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "core/replacing-output-file.hh"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <system_error>

#include "core/native-io.hh"

#if !defined(__wasi__)
#include "external/filesystem/include/ghc/filesystem.hpp"
#endif
#if defined(_WIN32)
#include <process.h>
#elif !defined(__wasi__)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lightusd {

namespace {
std::FILE* OpenOutput(const std::string& path, bool exclusive) {
#if defined(_WIN32)
  return _wfopen(ghc::filesystem::path(path).wstring().c_str(),
                 exclusive ? L"wbx" : L"wb");
#else
  return std::fopen(path.c_str(), exclusive ? "wbx" : "wb");
#endif
}
}  // namespace

bool ReplacingOutputFile::Prepare(const std::string &filepath) {
  Discard();
  if (!NativeIOEnabled() || filepath.empty() ||
      filepath.find('\0') != std::string::npos) return false;
  destination_ = filepath;
  static std::atomic<uint64_t> counter{0};
#if !defined(__wasi__)
  namespace fs = ghc::filesystem;
  std::error_code ec;
  fs::path target(filepath);
  const auto status = fs::status(target, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) return false;
  const bool exists = fs::exists(status);
  // Descriptor aliases must still reach the open stream when redirected
  // to a regular file. Ordinary paths under /dev (e.g. /dev/shm) stage.
  const auto parent = target.parent_path().string();
  const bool stream = filepath == "/dev/stdout" || filepath == "/dev/stderr" ||
                      parent == "/dev/fd" || parent == "/proc/self/fd";
  if (stream || (exists && !fs::is_regular_file(status))) {
    file_ = OpenOutput(filepath, false);
    return file_ != nullptr;
  }
  if (fs::is_symlink(fs::symlink_status(target, ec))) {
    if (exists) {
      target = fs::canonical(target, ec);
    } else {
      const auto link = fs::read_symlink(target, ec);
      if (ec) return false;
      target = target.parent_path() / link;
      // Only create a missing leaf, never replace another link in a chain.
      if (fs::is_symlink(fs::symlink_status(target, ec))) return false;
      if (ec == std::errc::no_such_file_or_directory) ec.clear();
    }
    if (ec) return false;
    destination_ = target.string();
  }
  if (exists) {
    // Renaming over a write-protected file would otherwise succeed.
#ifdef _WIN32
    auto* probe = _wfopen(target.wstring().c_str(), L"ab");
#else
    auto* probe = std::fopen(destination_.c_str(), "ab");
#endif
    if (!probe || std::fclose(probe) != 0) return false;
  }
#ifdef _WIN32
  const uint64_t process = static_cast<uint64_t>(_getpid());
#else
  const uint64_t process = static_cast<uint64_t>(getpid());
#endif
  const std::string prefix = (target.parent_path() / ".lightusd-").string();
#else
  const uint64_t process = 0;
  const std::string prefix = filepath.substr(0, filepath.rfind('/') + 1) +
                             ".lightusd-";
#endif
  for (unsigned attempt = 0; attempt < 64; ++attempt) {
    const auto temporary = prefix + std::to_string(process) + "-" +
                           std::to_string(counter++) + ".tmp";
    if (temporary == destination_) continue;
    file_ = OpenOutput(temporary, true);
    if (!file_) {
      if (errno == EEXIST) continue;
      return false;
    }
    write_path_ = temporary;
#if !defined(__wasi__)
    if (exists) {
#ifdef _WIN32
      fs::permissions(fs::path(temporary), status.permissions(), ec);
      const bool failed = bool(ec);
#else
      const bool failed = ::fchmod(::fileno(file_),
          static_cast<mode_t>(status.permissions()) & 0777) != 0;
#endif
      if (failed) {
        Discard();
        return false;
      }
    }
#endif
    return true;
  }
  return false;
}

bool ReplacingOutputFile::Commit(std::string *err) {
  if (!file_) return false;
  const bool failed = std::ferror(file_) != 0;
  const int closed = std::fclose(file_);
  file_ = nullptr;
  if (failed || closed != 0) {
    if (err) *err = "Failed to write " + destination_;
    Discard();
    return false;
  }
  if (write_path_.empty()) return true;
  std::error_code ec;
#if defined(__wasi__)
  if (std::rename(write_path_.c_str(), destination_.c_str()) != 0)
    ec = std::error_code(errno, std::generic_category());
#else
  ghc::filesystem::rename(ghc::filesystem::path(write_path_),
                          ghc::filesystem::path(destination_), ec);
#endif
  if (ec) {
    if (err) *err = "Failed to replace " + destination_ + ": " + ec.message();
    Discard();
    return false;
  }
  write_path_.clear();
  return true;
}

void ReplacingOutputFile::Discard() {
  if (file_) std::fclose(file_);
  file_ = nullptr;
  if (write_path_.empty()) return;
#if defined(__wasi__)
  std::remove(write_path_.c_str());
#else
  std::error_code ignored;
  ghc::filesystem::remove(ghc::filesystem::path(write_path_), ignored);
#endif
  write_path_.clear();
}

}  // namespace lightusd
