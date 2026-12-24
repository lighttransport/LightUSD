// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - USDA ASCII parser variant-set support.

#include "ascii-parser-internal.hh"
#include <algorithm>
#include <unordered_set>
#include "value-parser.hh"

#if defined(_MSC_VER)
#define LIGHTUSD_PARSER_NOINLINE __declspec(noinline)
#else
#define LIGHTUSD_PARSER_NOINLINE __attribute__((noinline))
#endif

namespace lightusd {

bool AsciiParser::Impl::ParseVariantSetBody(const std::string& variant_set_name) {
  PrimSpec* prim = builder_->current();
  if (!prim) return false;
  if (!ParseVariantSetBodyInto(variant_set_name, prim->meta().variantSets(), 0)) return false;
  // Keep the effective selection cache consistent with Crate reconstruction.
  // The authored selection dictionary remains the source of truth; a dangling
  // selection must not synthesize a local variant-set declaration.
  for (auto& set : prim->meta().variantSets()) {
    for (const auto& selection : prim->meta().variantSelections()) {
      if (set.name == selection.first) set.selected = selection.second;
    }
  }
  return true;
}

bool AsciiParser::Impl::ParseVariantSetBodyInto(
    const std::string& variant_set_name, std::vector<PrimVariantSetData>& target,
    int depth) {
  if (depth > 64) {
    AddError("variantSet nesting too deep");
    return false;
  }
  // Prims and variantSets nest through each other (a prim inside a variant
  // option, a variantSet inside that prim, ...), and every level is several
  // parser frames. depth_ counts both, so options_.max_depth bounds the
  // combined recursion; `depth` above only bounds nesting within one prim.
  if (depth_ >= options_.max_depth) {
    AddError("Maximum prim/variantSet nesting depth exceeded");
    return false;
  }
  struct DepthScope {
    size_t &d;
    explicit DepthScope(size_t &v) : d(v) { ++d; }
    ~DepthScope() { --d; }
  } depth_scope(depth_);

  if (!Match(TokenType::OpenBrace)) {
    AddError("Expected '{' for variantSet body");
    return false;
  }

  PrimVariantSetData* vs_data = nullptr;
  for (auto& vs : target) {
    if (vs.name == variant_set_name) {
      vs_data = &vs;
      break;
    }
  }
  if (!vs_data) {
    target.emplace_back();
    vs_data = &target.back();
    vs_data->name = variant_set_name;
  }

  while (!Check(TokenType::CloseBrace) && !AtEnd()) {
    // Emplace first and parse in place: a PrimVariantData local would sit in
    // this frame at every nesting level.
    vs_data->variants.emplace_back();
    if (!ParseVariantOption(&vs_data->variants.back(), depth)) {
      return false;
    }
  }

  return Match(TokenType::CloseBrace);
}

// The option's `( ... )` metadata block; out of line so its locals are not
// part of ParseVariantOption's frame, which recurses per nesting level.
LIGHTUSD_PARSER_NOINLINE bool AsciiParser::Impl::ParseVariantOptionMetadata(
    PrimVariantData* out, std::unique_ptr<Layer>& content_layer,
    std::unique_ptr<LayerBuilder>& content_builder,
    std::vector<std::pair<std::string, std::string>>* pending_selections_out) {
  std::vector<std::pair<std::string, std::string>>& pending_selections =
      *pending_selections_out;
  lexer_->next();
  // Authored text of the entries the inline option fields do not model. They
  // are ordinary prim metadata of the option's content root.
  std::string content_metadata;
  ArcListOps arc_edits;
  bool keep_arc_edits = false;
  while (!Check(TokenType::CloseParen) && !AtEnd()) {
    if (Match(TokenType::Semicolon)) continue;
    lexer_->peek();
    const size_t entry_start = lexer_->token_start();
    // Skip the entry's value and queue the whole entry for the content root.
    auto queue_entry = [&]() {
      if (!SkipValueLike()) return false;
      lexer_->peek();
      content_metadata.append(lexer_->input_data() + entry_start,
                              lexer_->token_start() - entry_start);
      content_metadata += '\n';
      return true;
    };
    if (Check(TokenType::String)) {  // a bare string is the comment
      if (!queue_entry()) return false;
      continue;
    }
    // Arc list-op qualifier. It changes how the parsed items are applied
    // below: `delete` must REMOVE matching arcs (treating it as an append
    // composed the deleted asset), `prepend` inserts at the front,
    // `reorder` is a no-op on the flat list.
    enum class ArcOp { Bare, Prepend, Append, Delete, Reorder } arc_op =
        ArcOp::Bare;
    bool add_spelling = false;
    if (Match(TokenType::Prepend)) {
      arc_op = ArcOp::Prepend;
    } else if (Match(TokenType::Append)) {
      arc_op = ArcOp::Append;
    } else if (Match(TokenType::Add)) {
      arc_op = ArcOp::Append;
      add_spelling = true;
    } else if (Match(TokenType::Delete)) {
      arc_op = ArcOp::Delete;
    } else if (Match(TokenType::Reorder)) {
      arc_op = ArcOp::Reorder;
    }

    std::string key;
    if (!lexer_->expect(TokenType::Identifier, key)) {
      AddError("Expected metadata key in variant option");
      return false;
    }
    if (!Match(TokenType::Equals)) {
      AddError("Expected '=' after variant option metadata key");
      return false;
    }

    static const std::unordered_set<std::string> kContentKeys = {
        "apiSchemas",   "assetInfo",   "clips",       "clipSets",
        "comment",      "customData",  "displayGroupOrder",
        "displayName",  "inactiveIds", "instanceable",
        "permission",   "relocates",   "sdrMetadata", "uiHints"};
    if (kContentKeys.count(key)) {
      if (!queue_entry()) {
        AddError("Malformed value for variant option metadata " + key);
        return false;
      }
      continue;
    }

    if (key == "active") {
      ParseResult result = ParseValue(*lexer_, TypeId::Bool);
      if (result.success && result.value.as_bool()) {
        out->active = *result.value.as_bool();
        out->active_authored = true;
      }
    } else if (key == "hidden") {
      ParseResult result = ParseValue(*lexer_, TypeId::Bool);
      if (result.success && result.value.as_bool()) {
        out->hidden = *result.value.as_bool();
        out->hidden_authored = true;
      }
    } else if (key == "doc" || key == "documentation") {
      std::string v;
      if (lexer_->expect(TokenType::String, v)) out->doc = v;
    } else if (key == "kind") {
      std::string v;
      if (lexer_->expect(TokenType::String, v)) out->kind = v;
    } else if (key == "variants" || key == "variantSelection") {
      // Same grammar as prim-level `variants = { string set = "sel" }`.
      if (Match(TokenType::OpenBrace)) {
        while (!Check(TokenType::CloseBrace) && !AtEnd()) {
          std::string set_name;
          if (Check(TokenType::String)) {
            lexer_->expect(TokenType::String, set_name);
          } else if (Check(TokenType::Identifier)) {
            std::string first;
            lexer_->expect(TokenType::Identifier, first);
            if (!Check(TokenType::Equals) &&
                (Check(TokenType::Identifier) || Check(TokenType::String))) {
              if (Check(TokenType::String)) {
                lexer_->expect(TokenType::String, set_name);
              } else {
                lexer_->expect(TokenType::Identifier, set_name);
              }
            } else {
              set_name = first;
            }
          } else {
            break;
          }
          if (!Match(TokenType::Equals)) break;
          std::string sel_name;
          if (!lexer_->expect(TokenType::String, sel_name)) break;
          pending_selections.emplace_back(set_name, sel_name);
          if (!Match(TokenType::Comma)) Match(TokenType::Semicolon);
        }
        Match(TokenType::CloseBrace);
      }
    } else if (key == "variantSets") {
      // Same list-op model as prim-level `variantSets`
      // (PrimMetadata::variantSetNameEdits); a raw-text unknownMeta entry
      // here could not be encoded as a crate field.
      std::vector<std::string> names;
      auto read_name = [&]() {
        std::string n;
        if (Check(TokenType::String) ? lexer_->expect(TokenType::String, n)
                                     : lexer_->expect(TokenType::Identifier, n)) {
          names.push_back(std::move(n));
        }
      };
      if (Check(TokenType::None)) {
        lexer_->next();
      } else if (Match(TokenType::OpenBracket)) {
        while (!Check(TokenType::CloseBracket) && !AtEnd()) {
          read_name();
          Match(TokenType::Comma);
        }
        Match(TokenType::CloseBracket);
      } else {
        read_name();
      }
      StringListOps& edits = out->variantSetNameEdits;
      if (arc_op != ArcOp::Bare && edits.is_explicit) edits = StringListOps();
      edits.authored = true;
      auto add_to = [&](std::vector<std::string>* dst) {
        edits.is_explicit = false;
        dst->insert(dst->end(), names.begin(), names.end());
      };
      switch (arc_op) {
        case ArcOp::Bare:
          edits = StringListOps();
          edits.authored = true;
          edits.is_explicit = true;
          edits.explicit_items = names;
          break;
        case ArcOp::Prepend: add_to(&edits.prepended); break;
        case ArcOp::Append:
          add_to(add_spelling ? &edits.added : &edits.appended);
          break;
        case ArcOp::Delete: add_to(&edits.deleted); break;
        case ArcOp::Reorder: add_to(&edits.ordered); break;
      }
    } else if (key == "references" || key == "payload" ||
               key == "inherits" || key == "specializes") {
      std::vector<std::string>* target =
          key == "references"   ? &out->references
          : key == "payload"    ? &out->payloads
          : key == "inherits"   ? &out->inherits
                                : &out->specializes;
      ArcListOp& edit = key == "references" ? arc_edits.references
                        : key == "payload"  ? arc_edits.payloads
                        : key == "inherits" ? arc_edits.inherits
                                            : arc_edits.specializes;
      auto record_edit = [&](const std::vector<std::string>& items) {
        if (arc_op != ArcOp::Prepend) keep_arc_edits = true;
        if (arc_op == ArcOp::Bare) {
          edit = ArcListOp();
          edit.authored = true;
          return;
        }
        edit.authored = true;
        edit.is_explicit = false;
        std::vector<std::string>& sublist =
            arc_op == ArcOp::Prepend  ? edit.prepended
            : arc_op == ArcOp::Delete ? edit.deleted
            : arc_op == ArcOp::Reorder ? edit.ordered
            : add_spelling             ? edit.added
                                       : edit.appended;
        sublist.insert(sublist.end(), items.begin(), items.end());
      };
      if (arc_op == ArcOp::Bare) target->clear();  // an explicit list replaces
      auto apply_arc = [&](std::string ref) {
        switch (arc_op) {
          case ArcOp::Delete:
            target->erase(
                std::remove(target->begin(), target->end(), ref),
                target->end());
            break;
          case ArcOp::Reorder:
            break;  // ordering-only edit; flat list keeps parse order
          case ArcOp::Prepend:
            target->insert(target->begin(), std::move(ref));
            break;
          default:
            target->push_back(std::move(ref));
            break;
        }
      };
      if (Check(TokenType::None)) {
        lexer_->next();
        if (arc_op != ArcOp::Bare) {
          AddError("None is only valid for an explicit composition-arc list");
          return false;
        }
        record_edit({});
      } else if (Match(TokenType::OpenBracket)) {
        // For prepend, preserve authored order: collect then insert.
        std::vector<std::string> items;
        while (!Check(TokenType::CloseBracket) && !AtEnd()) {
          std::string ref;
          if (!ReadArcRef(&ref)) break;
          items.push_back(std::move(ref));
          Match(TokenType::Comma);
        }
        if (!Match(TokenType::CloseBracket)) {
          AddError("Malformed " + key + " list in variant option");
          return false;
        }
        record_edit(items);
        if (arc_op == ArcOp::Prepend) {
          target->insert(target->begin(),
                         std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        } else if (arc_op == ArcOp::Delete) {
          // Bulk delete via a hash set (per-item apply_arc would be
          // O(items * target) = O(N^2) for a `delete <arc> = [...]` list).
          const std::unordered_set<std::string> del(items.begin(),
                                                   items.end());
          target->erase(std::remove_if(target->begin(), target->end(),
                                       [&](const std::string& x) {
                                         return del.count(x) != 0;
                                       }),
                        target->end());
        } else {
          for (auto& it : items) apply_arc(std::move(it));
        }
      } else {
        std::string ref;
        if (!ReadArcRef(&ref)) {
          AddError("Expected an asset or prim path for " + key +
                   " in variant option");
          return false;
        }
        record_edit({ref});
        apply_arc(std::move(ref));
      }
    } else {
      // Unknown (unmodeled) variant-option metadata: consume the value
      // structurally but PRESERVE its raw source text so the writer can
      // re-emit it verbatim (same policy as prim-level unknownMeta).
      lexer_->peek();  // ensure the value's first token is scanned
      const size_t vstart = lexer_->token_start();
      const bool skipped = SkipValueLike();
      while (Check(TokenType::PathRef)) lexer_->next();
      if (Check(TokenType::OpenParen)) SkipValueLike();
      if (skipped) {
        lexer_->peek();  // the following token's start bounds the value
        size_t vend = lexer_->token_start();
        const char* base = lexer_->input_data();
        while (vend > vstart &&
               (base[vend - 1] == ' ' || base[vend - 1] == '\t' ||
                base[vend - 1] == '\r' || base[vend - 1] == '\n')) {
          vend--;
        }
        if (vend > vstart) {
          std::string qual_prefix;
          switch (arc_op) {
            case ArcOp::Prepend: qual_prefix = "prepend "; break;
            case ArcOp::Append: qual_prefix = add_spelling ? "add " : "append "; break;
            case ArcOp::Delete: qual_prefix = "delete "; break;
            case ArcOp::Reorder: qual_prefix = "reorder "; break;
            default: break;
          }
          StoreRawMetadataOpinion(&out->unknownMeta, qual_prefix + key,
                                  std::string(base + vstart, vend - vstart));
        }
      }
    }
  }
  if (!Match(TokenType::CloseParen)) {
    AddError("Unterminated variant option metadata");
    return false;
  }
  if (keep_arc_edits)
    out->arc_edits = std::make_shared<const ArcListOps>(std::move(arc_edits));
  if (content_metadata.empty()) return true;
  content_metadata = "(\n" + content_metadata + ")";
  auto lexer = std::make_unique<Lexer>(content_metadata.data(),
                                       content_metadata.size());
  lexer_.swap(lexer);
  const bool ok = ParseOnVariantContent(content_layer, content_builder,
                                        [&]() { return ParseMetadataBlock(); });
  lexer_.swap(lexer);
  return ok;
}

template <typename Fn>
bool AsciiParser::Impl::ParseOnVariantContent(
    std::unique_ptr<Layer>& content_layer,
    std::unique_ptr<LayerBuilder>& content_builder, Fn&& parse) {
  if (!content_layer) {
    content_layer = std::make_unique<Layer>();
    content_builder = std::make_unique<LayerBuilder>(*content_layer);
    content_builder->begin_prim("__self__", "", PrimSpecifier::Over);
  }
  layer_.swap(content_layer);
  builder_.swap(content_builder);
  const bool ok = parse();
  builder_.swap(content_builder);
  layer_.swap(content_layer);
  return ok;
}

bool AsciiParser::Impl::ParseInlineVariantProperty(PrimVariantData* out) {
  uint16_t flags = 0;
  while (true) {
    if (Match(TokenType::Custom)) {
      flags |= PropSlot::kFlagCustom;
    } else if (Match(TokenType::Uniform)) {
      flags |= PropSlot::kFlagUniform | PropSlot::kFlagVariabilityAuthored;
    } else {
      break;
    }
  }
  std::string name;
  auto record_name = [&]() {
    std::vector<std::string>& names = out->authoredPropertyNames;
    if (std::find(names.begin(), names.end(), name) == names.end())
      names.push_back(name);
  };
  if (Match(TokenType::Rel)) {
    if (!ParseNamespacedName(&name, "relationship name")) return false;
    record_name();
    std::vector<Path> targets;
    auto read_target = [&]() {
      std::string target;
      if (!Check(TokenType::PathRef) ||
          !lexer_->expect(TokenType::PathRef, target)) return false;
      targets.emplace_back(ResolveTarget("/__self__", target));
      return true;
    };
    if (!Match(TokenType::Equals)) return false;
    if (Match(TokenType::OpenBracket)) {
      while (!Check(TokenType::CloseBracket)) {
        if (!read_target()) return false;
        if (!Match(TokenType::Comma)) break;
      }
      if (!Match(TokenType::CloseBracket)) return false;
    } else if (!read_target()) {
      return false;
    }
    if (Check(TokenType::OpenParen)) return false;
    out->relationships[name] = std::move(targets);
    if (flags) out->relationshipFlags[name] = flags;
    return true;
  }
  std::string type_name;
  if (!Check(TokenType::Identifier) ||
      !lexer_->expect(TokenType::Identifier, type_name)) return false;
  bool is_array = false;
  if (Match(TokenType::OpenBracket)) {
    if (!Match(TokenType::CloseBracket)) return false;
    is_array = true;
    flags |= PropSlot::kFlagArray;
  }
  if (!ParseNamespacedName(&name, "attribute name")) return false;
  record_name();
  bool unused = false;
  const TypeId type_id = ParseTypeName(type_name, unused);
  if (type_id == TypeId::Invalid || !Match(TokenType::Equals)) return false;
  const Token& first = lexer_->peek();
  if (is_array && first.type == TokenType::Identifier && first.value == "edit")
    return false;
  ParseResult result;
  if (is_array) {
    ParseArrayContext array_ctx;
    array_ctx.source = source_;
    array_ctx.enable_usda_lazy_arrays = options_.enable_usda_lazy_arrays;
    array_ctx.max_usda_lazy_array_elements =
        options_.max_usda_lazy_array_elements;
    array_ctx.num_threads = options_.num_threads;
    result = ParseArrayValue(*lexer_, type_id, array_ctx);
  } else {
    result = ParseValue(*lexer_, type_id);
  }
  if (!result.success || Check(TokenType::OpenParen)) return false;
  out->properties.push_back({name, std::move(result.value), flags});
  return true;
}

// One property of a variant option body. Plain statements go to the option's
// inline fields; everything else (metadata, time samples, connections, splines,
// declarations, and malformed input, for its error) is parsed like any other
// property, on the content root. Out of line: these locals would otherwise sit
// in ParseVariantOption's frame at every nesting level.
LIGHTUSD_PARSER_NOINLINE AsciiParser::Impl::VariantOptionStep
AsciiParser::Impl::ParseVariantOptionProperty(
    PrimVariantData* out, std::unique_ptr<Layer>& content_layer,
    std::unique_ptr<LayerBuilder>& content_builder) {
  lexer_->peek();
  const Lexer::SavedState start = lexer_->save_state();
  const size_t error_count = errors_.size();
  if (ParseInlineVariantProperty(out)) return VariantOptionStep::kNext;
  errors_.erase(errors_.begin() + static_cast<std::ptrdiff_t>(error_count),
                errors_.end());
  lexer_->restore_state(start);
  const bool ok = ParseOnVariantContent(content_layer, content_builder, [&]() {
    return Check(TokenType::Rel) ? ParseRelationship() : ParseAttribute();
  });
  return ok ? VariantOptionStep::kNext : VariantOptionStep::kFail;
}

bool AsciiParser::Impl::ParseVariantOption(PrimVariantData* out, int depth) {
  if (!out) return false;

  struct HostScope {
    std::string& current;
    std::string saved;
    ~HostScope() { current = std::move(saved); }
  } host_scope{content_host_path_, content_host_path_};
  if (const PrimSpec* host = builder_->current()) {
    std::string path = host->path().str();
    if (!content_host_path_.empty() && path.compare(0, 9, "/__self__") == 0)
      path = content_host_path_ + path.substr(9);
    content_host_path_ = path + "/{}";
  }

  if (!lexer_->expect(TokenType::String, out->name)) {
    AddError("Expected variant option name");
    return false;
  }

  // Nested variant selections authored in the option's metadata
  // (`"o1" ( variants = { string inner = "i1" } ) {...}`). The nested sets
  // themselves are parsed from the BODY below, so stash selections and apply
  // them to out->variantSets afterwards.
  std::vector<std::pair<std::string, std::string>> pending_selections;

  std::unique_ptr<Layer> content_layer;
  std::unique_ptr<LayerBuilder> content_builder;
  if (Check(TokenType::OpenParen)) {
    if (!ParseVariantOptionMetadata(out, content_layer, content_builder,
                                    &pending_selections)) return false;
  }

  if (!Match(TokenType::OpenBrace)) {
    AddError("Expected '{' for variant option body");
    return false;
  }

  while (!Check(TokenType::CloseBrace) && !AtEnd()) {
    const Token& tok = lexer_->peek();

    if (tok.type == TokenType::Prepend || tok.type == TokenType::Append ||
        tok.type == TokenType::Add || tok.type == TokenType::Delete ||
        tok.type == TokenType::Reorder) {
      auto op = PrimSpec::RelationshipListOp::Append;
      switch (tok.type) {
        case TokenType::Prepend: op = PrimSpec::RelationshipListOp::Prepend; break;
        case TokenType::Add: op = PrimSpec::RelationshipListOp::Add; break;
        case TokenType::Delete: op = PrimSpec::RelationshipListOp::Delete; break;
        case TokenType::Reorder: op = PrimSpec::RelationshipListOp::Reorder; break;
        default: break;
      }
      lexer_->next();
      const bool ok = ParseOnVariantContent(
          content_layer, content_builder, [&]() {
            if (Check(TokenType::Rel)) return ParseRelationship(op, false);
            if (op != PrimSpec::RelationshipListOp::Reorder)
              return ParseAttribute(op, false);
            std::string what;
            if (!lexer_->expect(TokenType::Identifier, what)) return false;
            PrimMetadata& meta = builder_->current()->meta();
            if (what == "nameChildren" || what == "primChildren") {
              if (!ParseOrderList(&meta.editPrimOrder())) return false;
              meta.setPrimOrderAuthored();
              return true;
            }
            if (what == "properties" || what == "propertyChildren") {
              if (!ParseOrderList(&meta.editPropertyOrder())) return false;
              meta.setPropertyOrderAuthored();
              return true;
            }
            return ParseAttribute(op, false, what);
          });
      if (!ok) return false;
    } else if (tok.type == TokenType::Def || tok.type == TokenType::Over ||
        tok.type == TokenType::Class) {
      // Children keep /__self__-relative paths: the host's final path is known
      // only once the option is selected.
      if (!content_layer) {
        content_layer = std::make_unique<Layer>();
        content_builder = std::make_unique<LayerBuilder>(*content_layer);
        content_builder->begin_prim("__self__", "", PrimSpecifier::Over);
      }
      layer_.swap(content_layer);
      builder_.swap(content_builder);
      const bool ok = ParsePrim();
      builder_.swap(content_builder);
      layer_.swap(content_layer);
      if (!ok) return false;
    } else if (tok.type == TokenType::Identifier && tok.value == "variantSet") {
      lexer_->next();
      std::string nested_vs_name;
      if (!lexer_->expect(TokenType::String, nested_vs_name) ||
          !Match(TokenType::Equals)) {
        AddError("Expected 'variantSet \"name\" = {' in variant option");
        return false;
      }
      if (!ParseVariantSetBodyInto(nested_vs_name, out->variantSets, depth + 1)) {
        return false;
      }
    } else if (tok.type == TokenType::Custom || tok.type == TokenType::Uniform ||
               tok.type == TokenType::Varying || tok.type == TokenType::Rel ||
               tok.type == TokenType::Identifier) {
      const VariantOptionStep step =
          ParseVariantOptionProperty(out, content_layer, content_builder);
      if (step == VariantOptionStep::kFail) return false;
    } else {
      lexer_->next();
    }
  }

  // Apply nested selections stashed from the option metadata to the nested
  // sets parsed from the body.
  out->variantSelections = pending_selections;
  for (const auto& sel : pending_selections) {
    for (PrimVariantSetData& nvs : out->variantSets) {
      if (nvs.name == sel.first) {
        nvs.selected = sel.second;
        break;
      }
    }
  }

  if (content_layer) {
    content_builder->end_prim();
    content_builder->finalize();
    out->content = std::shared_ptr<Layer>(content_layer.release());
  }

  return Match(TokenType::CloseBrace);
}

}  // namespace lightusd
