// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - Layer stitching (UsdUtilsStitchLayers parity)
//
// StitchLayers(strong, weak) merges every spec of `weak` into `strong` in
// place. It is a SPEC-level merge, not composition: no arc is followed, list
// ops stay list ops, and nothing is resolved against other layers. Rules
// (verified against pxr UsdUtilsStitchLayers 26.x where noted):
//
// Prims
//  - A prim missing in `strong` is copied from `weak` with its whole subtree
//    (appended after strong's own children / root prims, weak order kept).
//  - Specifier: strong wins, except strong `over` + weak `def`/`class` takes
//    the weak specifier (pxr parity). typeName: strong wins when non-empty.
//  - Scalar prim metadata (active, hidden, instanceable, kind, doc, comment,
//    displayName, permission, primOrder, propertyOrder, displayGroupOrder,
//    relocates, variant selection string): strong wins when authored, else
//    weak. `variants` selections: per set name, strong wins.
//  - Dictionary metadata (customData, assetInfo, sdrMetadata, clips):
//    recursive dictionary merge, strong wins per key. A key that is a
//    dictionary on one side and a scalar on the other is a conflict warning.
//  - Unknown / extension metadata fields: strong wins per field name.
// List ops (references, payload, inherits, specializes, apiSchemas,
// variantSetNames, clipSets, relationship targets, attribute connections)
//  combine like pxr SdfListOp::ApplyOperations(strong over weak):
//  - either side unauthored -> the other side;
//  - strong explicit -> strong;
//  - weak explicit -> explicit list = strong's edits applied to weak's items;
//  - both prepend/append/delete -> one combined op: start from weak's
//    sublists, every item strong deletes / prepends / appends is first
//    removed from all weak sublists, then strong deletes are added to the
//    delete list, strong prepends go in front of the prepend list and strong
//    appends at the end of the append list;
//  - `add` / `reorder` items on either side (non-explicit) cannot be
//    combined (pxr returns no result as well): strong is kept and a warning
//    is reported.
// Properties
//  - Attribute default value (incl. sparse array edits / raw unsupported
//    defaults / spline text): strong wins when authored, else weak.
//  - Time samples: union; strong wins on equal time.
//  - Declared type name, variability, custom: strong wins.
//  - Property metadata: per-field fill-absent, dictionaries merged.
//  - A weak relationship over a strong attribute of the same name (or the
//    reverse) is a spec-type conflict: strong is kept and a warning reported.
// Variant sets
//  - Sets and variants missing in strong are copied. Shared variants merge
//    recursively: inline properties / relationships by name (strong wins),
//    arcs and scalar fields strong-if-present, nested sets recursively, and
//    the variant content sub-layer with StitchLayers itself. Crate-loaded
//    variant holder prims (`/P/{set=v}`) are ordinary prims and merge by path.
// Layer metadata
//  - Scalar fields: strong wins when authored (`*_set`), else weak.
//  - customLayerData / expressionVariables: dictionary merge.
//  - subLayers: weak entries missing in strong are appended with their layer
//    offsets. NOTE: pxr StitchLayers keeps strong's subLayers unchanged; this
//    deliberately differs so a squash can keep the remaining stack.
//  - relocates, rootPrimOrder: strong wins when authored, else weak.
//
// Opinion stacks left by composition (relationship / connection opinion
// stacks) are not authored layer data; their presence is reported as an
// error because a flattened layer is not a valid stitch input.
#pragma once

#include "layer.hh"

#include <string>
#include <vector>

namespace lightusd {

struct StitchReport {
  /// Merged with a documented loss or precedence choice the caller may care
  /// about (list ops that cannot be combined, dictionary type conflicts,
  /// spec-type conflicts). Strong's opinion was kept.
  std::vector<std::string> warnings;
  /// Data that could not be merged at all. `strong` is still structurally
  /// valid but incomplete for the reported spec.
  std::vector<std::string> errors;
};

/// Merge `weak` into `strong` (strong opinions win). Returns false when any
/// error was reported (strong is still usable; see report->errors).
bool StitchLayers(Layer& strong, const Layer& weak,
                  StitchReport* report = nullptr);

/// The list-op combination rule above, on the shared string list-op form.
/// Returns false (leaving *out = strong) when the ops cannot be combined.
bool CombineStringListOps(const StringListOps& strong,
                          const StringListOps& weak, StringListOps* out);

}  // namespace lightusd
