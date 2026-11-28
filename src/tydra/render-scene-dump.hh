// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Canonical, deterministic JSON serialization of a Tydra RenderScene.
//
// Phase 0 safety-net artifact for the Tydra refactor. The output is stable
// across runs on the same input: object keys are sorted, floats are emitted as
// canonical strings (float/double max_digits10, NaN/Inf preserved as
// "nan"/"inf"/"-inf", signed zero preserved as "-0"), arrays keep order, and
// maps (e.g. *_by_path) are emitted sorted. Nothing is omitted silently;
// non-serializable runtime resources are represented explicitly.
#pragma once

#include <string>

#include "render-data.hh"

namespace lightusd { namespace tydra {

// Schema version of the canonical dump. Bump on any output-shape change.
constexpr int kRenderSceneDumpSchemaVersion = 1;

// Returns canonical JSON (2-space indent, sorted keys, ASCII-only).
std::string DumpRenderScene(const RenderScene& scene);

}} // namespace lightusd::tydra
