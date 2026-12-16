// SPDX-License-Identifier: Apache-2.0
//
/// @file usd-to-mjcf.hh
/// @brief Export a USD Physics stage (as written by the URDF/MJCF importer, or
///        any stage that follows UsdPhysics conventions) back to MuJoCo MJCF.
///
/// The exporter reads authored values only; it never simulates. Attributes that
/// the importer leaves for MuJoCo's compiler to resolve (`mjc:inheritRange`,
/// a positive `mjc:biasPrm[2]` meaning dampratio, `mjc:springdamper`) are
/// written back as the MJCF attributes they came from, not as resolved numbers.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

struct MjcfExportOptions {
  std::string model_name = "exported";
  /// Directory (relative to the MJCF file) the mesh files are referenced from.
  std::string mesh_dir = "assets";
  bool write_meshes = true;
};

struct MjcfExportResult {
  std::string xml;
  /// (file name relative to `mesh_dir`, OBJ text)
  std::vector<std::pair<std::string, std::string>> meshes;
  std::vector<std::string> warnings;
  size_t bodies = 0, joints = 0, geoms = 0, actuators = 0;
};

bool ExportMjcf(const Stage& stage, const MjcfExportOptions& options,
                MjcfExportResult* out, std::string* err);

}  // namespace tydra
}  // namespace lightusd
