// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// lusdrender host API: run the renderer from another executable with
// application hooks, for example asset translators for file formats that
// lightusd does not read itself (link the `lusdrender_obj` CMake target).
#pragma once

#include <functional>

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

}  // namespace lusdrender
