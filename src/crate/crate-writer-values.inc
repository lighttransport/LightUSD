// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - CrateWriter::Impl VALUE encoding helpers.
// Included inside CrateWriter::Impl private section.

  // ============================================================
  // Value encoding
  // ============================================================

  /// Store data in VALUE section and return its offset.
  /// Returns the offset from the START of the VALUE section.
  /// `tag` marks blob-internal provisional ids (parallel build fix-ups).
  uint64_t StoreValueData(const void* data, size_t size, TypeId type,
                          uint8_t tag = kBlobNone) {
    DataBlock block;
    block.type = type;
    block.data.resize(size);
    std::memcpy(block.data.data(), data, size);
    return InternBlock(std::move(block), tag);
  }

  // Encode a Value into a ValueRep.
  // For inlinable scalars, payload contains the value directly.
  // For larger values, payload contains an index into value_data_.
  // Returns the ValueRep and records the field's VALUE section offset.
  // Encode a VtDictionary in pxr binary form (OpenUSD WriteMap + _RecursiveWrite
  // of each Write(VtValue)):
  //   [u64 count] then per entry [u32 keyStrIdx][i64 recOffset=8][u64 ValueRep]
  // The recursive forward offset is a constant 8: the ValueRep immediately
  // follows it and the rep's payload is an absolute offset to the value's data
  // block (pxr's reader follows that payload, so no inline data is required).
  // Embedded non-inline reps are relocated by _PatchDictBlock once block offsets
  // are known. The block is patched in place, so it must NOT be deduped/shared
  // (push directly, do not InternBlock).
  ValueRep EncodeDictionary(DictView  d);

  ValueRep EncodeUnregisteredValue(const std::string& source);

  ValueRep EncodeExtensionField(const DecodedExtensionField& field);

  // Encode a sparse array edit (VtArrayEdit, crate >= 0.14) as a ValueRep
  // with the array-edit bit, the ELEMENT crate type in the type byte, and a
  // payload block holding (valuesRep, indexesRep, isDense). Literal element
  // texts are parsed back into one typed literals array; the op stream uses
  // OpenUSD's Vt_ArrayEditOps encoding.
  ValueRep EncodeArrayEdit(const ArrayEditData& edit, TypeId elem_type);

  ValueRep EncodeValue(const Value& val);

  // Build fields and specs from layer
