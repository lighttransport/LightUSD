// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - registry of PrimSpec string list-op metadata fields.
//
// Shared strong-to-weak composition for string list-op prim metadata.
// Flattened values are explicit, but a sequence of non-explicit edits must
// remain open to weaker opinions until an authored explicit list is reached.

#pragma once

#include "prim-spec.hh"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace lightusd {

struct StringListOpFieldDef {
  const char* name;

  /// The field's authored list-op, NORMALIZED: fields that can carry an
  /// authored opinion outside StringListOps (apiSchemas' legacy
  /// qualifier + applied vector) are converted to an equivalent edit.
  /// `authored == false` means the spec has no mergeable op for this field.
  StringListOps (*normalized_edits)(const PrimMetadata& meta);

  /// Names implied by the field's backing storage on this spec (the applied
  /// apiSchemas vector, clips dictionary keys, variantSets declarations).
  /// These join the weaker base list before a stronger op resolves over it.
  std::vector<std::string> (*local_names)(const PrimMetadata& meta);

  StringListOps& (*edits_mut)(PrimMetadata& meta);

  /// Field-specific post steps (null when unneeded). `post_resolve` runs
  /// after a stronger op resolved over the weaker list (apiSchemas: publish
  /// the resolved vector + clear the legacy qualifier); `post_fill` runs
  /// after fill-absent copied a weaker authored op (apiSchemas: copy the
  /// applied vector + qualifier).
  void (*post_resolve)(PrimMetadata& target,
                       const std::vector<std::string>& resolved);
  void (*post_fill)(PrimMetadata& target, const PrimMetadata& source);
};

namespace listop_field_detail {

inline StringListOps ApiSchemasNormalizedEdits(const PrimMetadata& meta) {
  if (meta.apiSchemaEdits().authored) return meta.apiSchemaEdits();
  StringListOps edits;
  const std::string& qualifier = meta.apiSchemasQualifier();
  // A BARE authored list (empty qualifier) is an EXPLICIT op (pxr round-trips
  // bare authoring as explicit): it replaces weaker opinions outright.
  if (qualifier.empty()) {
    if (meta.apiSchemasAuthored() || !meta.apiSchemas().empty()) {
      edits.authored = true;
      edits.is_explicit = true;
      edits.explicit_items = meta.apiSchemas();
    }
  } else if (qualifier == "prepend") {
    edits.authored = true;
    edits.is_explicit = false;
    edits.prepended = meta.apiSchemas();
  } else if (qualifier == "append") {
    edits.authored = true;
    edits.is_explicit = false;
    edits.appended = meta.apiSchemas();
  } else if (qualifier == "delete") {
    edits.authored = true;
    edits.is_explicit = false;
    edits.deleted = meta.apiSchemas();
  }
  return edits;
}

inline std::vector<std::string> ApiSchemasLocalNames(const PrimMetadata& meta) {
  return meta.apiSchemas();
}

inline StringListOps& ApiSchemasEditsMut(PrimMetadata& meta) {
  return meta.apiSchemaEdits();
}

inline void ApiSchemasPostResolve(PrimMetadata& target,
                                  const std::vector<std::string>& resolved) {
  target.apiSchemas() = resolved;
  target.setApiSchemasAuthored();
  target.apiSchemasQualifier().clear();
}

inline void ApiSchemasPostFill(PrimMetadata& target,
                               const PrimMetadata& source) {
  if (target.apiSchemas().empty()) {
    target.apiSchemas() = source.apiSchemas();
    target.setApiSchemasAuthored();
    if (target.apiSchemasQualifier().empty()) {
      target.apiSchemasQualifier() = source.apiSchemasQualifier();
    }
  }
}

inline StringListOps VariantSetNamesNormalizedEdits(
    const PrimMetadata& meta) {
  return meta.variantSetNameEdits().authored ? meta.variantSetNameEdits()
                                             : StringListOps();
}

inline std::vector<std::string> VariantSetNamesLocalNames(
    const PrimMetadata& meta) {
  std::vector<std::string> names;
  for (const PrimVariantSetData& vs : meta.variantSets()) {
    if (std::find(names.begin(), names.end(), vs.name) == names.end()) {
      names.push_back(vs.name);
    }
  }
  return names;
}

inline StringListOps& VariantSetNamesEditsMut(PrimMetadata& meta) {
  return meta.variantSetNameEdits();
}

inline StringListOps ClipSetsNormalizedEdits(const PrimMetadata& meta) {
  return meta.clipSetEdits().authored ? meta.clipSetEdits()
                                      : StringListOps();
}

inline std::vector<std::string> ClipSetsLocalNames(const PrimMetadata& meta) {
  std::vector<std::string> names;
  if (auto d = meta.clips().as_dictionary()) {
    for (const auto& entry : d->entries()) names.push_back(entry.first);
  }
  // Dictionary storage order is not strength order; name order is the
  // deterministic weaker baseline (see ParseValueClipSets).
  std::sort(names.begin(), names.end());
  return names;
}

inline StringListOps& ClipSetsEditsMut(PrimMetadata& meta) {
  return meta.clipSetEdits();
}

}  // namespace listop_field_detail

inline const StringListOpFieldDef* GetStringListOpFieldTable(size_t* count) {
  using namespace listop_field_detail;
  static const StringListOpFieldDef kFields[] = {
      {"apiSchemas", ApiSchemasNormalizedEdits, ApiSchemasLocalNames,
       ApiSchemasEditsMut, ApiSchemasPostResolve, ApiSchemasPostFill},
      {"variantSetNames", VariantSetNamesNormalizedEdits,
       VariantSetNamesLocalNames, VariantSetNamesEditsMut, nullptr, nullptr},
      {"clipSets", ClipSetsNormalizedEdits, ClipSetsLocalNames,
       ClipSetsEditsMut, nullptr, nullptr},
  };
  if (count) *count = sizeof(kFields) / sizeof(kFields[0]);
  return kFields;
}

/// Merge a weaker opinion into a prim accumulated in strong-first order.
inline void MergeWeakerStringListOpField(const StringListOpFieldDef& def,
                                         const PrimMetadata& source,
                                         PrimMetadata& target) {
  const StringListOps source_edits = def.normalized_edits(source);
  const auto source_names = def.local_names(source);
  if (!source_edits.authored && source_names.empty()) return;
  const StringListOps target_edits = def.normalized_edits(target);
  const auto target_names = def.local_names(target);
  if (!target_edits.authored && !source_edits.authored) return;
  if (target_edits.is_explicit && !target_edits.open_ops) {
    if (def.post_resolve) def.post_resolve(target, target_edits.explicit_items);
    return;
  }
  if (!target_edits.authored && target_names.empty()) {
    def.edits_mut(target) = source_edits;
    if (def.post_fill) def.post_fill(target, source);
    return;
  }

  // Keep separate edits in strength order. In particular, a reorder or an
  // add can depend on positions established by weaker opinions, so merging
  // their individual operation vectors is not equivalent to applying them.
  std::vector<StringListOps> opinions;
  auto append_opinions = [&](StringListOps edits,
                             const std::vector<std::string>& names) {
    if (edits.open_ops) {
      opinions.insert(opinions.end(), edits.open_ops->begin(), edits.open_ops->end());
      return;
    }
    if (!edits.is_explicit) {
      for (const std::string& name : names) {
        const auto contains = [&](const std::vector<std::string>& list) {
          return std::find(list.begin(), list.end(), name) != list.end();
        };
        if (!contains(edits.prepended) && !contains(edits.appended) &&
            !contains(edits.deleted) && !contains(edits.added))
          edits.added.push_back(name);
      }
    }
    edits.authored = true;
    opinions.push_back(std::move(edits));
  };
  append_opinions(target_edits, target_names);
  append_opinions(source_edits, source_names);
  std::vector<std::string> resolved;
  for (auto it = opinions.rbegin(); it != opinions.rend(); ++it)
    resolved = ApplyStringListOp(*it, resolved);

  StringListOps& dst = def.edits_mut(target);
  dst = StringListOps();
  dst.authored = true;
  dst.is_explicit = true;
  dst.explicit_items = resolved;
  if (!opinions.back().is_explicit)
    dst.open_ops = std::make_shared<std::vector<StringListOps>>(std::move(opinions));
  if (def.post_resolve) def.post_resolve(target, resolved);
}

}  // namespace lightusd
