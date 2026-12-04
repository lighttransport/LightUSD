// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - registry of PrimSpec string list-op metadata fields.
//
// The AOUSD elective prim fields composed with SdfStringListOp semantics
// (apiSchemas, variantSetNames, clipSets) share one merge rule: a STRONGER
// spec's authored op resolves over the WEAKER effective name list and the
// flattened result is stored as an explicit op (so downstream consumers
// cannot re-apply the local edit). This table gives composition (and any
// future writer/diff enumeration) a single registry instead of bespoke
// per-field blocks.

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

  /// Keep a result combined from non-explicit ops open to weaker opinions. For
  /// fields whose whole effective list comes from list ops.
  bool combines_open_ops;
};

namespace listop_field_detail {

inline StringListOps ApiSchemasNormalizedEdits(const PrimMetadata& meta) {
  if (meta.apiSchemaEdits().open_op) return *meta.apiSchemaEdits().open_op;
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
       ApiSchemasEditsMut, ApiSchemasPostResolve, ApiSchemasPostFill, true},
      {"variantSetNames", VariantSetNamesNormalizedEdits,
       VariantSetNamesLocalNames, VariantSetNamesEditsMut, nullptr, nullptr,
       false},
      {"clipSets", ClipSetsNormalizedEdits, ClipSetsLocalNames,
       ClipSetsEditsMut, nullptr, nullptr, false},
  };
  if (count) *count = sizeof(kFields) / sizeof(kFields[0]);
  return kFields;
}

/// Combine two non-explicit ops into one with the same effect: `stronger`
/// applied after `weaker` (SdfListOp composition).
inline StringListOps CombineStringListOps(const StringListOps& stronger,
                                          const StringListOps& weaker) {
  auto in = [](const std::vector<std::string>& list, const std::string& name) {
    return std::find(list.begin(), list.end(), name) != list.end();
  };
  auto mentioned = [&](const std::string& name) {
    return in(stronger.deleted, name) || in(stronger.prepended, name) ||
           in(stronger.appended, name);
  };
  auto unmentioned = [&](const std::vector<std::string>& list) {
    std::vector<std::string> out;
    for (const std::string& name : list) {
      if (!mentioned(name)) out.push_back(name);
    }
    return out;
  };
  auto join = [](std::vector<std::string> first,
                 const std::vector<std::string>& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
  };
  StringListOps out;
  out.authored = true;
  out.is_explicit = false;
  out.prepended = join(stronger.prepended, unmentioned(weaker.prepended));
  out.appended = join(unmentioned(weaker.appended), stronger.appended);
  out.added = join(unmentioned(weaker.added), stronger.added);
  out.deleted = stronger.deleted;
  for (const std::string& name : weaker.deleted) {
    if (!mentioned(name)) out.deleted.push_back(name);
  }
  out.ordered = stronger.ordered.empty() ? weaker.ordered : stronger.ordered;
  return out;
}

/// Merge one registered string list-op field from a WEAKER `source` spec into
/// the STRONGER `target` (flatten direction, strong-first iteration):
/// - target has an authored op: resolve it over the weaker effective list
///   (source op applied to source storage names, plus target storage names)
///   and store the result as an explicit op.
/// - target has no opinion: fill-absent — copy the weaker authored op.
inline void MergeWeakerStringListOpField(const StringListOpFieldDef& def,
                                         const PrimMetadata& source,
                                         PrimMetadata& target) {
  const StringListOps source_edits = def.normalized_edits(source);
  // Nothing weaker to merge: keep the target's authored representation
  // untouched (avoids converting a lone opinion to explicit form).
  if (!source_edits.authored && def.local_names(source).empty()) return;
  const StringListOps target_edits = def.normalized_edits(target);

  // Names a spec holds only in its storage (no op lists them) act as appended.
  auto with_storage_names = [&](StringListOps op, const PrimMetadata& meta) {
    for (const std::string& name : def.local_names(meta)) {
      bool listed = false;
      for (const auto* list : {&op.prepended, &op.appended, &op.added, &op.deleted}) {
        listed = listed || std::find(list->begin(), list->end(), name) != list->end();
      }
      if (!listed) op.appended.push_back(name);
    }
    op.authored = true;
    return op;
  };

  if (def.combines_open_ops && target_edits.authored &&
      !target_edits.is_explicit &&
      !(source_edits.authored && source_edits.is_explicit)) {
    // Still open: a flattened spec shows the result so far as explicit, and
    // remembers the combined op for the opinions weaker than this one.
    auto combined = std::make_shared<StringListOps>(CombineStringListOps(
        with_storage_names(target_edits, target),
        with_storage_names(source_edits, source)));
    const std::vector<std::string> resolved = ApplyStringListOp(*combined, {});
    StringListOps& dst = def.edits_mut(target);
    dst = StringListOps();
    dst.authored = true;
    dst.is_explicit = true;
    dst.explicit_items = resolved;
    dst.open_op = std::move(combined);
    if (def.post_resolve) def.post_resolve(target, resolved);
  } else if (target_edits.authored) {
    // Weaker effective list: the source's op applied over its own storage
    // names (an unauthored source op passes the names through).
    std::vector<std::string> base =
        ApplyStringListOp(source_edits, def.local_names(source));
    // The target's own storage names are weaker than its op but stronger
    // than the source; append the ones the source didn't provide.
    for (const std::string& name : def.local_names(target)) {
      if (std::find(base.begin(), base.end(), name) == base.end()) {
        base.push_back(name);
      }
    }
    std::vector<std::string> resolved = ApplyStringListOp(target_edits, base);
    StringListOps& dst = def.edits_mut(target);
    dst = StringListOps();
    dst.authored = true;
    dst.is_explicit = true;
    dst.explicit_items = resolved;
    if (def.post_resolve) def.post_resolve(target, resolved);
  } else if (source_edits.authored) {
    StringListOps& dst = def.edits_mut(target);
    dst = source_edits;
    // Copy an already combined source as it is stored (explicit, still open).
    if (def.combines_open_ops && source.apiSchemaEdits().open_op) {
      dst = source.apiSchemaEdits();
    }
    if (def.post_fill) def.post_fill(target, source);
  }
}

}  // namespace lightusd
