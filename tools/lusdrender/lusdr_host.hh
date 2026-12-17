// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// lusdrender host API: run the renderer from another executable with
// application hooks, for example asset translators for file formats that
// lightusd does not read itself (link the `lusdrender_obj` CMake target).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "resolver/asset-resolver.hh"

namespace lusdrender {

struct HostHooks {
  /// Adjust the resolver configuration of every stage lusdrender opens
  /// (search paths, AssetResolver translators via `config.translators`).
  std::function<void(lightusd::ResolverConfig &config)> configure_resolver;
};

/// Run lusdrender with command-line arguments, as its main() does.
/// Calls from several threads are serialized (renderer settings are
/// process-wide); each call starts from that call's options.
int Run(int argc, char **argv, const HostHooks &hooks = HostHooks());

/// Hooks of the current Run() (empty when run as plain lusdrender).
const HostHooks &ActiveHostHooks();

/// One view to render: what a viewer shows, as typed values.
struct ViewRequest {
  std::string scene;   ///< USD layer to open
  std::string output;  ///< image path (.png, .exr, ...)
  int width = 0;       ///< pixels; 0 = lusdrender's default
  int height = 0;      ///< pixels; 0 = from the camera aspect
  bool has_time = false;
  double time = 0.0;   ///< time code, when has_time
  /// Scene camera (path or name). Empty: the free camera below, if set.
  std::string camera;
  bool free_camera = false;  ///< use eye/target/up (ignored with `camera`)
  float eye[3] = {0.0f, 0.0f, 0.0f};
  float target[3] = {0.0f, 0.0f, -1.0f};
  float up[3] = {0.0f, 1.0f, 0.0f};
  float fov_deg = 0.0f;       ///< vertical field of view; 0 = auto-fit
  float ortho_height = 0.0f;  ///< > 0: orthographic, this many units tall
  /// Normalized filmback offsets (2 * apertureOffset / aperture).
  float lens_shift[2] = {0.0f, 0.0f};
  bool usdrecord_look = false;          ///< -usdrecordLook
  std::vector<std::string> extra_args;  ///< further lusdrender options
};

/// Render `view` in process. Size, time and camera are applied as typed
/// values (no text round trip); the other options go through the normal
/// argument parser. Returns lusdrender's exit code.
int RenderView(const ViewRequest &view, const HostHooks &hooks = HostHooks());

/// The lusdrender command line equivalent to RenderView(view): running it
/// with the CLI gives the same image. For logs and reproduction.
std::vector<std::string> ViewCommandLine(const ViewRequest &view);

}  // namespace lusdrender
