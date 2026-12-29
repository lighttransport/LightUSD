// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#pragma once

#include <cstdio>
#include <string>

namespace lightusd {

// Output file that replaces its destination only on Commit(). Data goes to a
// temporary file in the same directory, so a failed write keeps the previous
// file, and a layer whose lazy arrays still read the destination through mmap
// can be saved over itself. A destination that is not a regular file (a device
// or a pipe) is written in place. Regular files require safe staging.
class ReplacingOutputFile {
 public:
  ReplacingOutputFile() = default;
  ~ReplacingOutputFile() { Discard(); }
  ReplacingOutputFile(const ReplacingOutputFile &) = delete;
  ReplacingOutputFile &operator=(const ReplacingOutputFile &) = delete;

  // Choose the file to write. False when the destination cannot be written.
  bool Prepare(const std::string &filepath);
  // Borrowed until Commit or Discard. Never reopen the staging pathname.
  std::FILE* file() const { return file_; }
  // Close and publish only if all buffered writes succeeded.
  bool Commit(std::string *err);
  void Discard();

 private:
  std::FILE* file_ = nullptr;
  std::string write_path_;
  std::string destination_;
};

}  // namespace lightusd
