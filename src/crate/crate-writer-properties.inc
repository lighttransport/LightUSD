// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - CrateWriter::Impl property/spec emission helpers.
// Included inside CrateWriter::Impl private section.

  // Build an explicit PathListOp value_data_ block for relationship/connection
  // targets: [u8 header=IsExplicit|HasExplicitItems][u64 count][u32 path_idx...].
  // Each target path is interned into the path table. Returns the block index.
  uint64_t StorePathListOp(const std::vector<std::string>& targets);

  // Build a VariantSelectionMap value_data_ block (CrateTypeId 45):
  // [u64 count][(u32 key_string_idx, u32 val_string_idx) * count]. Strings are
  // interned into the string table. Returns the block index.
  uint64_t StoreVariantSelectionMap(
      const std::vector<std::pair<std::string, std::string>>& sels);

  // Encode an SdfReferenceListOp / SdfPayloadListOp in pxr's on-disk layout:
  //   [u8 ListOpHeader=0x03 explicit][u64 n] then per item
  //   [u32 assetStrIdx][u32 pathIdx][f64 offset][f64 scale]
  //   (+ the recursive customData dictionary for references only).
  // Items come from next's canonical arc strings
  // ("@asset@<prim>?layerOffset=offset:scale"; empty asset = internal arc).
  uint64_t StoreReferenceListOp(const std::vector<std::string>& arcs,
                                bool is_payload, const ArcListOp* edits);

  // Encode a single SdfReference/SdfPayload item from next's canonical arc
  // string ("@asset@<prim>?layerOffset=offset:scale").
  template <typename PutBytes>
  void EncodeArcItem(const std::string& arc, bool is_payload,
                     PutBytes& put_bytes, std::vector<uint8_t>* blob,
                     std::vector<size_t>* embedded_reps) {
    {
      // Parse the canonical arc string (mirrors Compositor::ParseReference).
      std::string asset, prim_path;
      double offset = 0.0, scale = 1.0;
      std::string str = ArcReferenceBody(arc);
      if (!str.empty() && str[0] == '@') {
        const size_t end = ArcAssetEnd(str);
        if (end != std::string::npos) {
          asset = str.substr(1, end - 1);
          str = str.substr(end + 1);
        }
      }
      size_t ps = str.find('<');
      size_t pe = str.find('>');
      if (ps != std::string::npos && pe != std::string::npos && pe > ps) {
        prim_path = str.substr(ps + 1, pe - ps - 1);
      }
      size_t op = str.find("layerOffset=");
      if (op != std::string::npos) {
        const char* c = str.c_str() + op + 12;
        char* endp = nullptr;
        offset = std::strtod(c, &endp);
        if (endp && *endp == ':') scale = std::strtod(endp + 1, nullptr);
      }
      uint32_t asset_idx = InternString(asset);
      // An omitted prim path means "use the referenced layer's defaultPrim".
      // It is encoded as SdfPath::EmptyPath, not AbsoluteRootPath: writing "/"
      // makes OpenUSD re-emit the invalid/default-changing @asset@</> form.
      uint32_t path_idx = InternPath(prim_path);
      put_bytes(&asset_idx, 4);
      put_bytes(&path_idx, 4);
      put_bytes(&offset, 8);
      put_bytes(&scale, 8);
      if (!is_payload) {
        const std::string source = ArcReferenceCustomData(arc);
        Value dictionary = Value::MakeDictionary();
        if (!source.empty()) {
          Lexer lexer(source.data(), source.size());
          ParseResult parsed = ParseValue(lexer, TypeId::Dictionary);
          if (!parsed.success || !parsed.value.is_dictionary() ||
              lexer.peek().type != TokenType::Eof) {
            WSetError("Cannot encode reference customData dictionary");
          } else {
            dictionary = std::move(parsed.value);
          }
        }
        auto dict = dictionary.as_dictionary();
        const uint64_t custom_data_count = dict->entries().size();
        put_bytes(&custom_data_count, 8);
        for (const auto& entry : dict->entries()) {
          const uint32_t key = InternString(entry.first);
          const int64_t recursive_offset = 8;
          const ValueRep rep = EncodeValue(entry.second);
          if (rep.type_id() == CrateTypeId::Invalid && !entry.second.is_empty())
            WSetError("Cannot encode reference customData value");
          put_bytes(&key, 4);
          put_bytes(&recursive_offset, 8);
          embedded_reps->push_back(blob->size());
          const uint64_t raw = rep.raw();
          put_bytes(&raw, 8);
        }
      }
    }
  }

  // inheritPaths / specializes: PathListOp built from arc strings
  // ("</Base>"), optionally carrying non-explicit list-op sublists natively.
  uint64_t StorePathArcListOp(const std::vector<std::string>& arcs,
                              const ArcListOp* edits);

  // Build a StringListOp field ([u8 header=0x03][u64 n][u32 string_idx]*n) --
  // pxr's encoding for variantSetNames.
  CrateField MakeStringListOpField(const std::string& field_name,
                                   const std::vector<std::string>& names);

  CrateField MakeStringListOpField(const std::string& field_name,
                                   const StringListOps& edits);

  CrateField MakeTokenListOpField(const std::string& field_name,
                                  const StringListOps& edits);

  // Build a StringVector field ([u64 count][u32 string_idx]*count) -- pxr's
  // encoding for subLayers.
  CrateField MakeStringVectorField(const std::string& field_name,
                                   const std::vector<std::string>& items);

  // TokenVector field from already-interned name tokens.
  CrateField MakeTokenVectorFieldFromTokens(uint32_t field_token,
                                            const std::vector<uint32_t>& toks);

  // Build a TokenVector field ([u64 count][u32 token_idx]*count) -- used for
  // primChildren / variantSetChildren / variantChildren.
  CrateField MakeTokenVectorField(const std::string& field_name,
                                  const std::vector<std::string>& names);

  std::string AttrTypeName(const PrimSpec& prim, PropNameId prop_id,
                           const Value* val, uint16_t slot_flags);

  // Slot-resident declared type name: one vector index instead of a cold-map
  // lookup plus a string hash per property.
  uint32_t TypeNameToken(const PrimSpec& prim, const PropSlot& slot,
                         const Value* val);

  uint32_t TypeNameToken(const PrimSpec& prim, PropNameId prop_id,
                         const Value* val, uint16_t slot_flags);

  // Typed spline (Crate type 59, >= 0.12.0): the raw USDA text parses to the
  // ts-binary blob. Payload framing: uint64 blobSize + blob + uint64
  // followed by an unordered_map<double, VtDictionary> for per-knot
  // customData.
  // Returns false (and sets result_.error in strict mode) when the text does
  // not parse; the caller then simply omits the field.
  bool BuildSplineField(const std::string& prop_path,
                        const std::string& type_name,
                        const std::string& spline_text, CrateField* out);

  CrateField BuildTimeSamplesField(const PrimSpec& prim, PropNameId prop_id);

  void EmitPropertySpec(uint32_t path_index, SpecType st,
                        const std::vector<CrateField>& field_list) {
    WEmitPropertySpec(path_index, st, field_list);
  }

  // Emit every authored PropMeta field as a property-spec crate field, with
  // pxr's schema value types (String for displayName/displayGroup/doc, Bool
  // for hidden, Token for the token-ish strings, Double weight, Int indices,
  // token[] allowedTokens, dictionaries for customData/assetInfo/sdrMetadata).
  void EmitPropMetaFields(const PropMeta& pm, std::vector<CrateField>& flds);

  // Returns the emitted property names (views into the PropNameTable, which
  // outlives the write) and their tokens, in spec order.
  struct EmittedProps {
    std::vector<std::string_view> names;
    std::vector<uint32_t> tokens;
    void push(std::string_view n, uint32_t t) {
      names.push_back(n);
      tokens.push_back(t);
    }
  };
  EmittedProps EmitPrimProperties(const PrimSpec& prim, std::string_view stable_base);
