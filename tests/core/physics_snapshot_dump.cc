// SPDX-License-Identifier: Apache-2.0
// Dump the lightusd_stage_query_physics snapshot of one USD file as JSON on stdout
// (read-only; nothing is written). Used by tests/mujoco-menagerie-physics.py.
//
//   {"records":[{"path","type","groups":[names],"apis":[...],
//                "props":{name:usda text},"rels":{name:[targets]}}]}
// Usage: physics_snapshot_dump FILE.usd[a]   (exit 0 ok, 1 load/query failure, 2 usage)
#include <cstdio>
#include <string>

#include "c-api/lightusd-physics-c.h"

namespace {
std::string Str(lightusd_sv s) { return std::string(s.data ? s.data : "", s.len); }

void Json(const std::string& s) {
  std::putchar('"');
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { std::putchar('\\'); std::putchar(c); }
    else if (c < 0x20) std::printf("\\u%04x", c);
    else std::putchar(c);
  }
  std::putchar('"');
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) { std::fprintf(stderr, "usage: physics_snapshot_dump FILE\n"); return 2; }
  lightusd_stage* stage = nullptr;
  if (lightusd_stage_load(argv[1], nullptr, &stage) != LIGHTUSD_OK) {
    std::fprintf(stderr, "load failed\n");
    return 1;
  }
  lightusd_physics_snapshot* snap = nullptr;
  if (lightusd_stage_query_physics(stage, nullptr, &snap) != LIGHTUSD_OK) {
    std::fprintf(stderr, "query failed\n");
    return 1;
  }
  std::printf("{\"records\":[");
  const size_t n = lightusd_physics_snapshot_size(snap);
  for (size_t r = 0; r < n; ++r) {
    lightusd_physics_record_info info{};
    if (lightusd_physics_snapshot_record(snap, r, &info) != LIGHTUSD_OK) continue;
    std::printf("%s{\"path\":", r ? "," : "");
    Json(Str(info.prim_path));
    std::printf(",\"type\":");
    Json(Str(info.type_name));
    std::printf(",\"groups\":[");
    bool first = true;
    for (uint32_t g = 0; g < LIGHTUSD_PHYSICS_GROUP_COUNT; ++g)
      if ((info.groups >> g) & 1u) { std::printf("%s", first ? "" : ","); Json(lightusd_physics_group_name(g)); first = false; }
    std::printf("],\"apis\":[");
    for (size_t i = 0; i < info.schema_count; ++i) {
      lightusd_sv sv{};
      if (lightusd_physics_snapshot_schema(snap, r, i, &sv) == LIGHTUSD_OK) { std::printf("%s", i ? "," : ""); Json(Str(sv)); }
    }
    std::printf("],\"props\":{");
    first = true;
    for (size_t i = 0; i < info.property_count; ++i) {
      lightusd_physics_property_info p{};
      lightusd_value* v = nullptr;
      if (lightusd_physics_snapshot_property(snap, r, i, &p, &v) != LIGHTUSD_OK) continue;
      std::string text;
      if (p.blocked) text = "None";
      else if (v) {
        lightusd_string* u = nullptr;
        if (lightusd_value_to_usda(v, &u) == LIGHTUSD_OK && u) { text = Str(lightusd_string_view(u)); lightusd_string_destroy(u); }
      }
      std::printf("%s", first ? "" : ",");
      first = false;
      Json(Str(p.name));
      std::putchar(':');
      Json(text);
      if (v) lightusd_value_destroy(v);
    }
    std::printf("},\"rels\":{");
    first = true;
    for (size_t i = 0; i < info.relationship_count; ++i) {
      lightusd_sv name{};
      lightusd_strlist* t = nullptr;
      if (lightusd_physics_snapshot_relationship(snap, r, i, &name, &t) != LIGHTUSD_OK) continue;
      std::printf("%s", first ? "" : ",");
      first = false;
      Json(Str(name));
      std::printf(":[");
      for (size_t k = 0; k < lightusd_strlist_size(t); ++k) { std::printf("%s", k ? "," : ""); Json(Str(lightusd_strlist_get(t, k))); }
      std::putchar(']');
      lightusd_strlist_destroy(t);
    }
    std::printf("}}");
  }
  std::printf("]}\n");
  lightusd_physics_snapshot_destroy(snap);
  lightusd_stage_destroy(stage);
  return 0;
}
