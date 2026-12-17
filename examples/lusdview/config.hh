// SPDX-License-Identifier: Apache-2.0
// lusdview - startup JSON config loading.
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace lusdview {

struct StartupConfig {
  std::optional<float> fontSizePx;
  std::optional<float> windowScale;
  std::optional<int> windowWidth;
  std::optional<int> windowHeight;
  std::optional<float> orbitSensitivity;
  std::optional<float> panSensitivity;
  std::optional<float> dollySensitivity;
  std::optional<bool> invertYaw;
  std::optional<bool> invertDolly;
  std::optional<std::string> cameraConform;
  std::optional<bool> adaptiveQuality;
  std::optional<bool> stormLightUnits;  // render.storm_light_units
  std::optional<float> targetRenderFps;
  std::optional<float> minRenderScale;
  std::optional<std::string> transparency;  // auto | weighted | sorted
  std::optional<std::string> cudaRtBackend;  // auto | optix | software
  // Limits for runtime MaterialX Vulkan shader compilation. The source-size
  // guard is measured in KiB and the compiler deadline in seconds.
  std::optional<int> materialXVulkanShaderMaxKiB;
  std::optional<int> materialXVulkanCompileTimeoutSec;
  // USD composition: enable arc composition on load; payload policy
  // ("defer" = lazy load on demand, "load" = eager).
  std::optional<bool> composition;
  std::optional<std::string> payloadPolicy;  // "defer" | "load"
  // Vulkan physical device selector: index ("0") or case-insensitive substring
  // of device/driver text ("nvidia", "rtx", "llvmpipe").
  std::optional<std::string> vulkanDevice;
  std::optional<int> subdivisionLevel;
  std::optional<bool> subdivisionAuto;
  std::optional<int> subdivisionAutoMaxLevel;
  std::map<std::string, int> subdivisionPrimLevels;
  // Most-recently-opened scene paths (newest first), persisted across sessions.
  std::vector<std::string> recentScenes;
};

enum class ConfigLoadStatus {
  NotFound,
  Loaded,
  Error,
};

struct ConfigLoadResult {
  ConfigLoadStatus status{ConfigLoadStatus::NotFound};
  std::filesystem::path path;
  StartupConfig config;
  std::vector<std::string> warnings;
  std::string error;
  bool explicitPath{false};
};

ConfigLoadResult LoadStartupConfig(const std::optional<std::string>& explicitPath);

// Default per-user ImGui state path, colocated with lusdview config.json.
std::optional<std::filesystem::path> DefaultImGuiIniPath();

// Persist the recently-opened scene list into the config file at `path`, merging
// into any existing JSON (other keys preserved). Creates parent dirs as needed.
// Returns false (with *err set) on failure.
bool SaveRecentScenes(const std::filesystem::path& path,
                      const std::vector<std::string>& recent, std::string* err);

}  // namespace lusdview
