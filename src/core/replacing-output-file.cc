// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "core/replacing-output-file.hh"

#include <atomic>
#include <cstdint>
#include <system_error>

#include "core/native-io.hh"

#if !defined(__wasi__)
#include "external/filesystem/include/ghc/filesystem.hpp"
#endif
#if defined(_WIN32)
#include <process.h>
#elif !defined(__wasi__)
#include <unistd.h>
#endif

namespace lightusd {

bool ReplacingOutputFile::OpenPath(const std::string &path,
                                   std::ios::openmode mode,
                                   std::ofstream *file) {
#if defined(_WIN32)
  file->open(ghc::filesystem::path(path).wstring().c_str(), mode);
#else
  file->open(path.c_str(), mode);
#endif
  return static_cast<bool>(*file);
}

bool ReplacingOutputFile::Prepare(const std::string &filepath) {
  Discard();
  if (!::lightusd::NativeIOEnabled() || filepath.empty()) return false;
  destination_ = filepath;
  write_path_ = filepath;
  in_place_ = true;
  removable_ = false;
  pending_ = true;
#if !defined(__wasi__)
  namespace fs = ghc::filesystem;
  // Replacing what these names point to would not reach the open stream.
  const bool special = filepath.compare(0, 5, "/dev/") == 0 ||
                       filepath.compare(0, 6, "/proc/") == 0;
  std::error_code ec;
  const fs::file_status status = fs::status(fs::path(filepath), ec);
  const bool exists = fs::exists(status);
  if (special || (exists && !fs::is_regular_file(status))) return true;
  removable_ = true;
  fs::path target(filepath);
  if (fs::is_symlink(fs::symlink_status(target, ec))) {
    if (!exists) return true;  // dangling link: create what it names
    target = fs::canonical(target, ec);
    if (ec) return true;
  }
  if (exists) {
    // Renaming over a write-protected file would succeed.
    std::ofstream probe;
    if (!OpenPath(target.string(), std::ios::out | std::ios::app, &probe)) {
      pending_ = false;
      return false;
    }
  }
  static std::atomic<uint64_t> counter{0};
#ifdef _WIN32
  const uint64_t process = static_cast<uint64_t>(_getpid());
#else
  const uint64_t process = static_cast<uint64_t>(getpid());
#endif
  fs::path temporary = target;
  // The name stays valid when the destination's own name is near the limit.
  temporary.replace_filename(".lightusd-" + std::to_string(process) + "-" +
                             std::to_string(counter++) + ".tmp");
  {
    std::ofstream create;
    if (!OpenPath(temporary.string(), std::ios::out | std::ios::binary, &create))
      return true;  // read-only directory
  }
  if (exists) fs::permissions(temporary, status.permissions(), ec);
  destination_ = target.string();
  write_path_ = temporary.string();
  in_place_ = false;
#endif
  return true;
}

bool ReplacingOutputFile::Commit(std::string *err) {
  if (!pending_) return false;
  pending_ = false;
  if (in_place_) return true;
#if !defined(__wasi__)
  std::error_code ec;
  ghc::filesystem::rename(ghc::filesystem::path(write_path_),
                          ghc::filesystem::path(destination_), ec);
  if (ec) {
    if (err) *err = "Failed to replace " + destination_ + ": " + ec.message();
    std::error_code ignored;
    ghc::filesystem::remove(ghc::filesystem::path(write_path_), ignored);
    return false;
  }
#endif
  return true;
}

void ReplacingOutputFile::Discard() {
  if (!pending_) return;
  pending_ = false;
#if !defined(__wasi__)
  std::error_code ignored;
  if (!in_place_ || removable_)
    ghc::filesystem::remove(ghc::filesystem::path(write_path_), ignored);
#endif
}

}  // namespace lightusd
