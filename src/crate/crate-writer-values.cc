// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "crate-writer-internal.hh"

namespace lightusd {

uint64_t CrateWriter::Impl::StorePathListOp(const std::vector<std::string>& targets) {
  std::vector<uint32_t> idxs;
  idxs.reserve(targets.size());
  for (const auto& t : targets) {
    if (t.empty()) continue;  // skip target-less marker
    idxs.push_back(InternPath(t));
  }
  const uint8_t header = 0x03;  // IsExplicit (0x01) | HasExplicitItems (0x02)
  uint64_t count = idxs.size();
  size_t items_bytes = 0;
  size_t blob_size = 0;
  if (!safe::mul(count, size_t(4), &items_bytes) ||
      !safe::add(size_t(9), items_bytes, &blob_size)) {
    WSetError("PathListOp payload size overflow");
    return 0;
  }
  std::vector<uint8_t> blob(blob_size);
  blob[0] = header;
  std::memcpy(blob.data() + 1, &count, 8);
  for (size_t i = 0; i < idxs.size(); ++i) {
    std::memcpy(blob.data() + 9 + i * 4, &idxs[i], 4);
  }
  DataBlock block;
  block.type = TypeId::Invalid;
  block.data = std::move(blob);
  return InternBlock(std::move(block), kBlobPathListOp);
}

uint64_t CrateWriter::Impl::StoreVariantSelectionMap(
      const std::vector<std::pair<std::string, std::string>>& sels) {
  uint64_t count = sels.size();
  size_t items_bytes = 0;
  size_t blob_size = 0;
  if (!safe::mul(count, size_t(8), &items_bytes) ||
      !safe::add(size_t(8), items_bytes, &blob_size)) {
    WSetError("VariantSelectionMap payload size overflow");
    return 0;
  }
  std::vector<uint8_t> blob(blob_size);
  std::memcpy(blob.data(), &count, 8);
  for (size_t i = 0; i < sels.size(); ++i) {
    uint32_t k = InternString(sels[i].first);
    uint32_t v = InternString(sels[i].second);
    std::memcpy(blob.data() + 8 + i * 8, &k, 4);
    std::memcpy(blob.data() + 8 + i * 8 + 4, &v, 4);
  }
  DataBlock block;
  block.type = TypeId::Invalid;
  block.data = std::move(blob);
  return InternBlock(std::move(block), kBlobVarSel);
}

uint64_t CrateWriter::Impl::StoreReferenceListOp(const std::vector<std::string>& arcs,
                                bool is_payload, const ArcListOp* edits) {
  std::vector<uint8_t> blob;
  std::vector<size_t> embedded_reps;
  auto put_bytes = [&](const void* d, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(d);
    blob.insert(blob.end(), b, b + n);
  };
  auto put_items = [&](const std::vector<std::string>& items) {
    uint64_t count = items.size();
    put_bytes(&count, 8);
    for (const std::string& arc : items) {
      EncodeArcItem(arc, is_payload, put_bytes, &blob, &embedded_reps);
    }
  };
  // Authored non-explicit list-op edits round-trip natively via pxr's
  // sublist header bits; a bare/explicit list is one explicit run.
  if (edits && edits->authored && !edits->is_explicit) {
    uint8_t bits = 0;
    if (!edits->added.empty()) bits |= 0x04;
    if (!edits->prepended.empty()) bits |= 0x20;
    if (!edits->appended.empty()) bits |= 0x40;
    if (!edits->deleted.empty()) bits |= 0x08;
    if (!edits->ordered.empty()) bits |= 0x10;
    blob.push_back(bits);
    // Run order matches the reader: added, prepended, appended, deleted,
    // ordered.
    if (!edits->added.empty()) put_items(edits->added);
    if (!edits->prepended.empty()) put_items(edits->prepended);
    if (!edits->appended.empty()) put_items(edits->appended);
    if (!edits->deleted.empty()) put_items(edits->deleted);
    if (!edits->ordered.empty()) put_items(edits->ordered);
    DataBlock block;
    block.type = TypeId::Invalid;
    block.data = std::move(blob);
    block.embedded_value_rep_offsets = std::move(embedded_reps);
    const uint8_t bl_tag = is_payload ? kBlobPayloadItems : kBlobRefItems;
    return block.embedded_value_rep_offsets.empty()
               ? InternBlock(std::move(block), bl_tag)
               : PushValueBlock(std::move(block), bl_tag);
  }
  if (arcs.empty()) {
    // Explicit-clear (`references = None`): pxr's form is IsExplicit with
    // NO items sublist. Writing 0x03 + a zero-item run made the re-read
    // look like a no-opinion listop and dropped the clear.
    blob.push_back(0x01);  // IsExplicit only
  } else {
    blob.push_back(0x03);  // IsExplicit | HasExplicitItems
    put_items(arcs);
  }
  DataBlock block;
  block.type = TypeId::Invalid;
  block.data = std::move(blob);
  block.embedded_value_rep_offsets = std::move(embedded_reps);
  const uint8_t bl_tag = is_payload ? kBlobPayloadItems : kBlobRefItems;
  return block.embedded_value_rep_offsets.empty()
             ? InternBlock(std::move(block), bl_tag)
             : PushValueBlock(std::move(block), bl_tag);
}

uint64_t CrateWriter::Impl::StorePathArcListOp(const std::vector<std::string>& arcs,
                              const ArcListOp* edits) {
  auto strip = [](const std::vector<std::string>& in) {
    std::vector<std::string> out;
    out.reserve(in.size());
    for (const std::string& a : in) {
      size_t ps = a.find('<');
      size_t pe = a.rfind('>');
      if (ps != std::string::npos && pe != std::string::npos && pe > ps) {
        out.push_back(a.substr(ps + 1, pe - ps - 1));
      } else if (!a.empty()) {
        out.push_back(a);
      }
    }
    return out;
  };
  std::vector<uint8_t> blob;
  auto put_run = [&](const std::vector<std::string>& paths) {
    uint64_t n = paths.size();
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&n);
    blob.insert(blob.end(), b, b + 8);
    for (const std::string& path : paths) {
      uint32_t idx = InternPath(path);
      const uint8_t* ib = reinterpret_cast<const uint8_t*>(&idx);
      blob.insert(blob.end(), ib, ib + 4);
    }
  };
  if (edits && edits->authored && !edits->is_explicit) {
    std::vector<std::string> pre = strip(edits->prepended);
    std::vector<std::string> add = strip(edits->added);
    std::vector<std::string> app = strip(edits->appended);
    std::vector<std::string> del = strip(edits->deleted);
    std::vector<std::string> ord = strip(edits->ordered);
    uint8_t bits = 0;
    if (!add.empty()) bits |= 0x04;
    if (!pre.empty()) bits |= 0x20;
    if (!app.empty()) bits |= 0x40;
    if (!del.empty()) bits |= 0x08;
    if (!ord.empty()) bits |= 0x10;
    blob.push_back(bits);
    if (!add.empty()) put_run(add);
    if (!pre.empty()) put_run(pre);
    if (!app.empty()) put_run(app);
    if (!del.empty()) put_run(del);
    if (!ord.empty()) put_run(ord);
  } else {
    std::vector<std::string> items = strip(arcs);
    if (items.empty()) {
      blob.push_back(0x01);  // explicit-clear: IsExplicit, no items (pxr form)
    } else {
      blob.push_back(0x03);  // IsExplicit | HasExplicitItems
      put_run(items);
    }
  }
  DataBlock block;
  block.type = TypeId::Invalid;
  block.data = std::move(blob);
  return InternBlock(std::move(block), kBlobPathListOp);
}

CrateField CrateWriter::Impl::MakeStringListOpField(const std::string& field_name,
                                   const std::vector<std::string>& names) {
  std::vector<uint8_t> raw(9 + names.size() * 4);
  raw[0] = 0x03;  // IsExplicit | HasExplicitItems
  uint64_t cnt = names.size();
  std::memcpy(raw.data() + 1, &cnt, 8);
  for (size_t i = 0; i < names.size(); ++i) {
    uint32_t idx = InternString(names[i]);
    std::memcpy(raw.data() + 9 + i * 4, &idx, 4);
  }
  uint64_t data_idx = InternBlock({TypeId::Invalid, std::move(raw)},
                                  kBlobStringListOp);
  CrateField f;
  f.token_index.value = InternToken(field_name);
  f.value_rep =
      ValueRep::Make(CrateTypeId::StringListOp, data_idx, false, false);
  return f;
}

CrateField CrateWriter::Impl::MakeStringListOpField(const std::string& field_name,
                                   const StringListOps& edits) {
  std::vector<uint8_t> raw;
  raw.reserve(1 + 5 * 8 +
              4 * (edits.explicit_items.size() + edits.added.size() +
                   edits.prepended.size() + edits.appended.size() +
                   edits.deleted.size() + edits.ordered.size()));
  uint8_t bits = 0;
  if (edits.is_explicit) {
    bits = edits.explicit_items.empty() ? 0x01 : 0x03;
  } else {
    if (!edits.added.empty()) bits |= 0x04;
    if (!edits.deleted.empty()) bits |= 0x08;
    if (!edits.ordered.empty()) bits |= 0x10;
    if (!edits.prepended.empty()) bits |= 0x20;
    if (!edits.appended.empty()) bits |= 0x40;
  }
  raw.push_back(bits);
  auto put_run = [&](const std::vector<std::string>& items) {
    const size_t base = raw.size();
    raw.resize(base + 8 + items.size() * 4);
    const uint64_t count = items.size();
    std::memcpy(raw.data() + base, &count, 8);
    for (size_t i = 0; i < items.size(); ++i) {
      const uint32_t idx = InternString(items[i]);
      std::memcpy(raw.data() + base + 8 + i * 4, &idx, 4);
    }
  };
  if (edits.is_explicit) {
    if (!edits.explicit_items.empty()) put_run(edits.explicit_items);
  } else {
    if (!edits.added.empty()) put_run(edits.added);
    if (!edits.prepended.empty()) put_run(edits.prepended);
    if (!edits.appended.empty()) put_run(edits.appended);
    if (!edits.deleted.empty()) put_run(edits.deleted);
    if (!edits.ordered.empty()) put_run(edits.ordered);
  }
  const uint64_t data_idx =
      InternBlock({TypeId::Invalid, std::move(raw)}, kBlobStringListOp);
  CrateField field;
  field.token_index.value = InternToken(field_name);
  field.value_rep =
      ValueRep::Make(CrateTypeId::StringListOp, data_idx, false, false);
  return field;
}

CrateField CrateWriter::Impl::MakeTokenListOpField(const std::string& field_name,
                                  const StringListOps& edits) {
  std::vector<uint8_t> raw;
  raw.reserve(1 + 5 * 8 +
              4 * (edits.explicit_items.size() + edits.added.size() +
                   edits.prepended.size() + edits.appended.size() +
                   edits.deleted.size() + edits.ordered.size()));
  uint8_t bits = 0;
  if (edits.is_explicit) {
    bits = edits.explicit_items.empty() ? 0x01 : 0x03;
  } else {
    if (!edits.added.empty()) bits |= 0x04;
    if (!edits.deleted.empty()) bits |= 0x08;
    if (!edits.ordered.empty()) bits |= 0x10;
    if (!edits.prepended.empty()) bits |= 0x20;
    if (!edits.appended.empty()) bits |= 0x40;
  }
  raw.push_back(bits);
  auto put_run = [&](const std::vector<std::string>& items) {
    const size_t base = raw.size();
    raw.resize(base + 8 + items.size() * 4);
    const uint64_t count = items.size();
    std::memcpy(raw.data() + base, &count, 8);
    for (size_t i = 0; i < items.size(); ++i) {
      const uint32_t idx = InternToken(items[i]);
      std::memcpy(raw.data() + base + 8 + i * 4, &idx, 4);
    }
  };
  if (edits.is_explicit) {
    if (!edits.explicit_items.empty()) put_run(edits.explicit_items);
  } else {
    if (!edits.added.empty()) put_run(edits.added);
    if (!edits.prepended.empty()) put_run(edits.prepended);
    if (!edits.appended.empty()) put_run(edits.appended);
    if (!edits.deleted.empty()) put_run(edits.deleted);
    if (!edits.ordered.empty()) put_run(edits.ordered);
  }
  const uint64_t data_idx =
      InternBlock({TypeId::Invalid, std::move(raw)}, kBlobTokenListOp);
  CrateField field;
  field.token_index.value = InternToken(field_name);
  field.value_rep =
      ValueRep::Make(CrateTypeId::TokenListOp, data_idx, false, false);
  return field;
}

CrateField CrateWriter::Impl::MakeStringVectorField(const std::string& field_name,
                                   const std::vector<std::string>& items) {
  std::vector<uint8_t> raw(8 + items.size() * 4);
  uint64_t cnt = items.size();
  std::memcpy(raw.data(), &cnt, 8);
  for (size_t i = 0; i < items.size(); ++i) {
    uint32_t idx = InternString(items[i]);
    std::memcpy(raw.data() + 8 + i * 4, &idx, 4);
  }
  uint64_t data_idx = InternBlock({TypeId::Invalid, std::move(raw)},
                                  kBlobStringVec);
  CrateField f;
  f.token_index.value = InternToken(field_name);
  f.value_rep =
      ValueRep::Make(CrateTypeId::StringVector, data_idx, false, false);
  return f;
}

CrateField CrateWriter::Impl::MakeTokenVectorFieldFromTokens(uint32_t field_token,
                                            const std::vector<uint32_t>& toks) {
  const size_t n = toks.size();
  std::vector<uint8_t> raw(8 + n * 4);
  const uint64_t cnt = n;
  std::memcpy(raw.data(), &cnt, 8);
  if (n) std::memcpy(raw.data() + 8, toks.data(), n * 4);
  const uint64_t data_idx = InternBlock({TypeId::Invalid, std::move(raw)},
                                        kBlobTokenVec);
  CrateField f;
  f.token_index.value = field_token;
  f.value_rep = ValueRep::Make(CrateTypeId::TokenVector, data_idx, false, false);
  return f;
}

CrateField CrateWriter::Impl::MakeTokenVectorField(const std::string& field_name,
                                  const std::vector<std::string>& names) {
  size_t n = names.size();
  std::vector<uint8_t> raw(8 + n * 4);
  uint64_t cnt = n;
  std::memcpy(raw.data(), &cnt, 8);
  for (size_t i = 0; i < n; ++i) {
    uint32_t tok = InternToken(names[i]);
    std::memcpy(raw.data() + 8 + i * 4, &tok, 4);
  }
  uint64_t data_idx = InternBlock({TypeId::Invalid, std::move(raw)},
                                  kBlobTokenVec);
  CrateField f;
  f.token_index.value = InternToken(field_name);
  f.value_rep = ValueRep::Make(CrateTypeId::TokenVector, data_idx, false, false);
  return f;
}

std::string CrateWriter::Impl::AttrTypeName(const PrimSpec& prim, PropNameId prop_id,
                           const Value* val, uint16_t slot_flags) {
  if (const std::string* tn = prim.property_type_name(prop_id)) {
    if (!tn->empty()) return *tn;
  }
  TypeId tid = val ? val->type_id() : static_cast<TypeId>(TypeId::Invalid);
  const char* base = GetTypeName(tid);
  std::string name = base ? base : "token";
  const bool is_array = (slot_flags & PropSlot::kFlagArray) ||
                        (val && val->is_array());
  if (is_array) name += "[]";
  return name;
}

uint32_t CrateWriter::Impl::TypeNameToken(const PrimSpec& prim, const PropSlot& slot,
                         const Value* val) {
  if (slot.type_name_id != PropSlot::kNoTypeName) {
    const size_t id = slot.type_name_id;
    if (WorkerCtx* w = WorkerTLS()) {  // chunk-local cache
      if (id >= w->decl_type_cache.size())
        w->decl_type_cache.resize(id + 1, UINT32_MAX);
      uint32_t& token = w->decl_type_cache[id];
      if (token != UINT32_MAX) return token;
      const std::string& tn =
          GetTypeNameTable().get(TypeNameId{slot.type_name_id});
      if (!tn.empty()) {
        token = InternToken(tn);
        return token;
      }
      return TypeNameToken(prim, slot.name_id, val, slot.flags);
    }
    if (id >= declared_type_token_cache_.size())
      declared_type_token_cache_.resize(id + 1, UINT32_MAX);
    uint32_t& token = declared_type_token_cache_[id];
    if (token != UINT32_MAX) return token;
    const std::string& tn =
        GetTypeNameTable().get(TypeNameId{slot.type_name_id});
    if (!tn.empty()) {
      token = InternToken(tn);
      return token;
    }
  }
  return TypeNameToken(prim, slot.name_id, val, slot.flags);
}

uint32_t CrateWriter::Impl::TypeNameToken(const PrimSpec& prim, PropNameId prop_id,
                         const Value* val, uint16_t slot_flags) {
  if (const std::string* tn = prim.property_type_name(prop_id)) {
    if (!tn->empty()) return InternToken(*tn);
  }
  const TypeId tid = val ? val->type_id() : TypeId::Invalid;
  const size_t type = static_cast<size_t>(tid);
  // Keep the existing fallback for an unrecognized API-authored type.
  if (type >= static_cast<size_t>(TypeId::Count))
    return InternToken(AttrTypeName(prim, prop_id, val, slot_flags));
  if (WorkerCtx* w = WorkerTLS()) {  // chunk-local cache
    const bool array =
        (slot_flags & PropSlot::kFlagArray) || (val && val->is_array());
    if (w->type_cache.empty())
      w->type_cache.assign(2 * static_cast<size_t>(TypeId::Count),
                           UINT32_MAX);
    uint32_t& token = w->type_cache[type * 2 + (array ? 1u : 0u)];
    if (token == UINT32_MAX)
      token = InternToken(AttrTypeName(prim, prop_id, val, slot_flags));
    return token;
  }
  if (type_name_token_cache_.empty())
    type_name_token_cache_.assign(2 * static_cast<size_t>(TypeId::Count), UINT32_MAX);
  const bool array = (slot_flags & PropSlot::kFlagArray) || (val && val->is_array());
  uint32_t& token = type_name_token_cache_[type * 2 + (array ? 1u : 0u)];
  if (token == UINT32_MAX)
    token = InternToken(AttrTypeName(prim, prop_id, val, slot_flags));
  return token;
}

bool CrateWriter::Impl::BuildSplineField(const std::string& prop_path,
                        const std::string& type_name,
                        const std::string& spline_text, CrateField* out) {
  SplineData sd;
  std::string serr;
  if (!ParseSplineText(spline_text, &sd, &serr)) {
    if (options_.strict_aousd_conformance) {
      WSetError("Cannot encode malformed spline " + prop_path + ": " + serr);
    }
    return false;
  }
  std::string base = type_name;
  if (base.size() >= 2 && base.compare(base.size() - 2, 2, "[]") == 0) {
    base.resize(base.size() - 2);
  }
  sd.value_desc = (base == "float") ? 2 : (base == "half") ? 3 : 1;

  std::vector<uint8_t> blob;
  if (!EncodeSplineBinary(sd, &blob, &serr)) {
    if (options_.strict_aousd_conformance) {
      WSetError("Cannot encode spline " + prop_path + ": " + serr);
    }
    return false;
  }
  std::vector<uint8_t> raw(8 + blob.size(), 0);
  uint64_t blob_size = blob.size();
  std::memcpy(raw.data(), &blob_size, 8);
  if (!blob.empty()) std::memcpy(raw.data() + 8, blob.data(), blob.size());

  auto append = [&](const void* bytes, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(bytes);
    raw.insert(raw.end(), p, p + size);
  };
  struct KnotDict {
    double time;
    Value value;
  };
  std::vector<KnotDict> custom;
  for (const SplineKnot& knot : sd.knots) {
    if (knot.custom_data_source.empty()) continue;
    const std::string wrapper =
        "#usda 1.0\ndef Scope \"P\" { int x (customData = " +
        knot.custom_data_source + ") = 0 }\n";
    AsciiParser parser;
    if (!parser.Parse(wrapper.data(), wrapper.size())) {
      if (options_.strict_aousd_conformance) {
        WSetError("Cannot encode spline knot customData for " +
                        prop_path);
      }
      return false;
    }
    Stage parsed = parser.TakeStage();
    const Layer* layer = parsed.GetRootLayer();
    const PrimSpec* prim = layer ? layer->prim_at_path("/P") : nullptr;
    const PropMeta* meta = prim ? prim->property_meta("x") : nullptr;
    if (!meta || !meta->customData.is_dictionary()) {
      if (options_.strict_aousd_conformance) {
        WSetError("Spline knot customData is not a dictionary for " +
                        prop_path);
      }
      return false;
    }
    custom.push_back({knot.time, meta->customData});
  }

  const uint64_t custom_count = custom.size();
  append(&custom_count, 8);
  DataBlock spline_block;
  spline_block.type = TypeId::Invalid;
  for (const KnotDict& item : custom) {
    append(&item.time, 8);
    auto dict = item.value.as_dictionary();
    const uint64_t entry_count = dict ? dict->entries().size() : 0;
    append(&entry_count, 8);
    if (!dict) continue;
    for (const auto& entry : dict->entries()) {
      const uint32_t key = InternString(entry.first);
      const int64_t recursive_offset = 8;
      const ValueRep rep = EncodeValue(entry.second);
      append(&key, 4);
      append(&recursive_offset, 8);
      spline_block.embedded_value_rep_offsets.push_back(raw.size());
      const uint64_t rep_raw = rep.raw();
      append(&rep_raw, 8);
    }
  }
  spline_block.data = std::move(raw);
  const uint64_t data_idx = PushValueBlock(std::move(spline_block),
                                           kBlobSpline);

  // A version-2 blob (tangent algorithms) needs crate 0.13.0; version 1
  // needs 0.12.0.
  const int need = (SplineBinaryVersion(sd) >= 2) ? 13 : 12;
  WRequireMinor(static_cast<uint8_t>(need));

  out->token_index.value = InternToken("spline");
  out->value_rep = ValueRep::Make(CrateTypeId::Spline, data_idx, false, false);
  return true;
}

CrateField CrateWriter::Impl::BuildTimeSamplesField(const PrimSpec& prim, PropNameId prop_id) {
  auto* samples = prim.time_samples(prop_id);
  uint64_t num_samples = samples ? samples->size() : 0;

  size_t times_bytes = 0;
  size_t times_total = 0;
  if (!safe::mul(num_samples, size_t(8), &times_bytes) ||
      !safe::add(size_t(8), times_bytes, &times_total)) {
    WSetError("timeSamples times payload size overflow");
    return CrateField{};
  }
  std::vector<uint8_t> times_data(times_total);
  std::memcpy(times_data.data(), &num_samples, 8);
  size_t ti = 0;
  if (samples) {
    for (const auto& kv : *samples) {
      double t = kv.first;
      std::memcpy(times_data.data() + 8 + ti * 8, &t, 8);
      ti++;
    }
  }
  uint64_t times_block_idx = InternBlock({TypeId::Double, std::move(times_data)});

  std::vector<ValueRep> sample_reps(num_samples);
  ti = 0;
  if (samples) {
    for (const auto& kv : *samples) {
      const Value* ts_val = prim.time_sample_value(kv.second);
      sample_reps[ti] = ts_val
          ? EncodeValue(*ts_val)
          : ValueRep::Make(CrateTypeId::ValueBlock, 0, false, true);
      if (sample_reps[ti].type_id() == CrateTypeId::Invalid) {
        // Unencodable sample: degrade to a block rather than a type-enum-0
        // rep that makes pxr reject the layer.
        sample_reps[ti] = ValueRep::Make(CrateTypeId::ValueBlock, 0, false, true);
      }
      ti++;
    }
  }

  size_t reps_bytes = 0;
  size_t header_size = 0;
  if (!safe::mul(num_samples, size_t(8), &reps_bytes) ||
      !safe::add(size_t(32), reps_bytes, &header_size)) {
    WSetError("timeSamples header payload size overflow");
    return CrateField{};
  }
  std::vector<uint8_t> header_data(header_size, 0);
  size_t hp = 0;
  int64_t fwd1 = 8;
  std::memcpy(header_data.data() + hp, &fwd1, 8); hp += 8;
  uint64_t times_rep_raw =
      ValueRep::Make(CrateTypeId::Double, times_block_idx, true, false).raw();
  std::memcpy(header_data.data() + hp, &times_rep_raw, 8); hp += 8;
  int64_t fwd2 = 8;
  std::memcpy(header_data.data() + hp, &fwd2, 8); hp += 8;
  std::memcpy(header_data.data() + hp, &num_samples, 8); hp += 8;
  for (size_t si = 0; si < num_samples; si++) {
    uint64_t vr = sample_reps[si].raw();
    std::memcpy(header_data.data() + hp, &vr, 8); hp += 8;
  }
  // Header embeds the times rep + per-sample reps built above: staged block
  // indices get relocated by _PatchTimeSamplesBlock; streamed blocks already
  // carry their absolute offsets.
  uint64_t header_idx = PushValueBlock({TypeId::Invalid, std::move(header_data)},
                                       kBlobTimeSamples);

  CrateField ts_field;
  ts_field.token_index.value = FieldToken(kTokTimeSamples);
  ts_field.value_rep =
      ValueRep::Make(CrateTypeId::TimeSamples, header_idx, false, false);
  return ts_field;
}

void CrateWriter::Impl::EmitPropMetaFields(const PropMeta& pm, std::vector<CrateField>& flds) {
  auto tok_field = [&](const char* name, const std::string& v) {
    CrateField f;
    f.token_index.value = InternToken(name);
    f.value_rep =
        ValueRep::Make(CrateTypeId::Token, InternToken(v), false, true);
    flds.push_back(f);
  };
  auto str_field = [&](const char* name, const std::string& v) {
    CrateField f;
    f.token_index.value = InternToken(name);
    f.value_rep =
        ValueRep::Make(CrateTypeId::String, InternString(v), false, true);
    flds.push_back(f);
  };
  auto int_field = [&](const char* name, int32_t v) {
    CrateField f;
    f.token_index.value = InternToken(name);
    f.value_rep = ValueRep::Make(
        CrateTypeId::Int, static_cast<uint64_t>(static_cast<uint32_t>(v)),
        false, true);
    flds.push_back(f);
  };
  auto dict_field = [&](const char* name, const Value& v) {
    if (!v.is_dictionary()) return;
    CrateField f;
    f.token_index.value = InternToken(name);
    f.value_rep = EncodeValue(v);
    flds.push_back(f);
  };

  if (pm.authored & PropMeta::kInterpolation)
    tok_field("interpolation", pm.interpolation);
  if (pm.authored & PropMeta::kColorSpace)
    tok_field("colorSpace", pm.colorSpace);
  if (pm.authored & PropMeta::kRenderType)
    tok_field("renderType", pm.renderType);
  if (pm.authored & PropMeta::kConnectability)
    tok_field("connectability", pm.connectability);
  if (pm.authored & PropMeta::kOutputName)
    tok_field("outputName", pm.outputName);
  if (pm.authored & PropMeta::kBindMaterialAs)
    tok_field("bindMaterialAs", pm.bindMaterialAs);
  if (pm.authored & PropMeta::kKind) tok_field("kind", pm.kind);
  if (pm.authored & PropMeta::kPermission) {
    flds.push_back(CrateField{});
    flds.back().token_index.value = InternToken("permission");
    flds.back().value_rep = ValueRep::Make(
        CrateTypeId::Permission, pm.permission == "private" ? 1 : 0, false, true);
  }
  if (pm.authored & PropMeta::kDisplayName)
    str_field("displayName", pm.displayName);
  if (pm.authored & PropMeta::kDisplayGroup)
    str_field("displayGroup", pm.displayGroup);
  if (pm.authored & PropMeta::kDoc) str_field("documentation", pm.doc);
  if (pm.authored & PropMeta::kComment) str_field("comment", pm.comment);
  if (pm.authored & PropMeta::kElementSize)
    int_field("elementSize", pm.elementSize);
  if (pm.authored & PropMeta::kUnauthoredIdx)
    int_field("unauthoredValuesIndex", pm.unauthoredValuesIndex);
  if (pm.authored & PropMeta::kWeight) {
    CrateField f;
    f.token_index.value = InternToken("weight");
    f.value_rep = EncodeValue(Value(pm.weight));
    flds.push_back(f);
  }
  if (pm.authored & PropMeta::kHidden) {
    CrateField f;
    f.token_index.value = InternToken("hidden");
    f.value_rep = ValueRep::Make(CrateTypeId::Bool, pm.hidden ? 1 : 0,
                                 false, true);
    flds.push_back(f);
  }
  if (pm.authored & PropMeta::kAllowedTokens) {
    // pxr's schema type is VtTokenArray (a Token rep with the array bit),
    // NOT TokenVector — pxr eagerly unpacks a TokenVector to a held type
    // its typed metadata APIs cannot extract, and even fails to re-read
    // its own usda print of it.
    CrateField f;
    f.token_index.value = InternToken("allowedTokens");
    f.value_rep = EncodeValue(Value::MakeTokenArray(pm.allowedTokens));
    flds.push_back(f);
  }
  if (pm.authored & PropMeta::kCustomData) dict_field("customData", pm.customData);
  if (pm.authored & PropMeta::kAssetInfo) dict_field("assetInfo", pm.assetInfo);
  if (pm.authored & PropMeta::kSdrMetadata) dict_field("sdrMetadata", pm.sdrMetadata);
  for (const auto& raw : pm.unknownMeta) {
    // Preserve unknown USDA metadata as an interoperable unregistered
    // value, rather than silently dropping it during crate conversion.
    if (std::any_of(pm.unknownFields.begin(), pm.unknownFields.end(),
                    [&](const DecodedExtensionField& field) {
                      return field.name == raw.first;
                    })) continue;
    CrateField f;
    f.token_index.value = InternToken(raw.first);
    f.value_rep = EncodeUnregisteredValue(raw.second);
    flds.push_back(f);
  }
  for (const auto& field : pm.unknownFields) {
    CrateField f;
    f.token_index.value = InternToken(field.name);
    f.value_rep = EncodeExtensionField(field);
    if (f.value_rep.type_id() == CrateTypeId::Invalid) {
      if (options_.strict_aousd_conformance && result_.error.empty()) {
        WSetError("Cannot encode extension property field '" +
                        field.name + "'");
      }
      continue;
    }
    flds.push_back(f);
  }
}

CrateWriter::Impl::EmittedProps CrateWriter::Impl::EmitPrimProperties(const PrimSpec& prim, std::string_view stable_base) {
  EmittedProps out;
  PropNameTable& name_table = GetPropNameTable();
  const std::string& base = prim.path().str();
  // Emitted attribute names, by interned id (one id per name). A finalized
  // index is sorted by name, so a duplicate id is adjacent to its first
  // occurrence and the set is only needed for an unsorted index.
  const auto& slots = prim.properties().slots();
  const bool slots_sorted = prim.properties().is_sorted();
  std::unordered_set<uint32_t> emitted;
  uint32_t prev_emitted_id = UINT32_MAX;
  auto was_emitted = [&](PropNameId id) -> bool {
    if (slots_sorted) return prim.properties().find(id) != nullptr;
    return emitted.count(id.id) != 0;
  };
  // Property spec paths: (prim path, property name) views interned
  // directly; the concatenated text is only built for irregular prim paths.
  const bool clean_prop_paths = PropPathSplitsCleanly(base);
  const uint64_t base_hash = clean_prop_paths ? HashStem(base) : 0;
  auto prop_path_index = [&](std::string_view stable_name) -> uint32_t {
    if (clean_prop_paths && !stable_name.empty() &&
        stable_name.find('/') == std::string_view::npos) {
      return InternPropPath(stable_base, base_hash, stable_name);
    }
    return InternPath(base + "." + std::string(stable_name));
  };
  // EmitPropertySpec copies each field into the writer's own storage, so
  // reuse this scratch vector instead of allocating one for every property.
  std::vector<CrateField> flds;

  for (size_t si = 0; si < slots.size(); ++si) {
    const PropSlot& slot = slots[si];
    const std::string_view prop_name = name_table.get(slot.name_id);
    // Defense against duplicate slots for one property (the parser now
    // upserts, but crate-read or API-built layers could still carry them):
    // two Attribute specs with the same path make pxr reject the layer.
    if (slots_sorted ? slot.name_id.id == prev_emitted_id
                     : emitted.count(slot.name_id.id) != 0) {
      continue;
    }
    if (clean_prop_paths && si + 1 < slots.size()) {
      PrefetchPathSlot(HashPathKey(
          base_hash, name_table.get(slots[si + 1].name_id)));
    }
    const Value* val = prim.property_value(slot.name_id);
    // An authored-but-empty `timeSamples = {}` keeps the slot flag with no
    // samples; pxr round-trips it as an empty TimeSamples field.
    const bool has_ts = prim.has_time_samples(slot.name_id) ||
                        slot.is_time_sampled();
    flds.clear();

    CrateField tf;
    tf.token_index.value = type_name_token_;
    tf.value_rep =
        ValueRep::Make(CrateTypeId::Token,
                      TypeNameToken(prim, slot, val), false, true);
    flds.push_back(tf);

    if (slot.flags & PropSlot::kFlagUniform) {
      CrateField vf;
      vf.token_index.value = variability_token_;
      vf.value_rep = ValueRep::Make(CrateTypeId::Variability, 1, false, true);
      flds.push_back(vf);
    }

    if (slot.flags & PropSlot::kFlagCustom) {
      CrateField cf;
      cf.token_index.value = FieldToken(kTokCustom);
      cf.value_rep = ValueRep::Make(CrateTypeId::Bool, 1, false, true);
      flds.push_back(cf);
    }

    if (val) {
      CrateField df;
      df.token_index.value = default_token_;
      df.value_rep = EncodeValue(*val);
      // An unencodable value must not become a `default` field with type
      // enum 0 — pxr fails the whole layer on it. The typeName field above
      // still records the declared type.
      if (df.value_rep.type_id() != CrateTypeId::Invalid) {
        flds.push_back(df);
      }
    } else if (const ArrayEditData* aedit = prim.array_edit(slot.name_id)) {
      // Sparse array-edit default (VtArrayEdit, crate 0.14).
      CrateField df;
      df.token_index.value = default_token_;
      df.value_rep = EncodeArrayEdit(
          *aedit, static_cast<TypeId>(slot.value_type));
      if (df.value_rep.type_id() != CrateTypeId::Invalid) {
        flds.push_back(df);
      }
    }

    if (slot.flags & PropSlot::kFlagConnection) {
      const std::string conn_name(prop_name);
      if (const std::vector<Path>* conns = prim.connection(conn_name)) {
        std::vector<std::string> targets;
        targets.reserve(conns->size());
        for (const auto& p : *conns)
          if (!p.str().empty()) targets.push_back(p.str());
        // An authored-empty list is a connection BLOCK (`.connect = None`):
        // emit an explicit-empty PathListOp so it round-trips.
        const ArcListOp* edit = prim.connection_edit(conn_name);
        uint64_t blk = (edit && edit->authored)
                           ? StorePathArcListOp(targets, edit)
                           : StorePathListOp(targets);
        CrateField cf;
        cf.token_index.value = FieldToken(kTokConnectionPaths);
        cf.value_rep =
            ValueRep::Make(CrateTypeId::PathListOp, blk, false, false);
        flds.push_back(cf);
      }
    }

    if (has_ts) flds.push_back(BuildTimeSamplesField(prim, slot.name_id));

    if (const std::string* spline_text = prim.spline_source(slot.name_id)) {
      const std::string tn = AttrTypeName(prim, slot.name_id, val, slot.flags);
      CrateField sf;
      if (BuildSplineField(base + "." + std::string(prop_name), tn,
                           *spline_text, &sf)) {
        flds.push_back(sf);
      } else if (WHaveError()) {
        return out;  // strict mode: abort on unencodable spline
      }
    }

    if (const PropMeta* pm = prim.property_meta(slot.name_id)) {
      EmitPropMetaFields(*pm, flds);
    }

    EmitPropertySpec(prop_path_index(prop_name), SpecType::Attribute, flds);
    out.push(prop_name, PropNameToken(slot.name_id));
    if (slots_sorted) prev_emitted_id = slot.name_id.id;
    else emitted.insert(slot.name_id.id);
  }

  for (auto prop_id : prim.time_sampled_properties()) {
    const std::string_view prop_name = name_table.get(prop_id);
    if (was_emitted(prop_id)) continue;
    flds.clear();
    const Value* sv = nullptr;
    if (auto* s = prim.time_samples(prop_id))
      if (!s->empty()) sv = prim.time_sample_value((*s)[0].second);
    CrateField tf;
    tf.token_index.value = type_name_token_;
    tf.value_rep =
        ValueRep::Make(CrateTypeId::Token,
                      TypeNameToken(prim, prop_id, sv, 0), false, true);
    flds.push_back(tf);
    flds.push_back(BuildTimeSamplesField(prim, prop_id));
    if (const PropMeta* pm = prim.property_meta(prop_id)) {
      EmitPropMetaFields(*pm, flds);
    }
    EmitPropertySpec(prop_path_index(prop_name), SpecType::Attribute, flds);
    out.push(prop_name, PropNameToken(prop_id));
    if (!slots_sorted) emitted.insert(prop_id.id);
  }

  for (const auto& rel_name : prim.relationship_names()) {
    flds.clear();
    CrateField vf;
    vf.token_index.value = variability_token_;
    const bool varying =
        (prim.relationship_flags(rel_name) & PropSlot::kFlagVarying) != 0;
    vf.value_rep = ValueRep::Make(CrateTypeId::Variability,
                                  varying ? 0 : 1, false, true);
    flds.push_back(vf);
    if (prim.relationship_flags(rel_name) & PropSlot::kFlagCustom) {
      CrateField cf;
      cf.token_index.value = FieldToken(kTokCustom);
      cf.value_rep = ValueRep::Make(CrateTypeId::Bool, 1, false, true);
      flds.push_back(cf);
    }
    // Authored list-op edits encode natively via sublist header bits
    // (StorePathArcListOp), like the composition-arc fields.
    const ArcListOp* rel_edit = nullptr;
    // Flattened output uses the effective target vector. With no targets,
    // keep the relationship declaration without a targetPaths opinion.
    if (!options_.composed_stage_output) {
      const auto& edits = prim.relationship_edits();
      auto eit = edits.find(rel_name);
      if (eit != edits.end() && eit->second.authored &&
          (!eit->second.is_explicit ||
           (prim.relationship(rel_name) &&
            prim.relationship(rel_name)->empty()))) {
        rel_edit = &eit->second;
      }
    }
    if (rel_edit) {
      uint64_t blk = StorePathArcListOp({}, rel_edit);
      CrateField rf;
      rf.token_index.value = FieldToken(kTokTargetPaths);
      rf.value_rep =
          ValueRep::Make(CrateTypeId::PathListOp, blk, false, false);
      flds.push_back(rf);
    } else if (const std::vector<Path>* tgts = prim.relationship(rel_name)) {
      std::vector<std::string> targets;
      for (const auto& p : *tgts)
        if (!p.str().empty()) targets.push_back(p.str());
      if (!targets.empty()) {
        uint64_t blk = StorePathListOp(targets);
        CrateField rf;
        rf.token_index.value = FieldToken(kTokTargetPaths);
        rf.value_rep =
            ValueRep::Make(CrateTypeId::PathListOp, blk, false, false);
        flds.push_back(rf);
      }
    }
    // Relationships carry property metadata too (previously dropped).
    if (const PropMeta* pm =
            prim.property_meta(GetPropNameTable().intern(rel_name))) {
      EmitPropMetaFields(*pm, flds);
    }
    const PropNameId rel_id = name_table.intern(rel_name);
    const std::string_view stable_rel_name = name_table.get(rel_id);
    EmitPropertySpec(prop_path_index(stable_rel_name),
                     SpecType::Relationship, flds);
    out.push(stable_rel_name, PropNameToken(rel_id));
  }

  return out;
}

ValueRep CrateWriter::Impl::EncodeDictionary(DictView  d) {
  std::vector<uint8_t> blk;
  auto put_u64 = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) blk.push_back(static_cast<uint8_t>(v >> (i * 8)));
  };
  auto put_u32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i) blk.push_back(static_cast<uint8_t>(v >> (i * 8)));
  };
  put_u64(static_cast<uint64_t>(d.entries().size()));
  for (const auto& kv : d.entries()) {
    uint32_t kidx = InternString(kv.first);
    ValueRep vr = EncodeValue(kv.second);  // recursive (nested dicts/arrays)
    put_u32(kidx);
    put_u64(static_cast<uint64_t>(static_cast<int64_t>(8)));  // recOffset = 8
    put_u64(vr.raw());
  }
  // Nested reps above are final offsets when streaming (see PushValueBlock);
  // staged, they are block indices relocated by _PatchDictBlock.
  const uint64_t idx = PushValueBlock({TypeId::Dictionary, std::move(blk)},
                                      kBlobDict);
  return ValueRep::Make(CrateTypeId::Dictionary, idx, false, false);
}

ValueRep CrateWriter::Impl::EncodeUnregisteredValue(const std::string& source) {
  const ValueRep nested = EncodeValue(Value(source));
  std::vector<uint8_t> block(16);
  const int64_t recursive_offset = 8;
  const uint64_t nested_raw = nested.raw();
  std::memcpy(block.data(), &recursive_offset, 8);
  std::memcpy(block.data() + 8, &nested_raw, 8);
  const uint64_t index = InternBlock({TypeId::Invalid, std::move(block)},
                                     kBlobNestedRep);
  return ValueRep::Make(CrateTypeId::UnregisteredValue, index, false, false);
}

ValueRep CrateWriter::Impl::EncodeExtensionField(const DecodedExtensionField& field) {
  if (field.int64_list_op) {
    Int64ListOp op;
    if (field.int64_list_op->ops.size() == 1) op = field.int64_list_op->ops[0];
    else { op.bits = 3; op.items[0] = field.value; }
    if (op.bits & 0x80u) {
      WSetError("Unknown Int64 list-op header bits");
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    std::vector<uint8_t> raw(1, op.bits);
    for (size_t r = 0; r < 6; ++r) {
      if (!(op.bits & kInt64ListOpBits[r])) continue;
      if (!op.items[r].is_empty() &&
          (!op.items[r].is_array() || op.items[r].type_id() != TypeId::Int64)) {
        WSetError("Int64 list-op requires int64 array items");
        return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
      }
      const auto items = op.items[r].as_int64_array();
      const uint64_t count = items ? items->size() : 0;
      const size_t at = raw.size();
      if (count > ((std::numeric_limits<size_t>::max)() - at - 8) / 8) {
        WSetError("Int64 list-op byte size overflow");
        return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
      }
      raw.resize(at + 8 + static_cast<size_t>(count) * 8);
      std::memcpy(raw.data() + at, &count, 8);
      if (count) std::memcpy(raw.data() + at + 8, items->data(), static_cast<size_t>(count) * 8);
    }
    const uint64_t index = InternBlock({TypeId::Int64, std::move(raw)});
    return ValueRep::Make(CrateTypeId::Int64ListOp, index, false, false);
  }
  if (!field.unregistered) return EncodeValue(field.value);
  return EncodeUnregisteredValue(
      field.unregistered_source.empty()
          ? PrintValue(field.value, PrintOptions{})
          : field.unregistered_source);
}

ValueRep CrateWriter::Impl::EncodeArrayEdit(const ArrayEditData& edit, TypeId elem_type) {
  const CrateTypeId elem_crate = ToCrateTypeId(elem_type);
  if (elem_crate == CrateTypeId::Invalid) {
    return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
  }
  WRequireMinor(14);
  if (edit.ops.empty()) {
    // Identity edit: no out-of-line data.
    return ValueRep::Make(elem_crate, 0, false, false, false,
                          /*is_array_edit=*/true);
  }

  // Collect literal texts (deduplicated, first-appearance order) and assign
  // indices. lit_texts keeps first-appearance order (the literals array
  // below is built from it in that order); the map makes the per-op lookup
  // O(1) instead of a linear scan over the growing vector.
  std::vector<std::string> lit_texts;
  std::unordered_map<std::string, int64_t> lit_index_by_text;
  auto lit_index = [&](const std::string& t) -> int64_t {
    auto it = lit_index_by_text.find(t);
    if (it != lit_index_by_text.end()) return it->second;
    const int64_t idx = static_cast<int64_t>(lit_texts.size());
    lit_index_by_text.emplace(t, idx);
    lit_texts.push_back(t);
    return idx;
  };

  std::vector<int64_t> ins;
  auto word = [](uint8_t op) {
    return static_cast<int64_t>((static_cast<uint64_t>(op) << 56) | 1u);
  };
  for (const ArrayEditOpRec& op : edit.ops) {
    switch (op.kind) {
      case ArrayEditOpRec::WriteLiteral:
        ins.push_back(word(0));
        ins.push_back(lit_index(op.literal));
        ins.push_back(op.a2);
        break;
      case ArrayEditOpRec::WriteRef:
        ins.push_back(word(1));
        ins.push_back(op.a1);
        ins.push_back(op.a2);
        break;
      case ArrayEditOpRec::InsertLiteral:
        ins.push_back(word(2));
        ins.push_back(lit_index(op.literal));
        ins.push_back(op.a2);
        break;
      case ArrayEditOpRec::InsertRef:
        ins.push_back(word(3));
        ins.push_back(op.a1);
        ins.push_back(op.a2);
        break;
      case ArrayEditOpRec::Erase:
        ins.push_back(word(4));
        ins.push_back(op.a1);
        break;
      case ArrayEditOpRec::MinSize:
        if (op.has_fill) {
          ins.push_back(word(6));
          ins.push_back(op.a1);
          ins.push_back(lit_index(op.literal));
        } else {
          ins.push_back(word(5));
          ins.push_back(op.a1);
        }
        break;
      case ArrayEditOpRec::SetSize:
        if (op.has_fill) {
          ins.push_back(word(8));
          ins.push_back(op.a1);
          ins.push_back(lit_index(op.literal));
        } else {
          ins.push_back(word(7));
          ins.push_back(op.a1);
        }
        break;
      case ArrayEditOpRec::MaxSize:
        ins.push_back(word(9));
        ins.push_back(op.a1);
        break;
    }
  }

  // Literal texts -> one typed array Value via the usda codec.
  Value literals;
  {
    std::string text = "[";
    for (size_t i = 0; i < lit_texts.size(); ++i) {
      if (i) text += ", ";
      text += lit_texts[i];
    }
    text += "]";
    Lexer lexer(text.data(), text.size());
    ParseArrayContext ctx;
    ParseResult r = ParseArrayValue(lexer, elem_type, ctx);
    if (!r.success) {
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    literals = std::move(r.value);
  }
  const ValueRep values_rep = EncodeValue(literals);
  const ValueRep indexes_rep = EncodeValue(Value::MakeInt64Array(ins));
  if (values_rep.type_id() == CrateTypeId::Invalid ||
      indexes_rep.type_id() == CrateTypeId::Invalid) {
    return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
  }

  // (valuesRep, indexesRep, isDense) tuple. The embedded reps carry
  // value_data_ indices until ComputeValueLayoutAndPatch relocates them
  // (embedded_value_rep_offsets); push directly like dictionaries so the
  // in-place patch never applies to a shared block twice.
  DataBlock block;
  block.type = TypeId::Invalid;
  block.data.resize(17, 0);
  const uint64_t vraw = values_rep.raw();
  const uint64_t iraw = indexes_rep.raw();
  std::memcpy(block.data.data(), &vraw, 8);
  std::memcpy(block.data.data() + 8, &iraw, 8);
  block.data[16] = 0;  // isDense: legacy, always false
  block.embedded_value_rep_offsets.push_back(0);
  block.embedded_value_rep_offsets.push_back(8);
  const uint64_t idx = PushValueBlock(std::move(block));
  return ValueRep::Make(elem_crate, idx, false, false, false,
                        /*is_array_edit=*/true);
}

ValueRep CrateWriter::Impl::EncodeValue(const Value& val) {
  if (val.is_dictionary()) {
    auto d = val.as_dictionary();
    return d ? EncodeDictionary(*d)
             : ValueRep::Make(CrateTypeId::Dictionary, 0, false, false);
  }

  // Authored value block (`= None`): a real opinion with no data. Must map
  // to the crate's ValueBlock type (an Invalid rep would make pxr reject the
  // whole layer with "unsupported type enum value 0").
  if (val.is_block()) {
    return ValueRep::Make(CrateTypeId::ValueBlock, 0, false, true);
  }

  TypeId type_id = val.type_id();
  CrateTypeId crate_type = ToCrateTypeId(type_id);
  bool is_array = val.is_array();

  // This writer emits the uint64 count-header array layout introduced in
  // Crate 0.7. Upgrade an older requested version rather than stamping a
  // pre-0.7 bootstrap onto incompatible array bytes.
  // (WRequireMinor checks the current minimum itself; worker threads must
  // not read required_version_minor_, which commit stage C updates.)
  if (is_array) WRequireMinor(7);

  // pxr-style write-version upgrade: timecode values require crate 0.9.
  if (type_id == TypeId::TimeCode) WRequireMinor(9);

  if (crate_type == CrateTypeId::Invalid) {
    return ValueRep::Make(CrateTypeId::Invalid, 0, is_array, false);
  }

  // Fast path: copy an unmodified, crate-backed array straight through from
  // its source buffer, skipping decode -> re-encode of large payloads. This
  // must run before any accessor below (which would materialize the array).
  if (is_array && val.is_lazy() && !val.is_dirty()) {
    ValueRep pt;
    if (TryPassThrough(val, &pt)) {
      WCountPassThrough();
      return pt;
    }
    WCountReencode();  // fell back to full decode + re-encode below
  }

  // Handle inline scalars
  if (!is_array && options_.inline_small_values) {
    uint64_t payload = 0;
    bool can_inline = false;

    switch (type_id) {
      case TypeId::Bool: {
        const bool* v = val.as_bool();
        if (v) { payload = *v ? 1 : 0; can_inline = true; }
        break;
      }
      case TypeId::Int: {
        const int32_t* v = val.as_int();
        if (v) { payload = static_cast<uint64_t>(*v); can_inline = true; }
        break;
      }
      case TypeId::UInt: {
        const uint32_t* v = val.as_uint();
        if (v) { payload = *v; can_inline = true; }
        break;
      }
      case TypeId::UChar: {
        const uint8_t* v = val.as_uchar();
        if (v) { payload = *v; can_inline = true; }
        break;
      }
      case TypeId::Float: {
        const float* v = val.as_float();
        if (v) { uint32_t bits; std::memcpy(&bits, v, 4); payload = bits; can_inline = true; }
        break;
      }
      case TypeId::Token: {
        auto s = val.as_token();
        if (s) { payload = InternToken(*s); can_inline = true; }
        break;
      }
      default:
        break;
    }

    if (can_inline) {
      return ValueRep::Make(crate_type, payload, is_array, true);
    }
  }

  // Half-family scalars that fit 4 bytes (half, half2/texcoord2h). pxr
  // treats these as ALWAYS-inlined (sizeof <= 4): its reader unpacks the
  // payload directly and never consults the offset path, so they must be
  // inlined regardless of options_.inline_small_values. Payload = raw
  // little-endian half bit lanes (matches UnpackHalf / UnpackVec2h).
  if (!is_array &&
      (type_id == TypeId::Half || type_id == TypeId::Half2 ||
       type_id == TypeId::Texcoord2h)) {
    size_t nbytes = 0;
    const uint8_t* bytes = val.raw_bytes(&nbytes);
    if (bytes && nbytes <= 4) {
      uint32_t payload32 = 0;
      std::memcpy(&payload32, bytes, nbytes);
      return ValueRep::Make(crate_type, payload32, false, true);
    }
    return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
  }

  // String / AssetPath via string index (not inline; scalars only --
  // string-family ARRAYS are handled in the array section below).
  if (!is_array && type_id == TypeId::String) {
    auto str = val.as_string();
    if (str) {
      uint32_t str_idx = InternString(*str);
      return ValueRep::Make(crate_type, str_idx, false, true);
    }
  }
  if (!is_array && type_id == TypeId::AssetPath) {
    auto str = val.as_asset_path();
    if (str) {
      // AssetPath: type stays AssetPath; payload is a token index (the path
      // string interned as a token), matching the reader's UnpackAssetPath.
      uint32_t tok_idx = InternToken(*str);
      return ValueRep::Make(CrateTypeId::AssetPath, tok_idx, false, true);
    }
  }
  if (!is_array && type_id == TypeId::Token) {
    auto str = val.as_token();
    if (str) {
      uint32_t tok_idx = InternToken(*str);
      return ValueRep::Make(CrateTypeId::Token, tok_idx, false, true);
    }
  }

  // Non-inline scalars: store in the VALUE data section.
  if (!is_array) {
    // pathExpression: pxr writes the expression TEXT as a u32 string
    // index (crate >= 0.10).
    if (type_id == TypeId::PathExpression) {
      auto str = val.as_string();
      if (str) {
        uint32_t sidx = InternString(*str);
        uint64_t data_idx = StoreValueData(&sidx, 4, type_id, kBlobString4);
        WRequireMinor(10);
        return ValueRep::Make(CrateTypeId::PathExpression, data_idx, false,
                              false);
      }
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    // Quaternions: crate / GfQuat memory layout is imaginary-first
    // (x, y, z, w); the internal layout (usda text order) is real-first
    // (w, x, y, z). Swizzle on write; the reader swizzles back.
    if (type_id == TypeId::Quatf) {
      const float* v = val.as_float4();
      if (v) {
        const float d[4] = {v[1], v[2], v[3], v[0]};
        uint64_t data_idx = StoreValueData(d, 16, type_id);
        return ValueRep::Make(crate_type, data_idx, false, false);
      }
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    if (type_id == TypeId::Quatd) {
      const double* v = val.as_double4();
      if (v) {
        const double d[4] = {v[1], v[2], v[3], v[0]};
        uint64_t data_idx = StoreValueData(d, 32, type_id);
        return ValueRep::Make(crate_type, data_idx, false, false);
      }
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    if (type_id == TypeId::Quath) {
      // SBO holds 4 half-bit lanes, real-first; swizzle in the half domain.
      size_t nbytes = 0;
      const uint8_t* b = val.raw_bytes(&nbytes);
      if (b && nbytes == 8) {
        uint16_t h[4];
        std::memcpy(h, b, 8);
        const uint16_t d[4] = {h[1], h[2], h[3], h[0]};
        uint64_t data_idx = StoreValueData(d, 8, type_id);
        return ValueRep::Make(crate_type, data_idx, false, false);
      }
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    // Float matrices widen to the crate's double matrix types.
    if (type_id == TypeId::Matrix2f || type_id == TypeId::Matrix3f ||
        type_id == TypeId::Matrix4f) {
      const float* v = (type_id == TypeId::Matrix2f)   ? val.as_matrix2f()
                       : (type_id == TypeId::Matrix3f) ? val.as_matrix3f()
                                                       : val.as_matrix4f();
      const size_t comps = (type_id == TypeId::Matrix2f)   ? 4
                           : (type_id == TypeId::Matrix3f) ? 9
                                                           : 16;
      if (v) {
        double d[16];
        for (size_t k = 0; k < comps; ++k) d[k] = static_cast<double>(v[k]);
        uint64_t data_idx = StoreValueData(d, comps * sizeof(double), type_id);
        return ValueRep::Make(crate_type, data_idx, false, false);
      }
      return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
    }
    // Generic POD scalar: for every remaining type (bool/ints/uints,
    // float/double/half and their vector, matrix and role forms, timecode)
    // the SBO layout matches the crate layout byte-for-byte.
    {
      const size_t elem_size = CrateValueSize(crate_type, false);
      size_t nbytes = 0;
      const uint8_t* bytes = val.raw_bytes(&nbytes);
      if (bytes && elem_size > 0 && nbytes == elem_size) {
        uint64_t data_idx = StoreValueData(bytes, elem_size, type_id);
        return ValueRep::Make(crate_type, data_idx, false, false);
      }
    }
    // Unencodable scalar: return Invalid so callers skip the field instead
    // of emitting a rep whose payload points at unrelated bytes.
    return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
  }

  // Array types: store count + elements in data section
  if (is_array) {
    uint64_t count = 0;
    bool data_compressed = false; // whether the array data was compressed
    size_t elem_size = CrateValueSize(crate_type, false);
    (void)elem_size;

    // Collect array data. `arr_tag` records blob-internal provisional ids
    // for the parallel build fix-up (token/string index arrays).
    uint8_t arr_tag = kBlobNone;
    std::vector<uint8_t> arr_data;
    auto resize_counted_payload = [&](uint64_t item_count,
                                      size_t item_size) -> bool {
      size_t bytes = 0;
      size_t total = 0;
      if (!safe::mul(item_count, item_size, &bytes) ||
          !safe::add(size_t(8), bytes, &total)) {
        WSetError("Array payload size overflow");
        return false;
      }
      arr_data.resize(total);
      std::memcpy(arr_data.data(), &item_count, 8);
      return true;
    };
    auto copy_counted_payload = [&](uint64_t item_count, const void* data,
                                    size_t item_size) -> bool {
      if (!resize_counted_payload(item_count, item_size)) {
        return false;
      }
      size_t bytes = 0;
      if (!safe::mul(item_count, item_size, &bytes)) {
        WSetError("Array payload size overflow");
        return false;
      }
      if (bytes > 0) {
        std::memcpy(arr_data.data() + 8, data, bytes);
      }
      return true;
    };

    switch (type_id) {
      case TypeId::Float: {
        auto arr = val.as_float_array();
        if (arr) {
          count = arr->size();
          if (!copy_counted_payload(count, arr->data(), sizeof(float))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        }
        break;
      }
      case TypeId::Int: {
        auto arr = val.as_int_array();
        if (arr) {
          count = arr->size();
          if (options_.compress_arrays && count >= 16) {
            // Compressed integer array: [u64 count][u64 comp_size][LZ4+delta data]
            std::vector<uint32_t> tmp(count);
            for (size_t k = 0; k < count; ++k) tmp[k] = static_cast<uint32_t>((*arr)[k]);
            std::vector<uint8_t> delta = EncodeDeltaU32(tmp.data(), count);
            CompressResult cr = CompressCrateBlob(delta.data(), delta.size());
            if (cr.success) {
              size_t payload_size = 0;
              size_t total_size = 0;
              if (!safe::add(size_t(8), cr.data.size(), &payload_size) ||
                  !safe::add(size_t(8), payload_size, &total_size)) {
                WSetError("Compressed integer array payload size overflow");
                return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
              }
              arr_data.resize(total_size);
              std::memcpy(arr_data.data(), &count, 8);
              uint64_t csz = static_cast<uint64_t>(cr.data.size());
              std::memcpy(arr_data.data() + 8, &csz, 8);
              std::memcpy(arr_data.data() + 16, cr.data.data(), cr.data.size());
              data_compressed = true;
            } else {
              // Fall back to uncompressed
              if (!copy_counted_payload(count, arr->data(),
                                        sizeof(int32_t))) {
                return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
              }
            }
          } else {
            if (!copy_counted_payload(count, arr->data(), sizeof(int32_t))) {
              return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
            }
          }
        }
        break;
      }
      case TypeId::Float3:
      case TypeId::Point3f:
      case TypeId::Vector3f:
      case TypeId::Normal3f:
      case TypeId::Color3f:
      case TypeId::Texcoord3f: {
        auto arr = val.as_float_array();
        if (arr && arr->size() % 3 == 0) {
          count = arr->size() / 3;
          if (!copy_counted_payload(count * uint64_t(3), arr->data(),
                                    sizeof(float))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
        }
        break;
      }
      case TypeId::Double: {
        auto arr = val.as_double_array();
        if (arr) {
          count = arr->size();
          if (!copy_counted_payload(count, arr->data(), sizeof(double))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        } else {
          // Fallback: try reading as float array and convert
          auto farr = val.as_float_array();
          if (farr) {
            count = farr->size();
            if (!resize_counted_payload(count, sizeof(double))) {
              return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
            }
            double* dptr = reinterpret_cast<double*>(arr_data.data() + 8);
            for (size_t i = 0; i < count; ++i) dptr[i] = static_cast<double>((*farr)[i]);
          }
        }
        break;
      }
      case TypeId::Int64: {
        auto arr = val.as_int64_array();
        if (arr) {
          count = arr->size();
          if (!copy_counted_payload(count, arr->data(), sizeof(int64_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        }
        break;
      }
      case TypeId::UInt: {
        auto arr = val.as_uint_array();
        if (arr) {
          count = arr->size();
          if (!copy_counted_payload(count, arr->data(), sizeof(uint32_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        }
        break;
      }
      case TypeId::UChar: {
        // uchar[]: narrow the widened uint32 storage back to the tightly
        // packed uint8 wire form pxr writes/reads.
        auto arr = val.as_uint_array();
        if (arr) {
          std::vector<uint8_t> raw8(arr->size());
          for (size_t k = 0; k < arr->size(); ++k) {
            raw8[k] = static_cast<uint8_t>((*arr)[k] & 0xFFu);
          }
          count = raw8.size();
          if (!copy_counted_payload(count, raw8.data(), sizeof(uint8_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        }
        break;
      }
      case TypeId::UInt64: {
        auto arr = val.as_uint64_array();
        if (arr) {
          count = arr->size();
          if (!copy_counted_payload(count, arr->data(), sizeof(uint64_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        }
        break;
      }
      case TypeId::Bool: {
        auto arr = val.as_bool_array();
        if (arr) {
          count = arr->size();
          if (!copy_counted_payload(count, arr->data(), sizeof(uint8_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
        }
        break;
      }
      case TypeId::Token: {
        auto arr = val.as_token_array();
        if (arr) {
          count = arr->size();
          // Store token indices
          if (!resize_counted_payload(count, sizeof(uint32_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          for (size_t k = 0; k < count; ++k) {
            uint32_t idx = InternToken((*arr)[k]);
            std::memcpy(arr_data.data() + 8 + k * 4, &idx, 4);
          }
          arr_tag = kBlobTokenVec;
        }
        break;
      }
      case TypeId::String:
      case TypeId::PathExpression: {
        // String arrays: uint32 indices into the STRINGS section.
        // SdfPathExpression arrays store each expression text the same way.
        auto arr = val.as_token_array();
        if (arr) {
          count = arr->size();
          if (!resize_counted_payload(count, sizeof(uint32_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          for (size_t k = 0; k < count; ++k) {
            uint32_t idx = InternString((*arr)[k]);
            std::memcpy(arr_data.data() + 8 + k * 4, &idx, 4);
          }
          arr_tag = kBlobStringVec;
        }
        break;
      }
      case TypeId::AssetPath: {
        // Asset arrays: uint32 STRING indices (unlike the scalar form, which
        // uses a token index) — matches pxr's VtArray<SdfAssetPath> layout.
        auto arr = val.as_token_array();
        if (arr) {
          count = arr->size();
          if (!resize_counted_payload(count, sizeof(uint32_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          for (size_t k = 0; k < count; ++k) {
            uint32_t idx = InternString((*arr)[k]);
            std::memcpy(arr_data.data() + 8 + k * 4, &idx, 4);
          }
          arr_tag = kBlobStringVec;
        }
        break;
      }
      case TypeId::Int2:
      case TypeId::Int3:
      case TypeId::Int4: {
        // Int-vector arrays: flat int32 buffer, raw (pxr stores Vec*i arrays
        // uncompressed).
        auto arr = val.as_int_array();
        const uint32_t comps = ArrayComps(type_id);
        if (arr && comps && arr->size() % comps == 0) {
          count = arr->size() / comps;
          if (!copy_counted_payload(arr->size(), arr->data(),
                                    sizeof(int32_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
        }
        break;
      }
      case TypeId::UInt2:
      case TypeId::UInt3:
      case TypeId::UInt4: {
        // UInt-vector arrays share the Vec*i crate encoding (same 32-bit
        // lanes, bit-exact; declared type name restores uintN). Without
        // this case they fell into `default:` and were written as EMPTY.
        auto arr = val.as_uint_array();
        const uint32_t comps = ArrayComps(type_id);
        if (arr && comps && arr->size() % comps == 0) {
          count = arr->size() / comps;
          if (!copy_counted_payload(arr->size(), arr->data(),
                                    sizeof(uint32_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
        }
        break;
      }
      // Vector / quat / matrix arrays: flat float or double buffer. comps =
      // scalars per element (Vec2f=2, Vec4f/Quatf=4, Matrix4d=16, ...).
      case TypeId::Quatf: {
        // Internal flat buffer is real-first per element; crate stores
        // imaginary-first. Swizzle each element on write.
        auto arr = val.as_float_array();
        if (arr && arr->size() % 4 == 0) {
          count = arr->size() / 4;
          if (!resize_counted_payload(arr->size(), sizeof(float))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
          float* dst = reinterpret_cast<float*>(arr_data.data() + 8);
          for (size_t e = 0; e < count; ++e) {
            const float* q = arr->data() + e * 4;
            dst[e * 4 + 0] = q[1];
            dst[e * 4 + 1] = q[2];
            dst[e * 4 + 2] = q[3];
            dst[e * 4 + 3] = q[0];
          }
        }
        break;
      }
      case TypeId::Float2:
      case TypeId::Float4:
      case TypeId::Color4f:
      case TypeId::Texcoord2f: {
        auto arr = val.as_float_array();
        const uint32_t comps = ArrayComps(type_id);
        if (arr && comps && arr->size() % comps == 0) {
          count = arr->size() / comps;
          if (!copy_counted_payload(arr->size(), arr->data(),
                                    sizeof(float))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
        }
        break;
      }
      case TypeId::Matrix2f:
      case TypeId::Matrix3f:
      case TypeId::Matrix4f: {
        auto arr = val.as_float_array();
        const uint32_t comps = ArrayComps(type_id);
        if (arr && comps && arr->size() % comps == 0) {
          count = arr->size() / comps;
          if (!resize_counted_payload(arr->size(), sizeof(double))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
          for (size_t i = 0; i < arr->size(); ++i) {
            double d = static_cast<double>((*arr)[i]);
            std::memcpy(arr_data.data() + 8 + i * sizeof(double), &d,
                        sizeof(double));
          }
        }
        break;
      }
      case TypeId::Quatd: {
        auto arr = val.as_double_array();
        if (arr && arr->size() % 4 == 0) {
          count = arr->size() / 4;
          if (!resize_counted_payload(arr->size(), sizeof(double))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
          double* dst = reinterpret_cast<double*>(arr_data.data() + 8);
          for (size_t e = 0; e < count; ++e) {
            const double* q = arr->data() + e * 4;
            dst[e * 4 + 0] = q[1];
            dst[e * 4 + 1] = q[2];
            dst[e * 4 + 2] = q[3];
            dst[e * 4 + 3] = q[0];
          }
        }
        break;
      }
      case TypeId::TimeCode:
      case TypeId::Double2:
      case TypeId::Double3:
      case TypeId::Double4:
      case TypeId::Point3d:
      case TypeId::Vector3d:
      case TypeId::Normal3d:
      case TypeId::Color3d:
      case TypeId::Color4d:
      case TypeId::Texcoord2d:
      case TypeId::Texcoord3d:
      case TypeId::Matrix2d:
      case TypeId::Matrix3d:
      case TypeId::Matrix4d: {
        auto arr = val.as_double_array();
        const uint32_t comps = ArrayComps(type_id);
        if (arr && comps && arr->size() % comps == 0) {
          count = arr->size() / comps;
          if (!copy_counted_payload(arr->size(), arr->data(),
                                    sizeof(double))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
        }
        break;
      }
      // Half arrays materialize as a float buffer; narrow back to uint16 half
      // for the crate (only reached when the array is materialized, not on the
      // lazy byte-passthrough path).
      case TypeId::Quath: {
        auto arr = val.as_float_array();
        if (arr && arr->size() % 4 == 0) {
          count = arr->size() / 4;
          if (!resize_counted_payload(arr->size(), sizeof(uint16_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
          uint8_t* dst = arr_data.data() + 8;
          for (size_t e = 0; e < count; ++e) {
            const float* q = arr->data() + e * 4;
            const uint16_t h[4] = {FloatToHalf(q[1]), FloatToHalf(q[2]),
                                   FloatToHalf(q[3]), FloatToHalf(q[0])};
            std::memcpy(dst + e * 8, h, 8);
          }
        }
        break;
      }
      case TypeId::Half:
      case TypeId::Half2:
      case TypeId::Half3:
      case TypeId::Half4:
      case TypeId::Point3h:
      case TypeId::Vector3h:
      case TypeId::Normal3h:
      case TypeId::Color3h:
      case TypeId::Color4h:
      case TypeId::Texcoord2h:
      case TypeId::Texcoord3h: {
        auto arr = val.as_float_array();
        const uint32_t comps = ArrayComps(type_id);
        if (arr && comps && arr->size() % comps == 0) {
          count = arr->size() / comps;
          if (!resize_counted_payload(arr->size(), sizeof(uint16_t))) {
            return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
          }
          std::memcpy(arr_data.data(), &count, 8);
          for (size_t i = 0; i < arr->size(); ++i) {
            uint16_t h = FloatToHalf((*arr)[i]);
            std::memcpy(arr_data.data() + 8 + i * sizeof(uint16_t), &h,
                        sizeof(uint16_t));
          }
        }
        break;
      }
      default:
        break;
    }

    // Empty array (count == 0): pxrUSD encodes this as payload 0 with NO data
    // block (a count=0 block makes pxr/legacy readers reject it). The next
    // reader also treats payload==0 as an empty array.
    if (count == 0) {
      if (val.array_size() != 0) {
        WSetError(std::string("Cannot encode a ") + GetTypeName(type_id) +
                  "[] value: its data is unavailable or has no USDC form");
        return ValueRep::Make(CrateTypeId::Invalid, 0, false, false);
      }
      return ValueRep::Make(crate_type, 0, true, false);
    }

    if (!arr_data.empty()) {
      DataBlock block;
      block.type = type_id;
      block.data = std::move(arr_data);
      uint64_t idx = InternBlock(std::move(block), arr_tag);
      // Return non-inline value rep (index will be resolved to offset later)
      return ValueRep::Make(crate_type, idx, true, false, data_compressed);
    }
  }

  return ValueRep::Make(crate_type, 0, is_array, false);
}

}  // namespace lightusd
