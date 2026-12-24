// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#pragma once

#include <fstream>
#include <string>

namespace lightusd {

// Output file that replaces its destination only on Commit(). Data goes to a
// temporary file in the same directory, so a failed write keeps the previous
// file, and a layer whose lazy arrays still read the destination through mmap
// can be saved over itself. A destination that is not a regular file (a device
// or a pipe), or whose directory is not writable, is written in place.
class ReplacingOutputFile {
 public:
  ReplacingOutputFile() = default;
  ~ReplacingOutputFile() { Discard(); }
  ReplacingOutputFile(const ReplacingOutputFile &) = delete;
  ReplacingOutputFile &operator=(const ReplacingOutputFile &) = delete;

  // Choose the file to write. False when the destination cannot be written.
  bool Prepare(const std::string &filepath);
  // The (UTF-8) path to write.
  const std::string &path() const { return write_path_; }
  bool Open(std::ofstream *file) const {
    return OpenPath(write_path_, std::ios::out | std::ios::binary, file);
  }
  // Move the closed file over the destination.
  bool Commit(std::string *err);
  // Remove the temporary file. A destination written in place is removed too
  // when it is a regular file: it would be truncated.
  void Discard();

 private:
  static bool OpenPath(const std::string &path, std::ios::openmode mode,
                       std::ofstream *file);

  std::string write_path_;
  std::string destination_;
  bool in_place_ = false;
  bool removable_ = false;
  bool pending_ = false;
};

}  // namespace lightusd
