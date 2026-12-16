// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Layer stitching (see layer-stitch.hh for the merge rules).

#include "layer-stitch.hh"

#include "composition/composition-internal.hh"
#include "listop-field-table.hh"

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace lightusd {

namespace {

using Strings = std::vector<std::string>;

void EraseAll(Strings* v, const std::string& item) {
  v->erase(std::remove(v->begin(), v->end(), item), v->end());
}

bool Contains(const Strings& v, const std::string& item) {
  return std::find(v.begin(), v.end(), item) != v.end();
}

class Stitcher {
 public:
  explicit Stitcher(StitchReport* report) : report_(report) {}

  bool ok() const { return !failed_; }

  void Warn(const std::string& where, const std::string& what) {
    if (report_) report_->warnings.push_back(where + ": " + what);
  }
  void Error(const std::string& where, const std::string& what) {
    failed_ = true;
    if (report_) report_->errors.push_back(where + ": " + what);
  }

  void StitchLayer(Layer& strong, const Layer& weak, const std::string& label);

 private:
  void StitchLayerMeta(LayerMeta& s, const LayerMeta& w);
  void StitchPrim(PrimSpec& s, const PrimSpec& w);
  void StitchPrimMeta(PrimSpec& s, const PrimSpec& w);
  void StitchArcs(PrimSpec& s, const PrimSpec& w);
  void StitchProperties(PrimSpec& s, const PrimSpec& w);
  void StitchExistingAttribute(PrimSpec& s, const PrimSpec& w,
                               const PropSlot& wslot,
                               const PropSlot& sslot);
  void CopyAttribute(PrimSpec& s, const PrimSpec& w, const PropSlot& wslot);
  void StitchConnections(PrimSpec& s, const PrimSpec& w, PropNameId id,
                         const std::string& where);
  void StitchTimeSamples(PrimSpec& s, const PrimSpec& w, PropNameId id);
  void StitchRelationships(PrimSpec& s, const PrimSpec& w);
  void StitchVariantSets(std::vector<PrimVariantSetData>& s,
                         const std::vector<PrimVariantSetData>& w,
                         const std::string& where);
  void StitchVariant(PrimVariantData& s, const PrimVariantData& w,
                     const std::string& where);
  void MergeDict(Value* s, const Value& w, const std::string& where,
                 const std::string& field);
  void CombineInto(StringListOps* s, const StringListOps& w,
                   const std::string& where, const char* field);
  void CopySubtree(Layer& strong, const Layer& weak, uint32_t weak_index,
                   uint32_t parent_index, std::vector<uint32_t>* added);

  StitchReport* report_;
  bool failed_ = false;
  int depth_ = 0;
};

// ------------------------------------------------------------
// List ops
// ------------------------------------------------------------

StringListOps FromArcListOp(const std::vector<std::string>& inline_items,
                            const ArcListOp* e, bool has_spec) {
  StringListOps out;
  if (e && e->authored) {
    out.authored = true;
    out.is_explicit = e->is_explicit;
    if (e->is_explicit) {
      out.explicit_items = inline_items;
    } else {
      out.added = e->added;
      out.prepended = e->prepended;
      out.appended = e->appended;
      out.deleted = e->deleted;
      out.ordered = e->ordered;
    }
  } else if (!inline_items.empty() || has_spec) {
    // A bare inline list is an implicit explicit list.
    if (!inline_items.empty()) {
      out.authored = true;
      out.is_explicit = true;
      out.explicit_items = inline_items;
    }
  }
  return out;
}

void ToArcListOp(const StringListOps& ops, std::vector<std::string>* inline_items,
                 ArcListOp* e) {
  const bool value_block = e->is_value_block;
  *e = ArcListOp();
  if (!ops.authored) {
    inline_items->clear();
    return;
  }
  e->authored = true;
  e->is_explicit = ops.is_explicit;
  if (ops.is_explicit) {
    *inline_items = ops.explicit_items;
    e->is_value_block = value_block && ops.explicit_items.empty();
    return;
  }
  e->added = ops.added;
  e->prepended = ops.prepended;
  e->appended = ops.appended;
  e->deleted = ops.deleted;
  e->ordered = ops.ordered;
  *inline_items = ApplyStringListOp(ops, {});
}

Strings PathsToStrings(const std::vector<Path>* paths) {
  Strings out;
  if (paths) {
    out.reserve(paths->size());
    for (const Path& p : *paths) out.push_back(p.str());
  }
  return out;
}

std::vector<Path> StringsToPaths(const Strings& items) {
  std::vector<Path> out;
  out.reserve(items.size());
  for (const std::string& s : items) out.emplace_back(s);
  return out;
}

void Stitcher::CombineInto(StringListOps* s, const StringListOps& w,
                           const std::string& where, const char* field) {
  StringListOps out;
  if (!CombineStringListOps(*s, w, &out)) {
    Warn(where, std::string(field) +
                    ": `add`/`reorder` (or stacked) list ops cannot be "
                    "combined; the stronger list op is kept");
  }
  *s = std::move(out);
}

// ------------------------------------------------------------
// Dictionaries
// ------------------------------------------------------------

void Stitcher::MergeDict(Value* s, const Value& w, const std::string& where,
                         const std::string& field) {
  if (!w.is_dictionary()) {
    if (!w.is_empty() && !s->is_dictionary() && s->is_empty()) *s = w;
    return;
  }
  if (!s->is_dictionary()) {
    if (!s->is_empty()) {
      Warn(where, field + " is not a dictionary in the stronger layer; "
                          "the weaker dictionary is shadowed");
      return;
    }
    *s = w;
    return;
  }
  std::vector<std::string> conflicts;
  MergeWeakerDictionaryValue(s, w, &conflicts, field + ".");
  for (const std::string& key : conflicts) {
    Warn(where, "dictionary type conflict at `" + key +
                    "`; the stronger value is kept");
  }
}

// ------------------------------------------------------------
// Layer metadata
// ------------------------------------------------------------

void Stitcher::StitchLayerMeta(LayerMeta& s, const LayerMeta& w) {
  s.FillAbsentStageMetaFrom(w);
  if (!s.hasOwnedSubLayers_set && w.hasOwnedSubLayers_set) {
    s.hasOwnedSubLayers = w.hasOwnedSubLayers;
    s.hasOwnedSubLayers_set = true;
  }
  if (!s.autoPlay_set && w.autoPlay_set) {
    s.autoPlay = w.autoPlay;
    s.autoPlay_set = true;
  }
  if (!s.relocates_set && (w.relocates_set || !w.relocates.empty())) {
    s.relocates = w.relocates;
    s.relocates_set = true;
  } else if (!w.relocates.empty() && s.relocates != w.relocates) {
    Warn("layer", "relocates differ; the stronger layer's relocates win");
  }
  if (w.customLayerData_set || w.customLayerData.is_dictionary()) {
    MergeDict(&s.customLayerData, w.customLayerData, "layer",
              "customLayerData");
    s.customLayerData_set = s.customLayerData_set || w.customLayerData_set;
  }
  if (w.expressionVariables_set || w.expressionVariables.is_dictionary()) {
    MergeDict(&s.expressionVariables, w.expressionVariables, "layer",
              "expressionVariables");
    s.expressionVariables_set =
        s.expressionVariables_set || w.expressionVariables_set;
  }
  if (w.subLayers_set || !w.subLayers.empty()) {
    for (size_t i = 0; i < w.subLayers.size(); ++i) {
      if (Contains(s.subLayers, w.subLayers[i])) continue;
      // Pad offsets so the appended entry keeps its own offset.
      const bool has_offset = i < w.subLayerOffsets.size();
      if (has_offset || s.subLayerOffsets.size() == s.subLayers.size()) {
        s.subLayerOffsets.resize(s.subLayers.size(), {0.0, 1.0});
        s.subLayerOffsets.push_back(has_offset ? w.subLayerOffsets[i]
                                               : std::make_pair(0.0, 1.0));
      }
      s.subLayers.push_back(w.subLayers[i]);
    }
    s.subLayers_set = true;
  }
  if (w.imported_assets) {
    if (!s.imported_assets) {
      s.imported_assets = w.imported_assets;
    } else if (s.imported_assets != w.imported_assets) {
      auto merged = std::make_shared<ImportedAssets>(*s.imported_assets);
      for (const auto& kv : w.imported_assets->by_identifier) {
        merged->by_identifier.insert(kv);
      }
      s.imported_assets = std::move(merged);
    }
  }
}

// ------------------------------------------------------------
// Prims
// ------------------------------------------------------------

void Stitcher::CopySubtree(Layer& strong, const Layer& weak,
                           uint32_t weak_index, uint32_t parent_index,
                           std::vector<uint32_t>* added) {
  // Iterative: deep namespaces must not exhaust the stack.
  struct Item {
    uint32_t weak_index;
    uint32_t parent_index;
  };
  std::vector<Item> work{{weak_index, parent_index}};
  while (!work.empty()) {
    const Item item = work.back();
    work.pop_back();
    const PrimSpec* src = weak.prim(item.weak_index);
    if (!src) continue;
    PrimSpec copy = src->Clone();
    copy.clear_child_indices();
    const uint32_t idx = strong.add_prim(std::move(copy));
    if (item.parent_index == UINT32_MAX) strong.add_root(idx);
    else strong.set_parent(idx, item.parent_index);
    added->push_back(idx);
    const auto& kids = src->child_indices();
    for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
      work.push_back({*it, idx});
    }
  }
}

void Stitcher::StitchLayer(Layer& strong, const Layer& weak,
                           const std::string& label) {
  if (++depth_ > 64) {
    Error(label, "variant content nesting too deep");
    --depth_;
    return;
  }
  StitchLayerMeta(strong.meta(), weak.meta());
  strong.build_path_index();

  // Breadth-first over weak's namespace so a parent exists in strong before
  // its children are visited. (weak index, strong parent index or MAX)
  struct Item {
    uint32_t weak_index;
    uint32_t strong_parent;
  };
  std::vector<Item> queue;
  for (uint32_t r : weak.root_indices()) queue.push_back({r, UINT32_MAX});
  std::vector<uint32_t> added;
  for (size_t q = 0; q < queue.size(); ++q) {
    const Item item = queue[q];
    const PrimSpec* w = weak.prim(item.weak_index);
    if (!w) continue;
    const std::string path = w->path().str();
    const uint32_t sidx = strong.index_at_path(path);
    if (sidx == UINT32_MAX) {
      CopySubtree(strong, weak, item.weak_index, item.strong_parent, &added);
      continue;
    }
    StitchPrim(*strong.prim(sidx), *w);
    for (uint32_t c : w->child_indices()) queue.push_back({c, sidx});
  }
  if (!added.empty()) strong.build_path_index();
  --depth_;
}

void Stitcher::StitchPrim(PrimSpec& s, const PrimSpec& w) {
  if (s.specifier() == PrimSpecifier::Over &&
      w.specifier() != PrimSpecifier::Over) {
    s.set_specifier(w.specifier());
  }
  if (s.type_name().empty() && !w.type_name().empty()) {
    s.set_type_name(w.type_name());
  }
  StitchPrimMeta(s, w);
  StitchProperties(s, w);
  StitchRelationships(s, w);
}

void Stitcher::StitchArcs(PrimSpec& s, const PrimSpec& w) {
  const std::string where = s.path().str();
  const ArcListOps* we = w.meta().arc_edits();
  struct Field {
    const char* name;
    LazyStringList PrimMetadata::*list;
    ArcListOp ArcListOps::*edit;
  };
  static const Field kFields[] = {
      {"references", &PrimMetadata::references, &ArcListOps::references},
      {"payload", &PrimMetadata::payloads, &ArcListOps::payloads},
      {"inherits", &PrimMetadata::inherits, &ArcListOps::inherits},
      {"specializes", &PrimMetadata::specializes, &ArcListOps::specializes},
  };
  for (const Field& f : kFields) {
    const LazyStringList& wl = w.meta().*f.list;
    const ArcListOp* wop = we ? &(we->*f.edit) : nullptr;
    StringListOps wops = FromArcListOp(wl.get(), wop, false);
    if (!wops.authored) continue;
    const ArcListOps* se = s.meta().arc_edits();
    StringListOps sops = FromArcListOp((s.meta().*f.list).get(),
                                       se ? &(se->*f.edit) : nullptr, false);
    CombineInto(&sops, wops, where, f.name);
    ArcListOp& edit = s.meta().ensure_arc_edits().*f.edit;
    if (wop && wop->is_value_block && !edit.authored) edit.is_value_block = true;
    std::vector<std::string> items;
    ToArcListOp(sops, &items, &edit);
    (s.meta().*f.list) = std::move(items);
  }
}

void Stitcher::StitchPrimMeta(PrimSpec& s, const PrimSpec& w) {
  const std::string where = s.path().str();
  const PrimMetadata& wm = w.meta();
  PrimMetadata& sm = s.meta();
  const PrimMetadata& csm = sm;  // const view: no ext allocation on reads

  if (wm.active_authored && !sm.active_authored) {
    sm.active = wm.active;
    sm.active_authored = true;
  }
  if (wm.hidden_authored && !sm.hidden_authored) {
    sm.hidden = wm.hidden;
    sm.hidden_authored = true;
  }
  if ((wm.instanceable_authored || wm.instanceable) &&
      !sm.instanceable_authored && !sm.instanceable) {
    sm.instanceable = wm.instanceable;
    sm.instanceable_authored = true;
  }
  if (!wm.has_ext() && wm.variantSelection.empty()) {
    StitchArcs(s, w);
    return;
  }
  if ((wm.doc_authored() || !wm.doc().empty()) && !csm.doc_authored() &&
      csm.doc().empty()) {
    sm.doc() = wm.doc();
    sm.set_doc_authored();
  }
  if ((wm.comment_authored() || !wm.comment().empty()) &&
      !csm.comment_authored() && csm.comment().empty()) {
    sm.comment() = wm.comment();
    sm.set_comment_authored();
  }
  if ((wm.kindAuthored() || !wm.kind().empty()) && !csm.kindAuthored() &&
      csm.kind().empty()) {
    sm.kind() = wm.kind();
    sm.setKindAuthored();
  }
  if (!wm.permission().empty() && csm.permission().empty()) {
    sm.permission() = wm.permission();
  }
  if ((wm.displayNameAuthored() || !wm.displayName().empty()) &&
      !csm.displayNameAuthored() && csm.displayName().empty()) {
    sm.displayName() = wm.displayName();
    sm.setDisplayNameAuthored();
  }
  if (!csm.primOrderAuthored() &&
      (wm.primOrderAuthored() || !wm.primOrder().empty())) {
    sm.editPrimOrder() = wm.primOrder();
    sm.setPrimOrderAuthored();
  }
  if (!csm.propertyOrderAuthored() &&
      (wm.propertyOrderAuthored() || !wm.propertyOrder().empty())) {
    sm.editPropertyOrder() = wm.propertyOrder();
    sm.setPropertyOrderAuthored();
  }
  if (!csm.displayGroupOrderAuthored() &&
      (wm.displayGroupOrderAuthored() || !wm.displayGroupOrder().empty())) {
    sm.editDisplayGroupOrder() = wm.displayGroupOrder();
    sm.setDisplayGroupOrderAuthored();
  }
  if (!csm.relocatesAuthored() &&
      (wm.relocatesAuthored() || !wm.relocates().empty())) {
    sm.relocates() = wm.relocates();
    sm.setRelocatesAuthored();
  }
  if (sm.variantSelection.empty() && !wm.variantSelection.empty()) {
    sm.variantSelection = wm.variantSelection;
  }
  if (!wm.variantSelections().empty() || wm.variantSelectionsAuthored()) {
    auto& sels = sm.variantSelections();
    for (const auto& sel : wm.variantSelections()) {
      const bool have = std::any_of(sels.begin(), sels.end(),
          [&](const auto& t) { return t.first == sel.first; });
      if (!have) sels.push_back(sel);
    }
    sm.setVariantSelectionsAuthored();
  }

  // Dictionary metadata.
  struct DictField {
    const char* name;
    const Value& (PrimMetadata::*get)() const;
    Value& (PrimMetadata::*mut)();
    bool (PrimMetadata::*authored)() const;
    void (PrimMetadata::*set_authored)(bool);
  };
  static const DictField kDicts[] = {
      {"customData", &PrimMetadata::customData, &PrimMetadata::customData,
       &PrimMetadata::customDataAuthored, &PrimMetadata::setCustomDataAuthored},
      {"assetInfo", &PrimMetadata::assetInfo, &PrimMetadata::assetInfo,
       &PrimMetadata::assetInfoAuthored, &PrimMetadata::setAssetInfoAuthored},
      {"sdrMetadata", &PrimMetadata::sdrMetadata, &PrimMetadata::sdrMetadata,
       &PrimMetadata::sdrMetadataAuthored,
       &PrimMetadata::setSdrMetadataAuthored},
      {"clips", &PrimMetadata::clips, &PrimMetadata::clips,
       &PrimMetadata::clipsAuthored, &PrimMetadata::setClipsAuthored},
  };
  for (const DictField& f : kDicts) {
    const Value& wv = (wm.*f.get)();
    if (!wv.is_dictionary() && !(wm.*f.authored)()) continue;
    MergeDict(&(sm.*f.mut)(), wv, where, f.name);
    if ((wm.*f.authored)()) (sm.*f.set_authored)(true);
  }

  if (!wm.unknownMeta().empty()) {
    MergeWeakerRawFields(&sm.unknownMeta(), wm.unknownMeta());
  }
  if (!wm.unknownFields().empty()) {
    MergeWeakerExtensionFields(&sm.unknownFields(), wm.unknownFields());
  }

  // String list-op fields (apiSchemas / variantSetNames / clipSets).
  {
    size_t count = 0;
    const StringListOpFieldDef* fields = GetStringListOpFieldTable(&count);
    for (size_t i = 0; i < count; ++i) {
      const StringListOpFieldDef& def = fields[i];
      StringListOps wops = def.normalized_edits(wm);
      if (!wops.authored) continue;
      StringListOps sops = def.normalized_edits(csm);
      CombineInto(&sops, wops, where, def.name);
      def.edits_mut(sm) = sops;
      if (std::string(def.name) == "apiSchemas") {
        sm.apiSchemas() = ApplyStringListOp(sops, {});
        sm.setApiSchemasAuthored();
        sm.apiSchemasQualifier().clear();
      }
    }
  }

  if (!wm.variantSets().empty()) {
    StitchVariantSets(sm.variantSets(), wm.variantSets(), where);
  }
  StitchArcs(s, w);
}

// ------------------------------------------------------------
// Variants
// ------------------------------------------------------------

void Stitcher::StitchVariantSets(std::vector<PrimVariantSetData>& s,
                                 const std::vector<PrimVariantSetData>& w,
                                 const std::string& where) {
  for (const PrimVariantSetData& wset : w) {
    auto it = std::find_if(s.begin(), s.end(), [&](const PrimVariantSetData& x) {
      return x.name == wset.name;
    });
    if (it == s.end()) {
      s.push_back(wset);
      continue;
    }
    if (it->selected.empty()) it->selected = wset.selected;
    for (const PrimVariantData& wvar : wset.variants) {
      auto vit = std::find_if(it->variants.begin(), it->variants.end(),
                              [&](const PrimVariantData& x) {
                                return x.name == wvar.name;
                              });
      if (vit == it->variants.end()) {
        it->variants.push_back(wvar);
        continue;
      }
      StitchVariant(*vit, wvar,
                    where + "{" + wset.name + "=" + wvar.name + "}");
    }
  }
}

void Stitcher::StitchVariant(PrimVariantData& s, const PrimVariantData& w,
                             const std::string& where) {
  if (w.active_authored && !s.active_authored) {
    s.active = w.active;
    s.active_authored = true;
  }
  if (w.hidden_authored && !s.hidden_authored) {
    s.hidden = w.hidden;
    s.hidden_authored = true;
  }
  if (s.doc.empty()) s.doc = w.doc;
  if (s.kind.empty()) s.kind = w.kind;
  for (const VariantProperty& wp : w.properties) {
    auto it = std::find_if(s.properties.begin(), s.properties.end(),
                           [&](const VariantProperty& p) {
                             return p.name == wp.name;
                           });
    if (it == s.properties.end()) {
      if (s.relationships.count(wp.name)) {
        Warn(where, "property `" + wp.name +
                        "` is a relationship in the stronger variant");
        continue;
      }
      s.properties.push_back(wp);
    } else if (it->value.is_empty() && !wp.value.is_empty()) {
      it->value = wp.value;
    }
  }
  for (const auto& rel : w.relationships) {
    if (s.relationships.count(rel.first)) continue;
    if (std::any_of(s.properties.begin(), s.properties.end(),
                    [&](const VariantProperty& p) { return p.name == rel.first; })) {
      Warn(where, "relationship `" + rel.first +
                      "` is an attribute in the stronger variant");
      continue;
    }
    s.relationships[rel.first] = rel.second;
    auto fit = w.relationshipFlags.find(rel.first);
    if (fit != w.relationshipFlags.end()) {
      s.relationshipFlags[rel.first] = fit->second;
    }
  }
  for (const std::string& name : w.authoredPropertyNames) {
    if (!Contains(s.authoredPropertyNames, name)) {
      s.authoredPropertyNames.push_back(name);
    }
  }
  // Variant arcs are stored as plain (explicit) lists.
  auto arc = [&](Strings* sl, const Strings& wl, const char* name) {
    if (wl.empty()) return;
    if (sl->empty()) {
      *sl = wl;
    } else if (*sl != wl) {
      Warn(where, std::string(name) +
                      " differ; the stronger variant's explicit list wins");
    }
  };
  arc(&s.references, w.references, "references");
  arc(&s.payloads, w.payloads, "payload");
  arc(&s.inherits, w.inherits, "inherits");
  arc(&s.specializes, w.specializes, "specializes");
  for (const auto& sel : w.variantSelections) {
    if (std::none_of(s.variantSelections.begin(), s.variantSelections.end(),
                     [&](const auto& t) { return t.first == sel.first; })) {
      s.variantSelections.push_back(sel);
    }
  }
  if (w.variantSetNameEdits.authored) {
    CombineInto(&s.variantSetNameEdits, w.variantSetNameEdits, where,
                "variantSetNames");
  }
  if (!w.variantSets.empty()) StitchVariantSets(s.variantSets, w.variantSets, where);
  MergeWeakerRawFields(&s.unknownMeta, w.unknownMeta);
  MergeWeakerExtensionFields(&s.unknownFields, w.unknownFields);
  if (w.content) {
    if (!s.content) {
      s.content = w.content;
    } else {
      // The content layer may be shared with other holders (copies of this
      // variant); never mutate it in place.
      auto merged = std::make_shared<Layer>(s.content->Clone());
      StitchLayer(*merged, *w.content, where);
      s.content = std::move(merged);
    }
  }
}

// ------------------------------------------------------------
// Properties
// ------------------------------------------------------------

void Stitcher::StitchTimeSamples(PrimSpec& s, const PrimSpec& w,
                                 PropNameId id) {
  const auto* wsamples = w.time_samples(id);
  if (!wsamples || wsamples->empty()) return;
  std::vector<double> strong_times;
  if (const auto* ss = s.time_samples(id)) {
    for (const auto& t : *ss) strong_times.push_back(t.first);
  }
  for (const auto& [time, offset] : *wsamples) {
    if (std::binary_search(strong_times.begin(), strong_times.end(), time)) {
      continue;  // strong wins on equal time
    }
    if (const Value* v = w.time_sample_value(offset)) {
      s.add_time_sample(id, time, *v);
    }
  }
  s.mark_property_time_sampled(id);
}

void Stitcher::StitchConnections(PrimSpec& s, const PrimSpec& w,
                                 PropNameId id, const std::string& where) {
  if (w.connection_opinion_stack(id) || s.connection_opinion_stack(id)) {
    Error(where, "connection opinion stack (composed data) cannot be stitched");
    return;
  }
  const std::vector<Path>* wc = w.connection(id);
  const ArcListOp* we = w.connection_edit(id);
  if (!wc && !(we && we->authored)) return;
  Strings witems = PathsToStrings(wc);
  StringListOps wops = FromArcListOp(witems, we, false);
  if (!wops.authored) {
    // `.connect = None` / declared connection with no list op: an explicit
    // empty opinion.
    wops.authored = true;
    wops.is_explicit = true;
  }
  const std::vector<Path>* sc = s.connection(id);
  const ArcListOp* se = s.connection_edit(id);
  StringListOps sops;
  if (sc || (se && se->authored)) {
    sops = FromArcListOp(PathsToStrings(sc), se, false);
    if (!sops.authored) {
      sops.authored = true;
      sops.is_explicit = true;
    }
  }
  CombineInto(&sops, wops, where, "connectionPaths");
  ArcListOp edit = se ? *se : ArcListOp();
  Strings items;
  ToArcListOp(sops, &items, &edit);
  s.set_connection_targets(id, StringsToPaths(items));
  s.ensure_connection_edit(id) = edit;
}

void Stitcher::CopyAttribute(PrimSpec& s, const PrimSpec& w,
                             const PropSlot& slot) {
  const PropNameId id = slot.name_id;
  const uint16_t flags = slot.flags & static_cast<uint16_t>(~(
      PropSlot::kFlagTimeSampled | PropSlot::kFlagConnection));
  if (const Value* v = w.property_value(id)) {
    s.add_property(id, *v, flags);
  } else {
    s.add_property_slot(id, static_cast<TypeId>(slot.value_type), flags);
  }
  if (slot.type_name_id != PropSlot::kNoTypeName) {
    s.set_property_type_name(id, TypeNameId{slot.type_name_id});
  } else if (const std::string* tn = w.property_type_name(id)) {
    s.set_property_type_name(id, *tn);
  }
  if (const PropMeta* pm = w.property_meta(id)) {
    PropMeta copy = *pm;
    s.set_property_meta(id, std::move(copy));
  }
  if (const std::string* spline = w.spline_source(id)) {
    s.set_spline_source(id, *spline);
  }
  if (const std::string* raw = w.raw_default_source(id)) {
    s.set_raw_default_source(id, *raw);
  }
  if (const ArrayEditData* edit = w.array_edit(id)) s.set_array_edit(id, *edit);
  if (slot.flags & PropSlot::kFlagTimeSampled) s.mark_property_time_sampled(id);
}

void Stitcher::StitchExistingAttribute(PrimSpec& s, const PrimSpec& w,
                                       const PropSlot& wslot,
                                       const PropSlot& sslot) {
  const PropNameId id = wslot.name_id;
  const bool strong_has_default = sslot.value_offset != UINT32_MAX ||
                                  s.raw_default_source(id) ||
                                  s.array_edit(id);
  if (!strong_has_default) {
    if (const Value* v = w.property_value(id)) {
      s.fill_property_value_if_absent(id, *v);
    }
    if (const std::string* raw = w.raw_default_source(id)) {
      s.set_raw_default_source(id, *raw);
    }
    if (const ArrayEditData* edit = w.array_edit(id)) {
      s.set_array_edit(id, *edit);
    }
  }
  if (!s.spline_source(id)) {
    if (const std::string* spline = w.spline_source(id)) {
      s.set_spline_source(id, *spline);
    }
  }
  if (!s.property_type_name(id)) {
    if (wslot.type_name_id != PropSlot::kNoTypeName) {
      s.set_property_type_name(id, TypeNameId{wslot.type_name_id});
    } else if (const std::string* tn = w.property_type_name(id)) {
      s.set_property_type_name(id, *tn);
    }
  }
  if (const PropMeta* wpm = w.property_meta(id)) {
    if (!s.property_meta(id)) {
      PropMeta copy = *wpm;
      s.set_property_meta(id, std::move(copy));
    } else {
      MergeWeakerPropMeta(&s.ensure_property_meta(id), *wpm);
    }
  }
}

void Stitcher::StitchProperties(PrimSpec& s, const PrimSpec& w) {
  const std::string where = s.path().str();
  PropNameTable& names = GetPropNameTable();
  for (const PropSlot& wslot : w.properties().slots()) {
    const PropNameId id = wslot.name_id;
    const std::string name(names.get(id));
    const PropSlot* sslot = s.property(id);
    if (wslot.is_relationship()) {
      // Declared relationship slot; targets merge in StitchRelationships.
      if (sslot && !sslot->is_relationship()) {
        Warn(where + "." + name,
             "relationship over a stronger attribute; the attribute is kept");
      } else if (!sslot && !s.relationship(name)) {
        s.add_property_slot(id, static_cast<TypeId>(wslot.value_type),
                            wslot.flags);
        if (const PropMeta* pm = w.property_meta(id)) {
          PropMeta copy = *pm;
          s.set_property_meta(id, std::move(copy));
        }
      }
      continue;
    }
    if ((sslot && sslot->is_relationship()) ||
        (!sslot && (s.relationship(name) ||
                    s.relationship_edits().count(name)))) {
      Warn(where + "." + name,
           "attribute over a stronger relationship; the relationship is kept");
      continue;
    }
    if (!sslot) {
      CopyAttribute(s, w, wslot);
    } else {
      StitchExistingAttribute(s, w, wslot, *sslot);
    }
    StitchTimeSamples(s, w, id);
    StitchConnections(s, w, id, where + "." + name);
  }
  // Time samples / connections of properties without a weak slot (should not
  // happen for parsed layers, but never drop them).
  for (PropNameId id : w.time_sampled_properties()) {
    if (w.property(id)) continue;
    StitchTimeSamples(s, w, id);
  }
}

void Stitcher::StitchRelationships(PrimSpec& s, const PrimSpec& w) {
  if (!w.has_relationship_data()) return;
  const std::string prim_path = s.path().str();
  for (const std::string& name : w.relationship_names()) {
    const std::string where = prim_path + "." + name;
    const PropNameId id = GetPropNameTable().find(name);
    const PropSlot* sslot = id.is_valid() ? s.property(id) : nullptr;
    if (sslot && !sslot->is_relationship()) {
      Warn(where, "relationship over a stronger attribute; the attribute is kept");
      continue;
    }
    if (w.relationship_opinion_stack(name) ||
        s.relationship_opinion_stack(name)) {
      Error(where, "relationship opinion stack (composed data) cannot be stitched");
      continue;
    }
    const auto& wedits = w.relationship_edits();
    auto wit = wedits.find(name);
    const ArcListOp* we = wit == wedits.end() ? nullptr : &wit->second;
    StringListOps wops =
        FromArcListOp(PathsToStrings(w.relationship(name)), we, true);

    const bool strong_has = s.relationship(name) ||
                            s.relationship_edits().count(name) || sslot;
    const auto& sedits = s.relationship_edits();
    auto sit = sedits.find(name);
    const ArcListOp* se = sit == sedits.end() ? nullptr : &sit->second;
    StringListOps sops =
        FromArcListOp(PathsToStrings(s.relationship(name)), se, strong_has);
    if (!strong_has) {
      s.set_relationship_flags(name, w.relationship_flags(name));
      if (const PropMeta* pm = w.property_meta(name)) {
        PropMeta copy = *pm;
        s.set_property_meta(name, std::move(copy));
      }
    } else if (const PropMeta* wpm = w.property_meta(name)) {
      if (!s.property_meta(name)) {
        PropMeta copy = *wpm;
        s.set_property_meta(name, std::move(copy));
      } else {
        MergeWeakerPropMeta(&s.ensure_property_meta(name), *wpm);
      }
    }
    CombineInto(&sops, wops, where, "targetPaths");
    ArcListOp edit = se ? *se : ArcListOp();
    if (!se && we) edit.is_value_block = we->is_value_block;
    Strings items;
    if (sops.authored) {
      ToArcListOp(sops, &items, &edit);
      s.set_relationship_targets(name, StringsToPaths(items));
      s.ensure_relationship_edit(name) = edit;
    } else if (!s.relationship(name)) {
      s.set_relationship_targets(name, {});  // declared-only
    }
  }
}

}  // namespace

bool CombineStringListOps(const StringListOps& s, const StringListOps& w,
                          StringListOps* out) {
  if (!s.authored) { *out = w; return true; }
  if (!w.authored || s.is_explicit) { *out = s; return true; }
  if (s.open_ops || w.open_ops) { *out = s; return false; }
  if (w.is_explicit) {
    StringListOps r;
    r.authored = true;
    r.is_explicit = true;
    r.explicit_items = ApplyStringListOp(s, w.explicit_items);
    *out = std::move(r);
    return true;
  }
  if (!s.added.empty() || !s.ordered.empty() || !w.added.empty() ||
      !w.ordered.empty()) {
    *out = s;
    return false;
  }
  StringListOps r;
  r.authored = true;
  r.is_explicit = false;
  r.prepended = w.prepended;
  r.appended = w.appended;
  r.deleted = w.deleted;
  auto remove_everywhere = [&](const std::string& item) {
    EraseAll(&r.prepended, item);
    EraseAll(&r.appended, item);
    EraseAll(&r.deleted, item);
  };
  for (const std::string& d : s.deleted) {
    EraseAll(&r.prepended, d);
    EraseAll(&r.appended, d);
    if (!Contains(r.deleted, d)) r.deleted.push_back(d);
  }
  for (const std::string& p : s.prepended) remove_everywhere(p);
  for (const std::string& a : s.appended) remove_everywhere(a);
  r.prepended.insert(r.prepended.begin(), s.prepended.begin(),
                     s.prepended.end());
  r.appended.insert(r.appended.end(), s.appended.begin(), s.appended.end());
  *out = std::move(r);
  return true;
}

bool StitchLayers(Layer& strong, const Layer& weak, StitchReport* report) {
  Stitcher stitcher(report);
  stitcher.StitchLayer(strong, weak, "layer");
  return stitcher.ok();
}

}  // namespace lightusd
