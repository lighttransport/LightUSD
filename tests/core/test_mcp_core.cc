// SPDX-License-Identifier: Apache-2.0
// Copyright 2025-Present Light Transport Entertainment, Inc.
//
// End-to-end coverage of the next MCP server: every tool group through the
// session string API, plus the JSON-RPC transport.
#include <cassert>
#include <fstream>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <iostream>
#include <set>
#include <string>

#include "lightusd-mcp.hh"
#include "mcp-json.hh"
#include "mcp-util.hh"

using lightusd::mcp::Server;
using json = nlohmann::json;

namespace {

json Call(Server& s, const std::string& tool, const json& args = json::object()) {
  const json r = json::parse(s.ToolsCall(tool, args.dump()));
  if (r.value("isError", false)) {
    std::cerr << tool << " -> " << r.dump() << "\n";
  }
  return r;
}

bool IsError(const json& r) { return r.value("isError", false); }

std::string B64(const std::string& s) {
  return lightusd::mcp::EncodeBase64(reinterpret_cast<const uint8_t*>(s.data()),
                                     s.size());
}

std::string Text(const json& r) { return r["content"][0]["text"].get<std::string>(); }

void TestSessionsAndToolList() {
  Server s;
  assert(s.ToolsList().find("invalid session_id") != std::string::npos);
  assert(s.CreateContext("a"));
  assert(!s.CreateContext("a"));
  assert(s.CreateContext("b"));
  assert(s.SelectContext("a"));
  assert(!s.SelectContext("missing"));
  const json list = json::parse(s.ToolsList());
  std::set<std::string> names;
  for (const json& t : list["tools"]) {
    names.insert(t["name"].get<std::string>());
    assert(t.contains("inputSchema"));
  }
  assert(names.size() >= 55);
  for (const char* n : {"stage_new", "attr_set", "diff_open", "usd_validate", "usdz_pack", "physics_inspect",
                        "physics_validate", "robot_convert", "physics_export_mjcf",
                        "physics_randomize", "sensor_cast", "episode_layer", "collision_decompose"}) {
    assert(names.count(n));
  }
  for (const char* n : {"run_script", "texture_resize", "texture_repack"}) {
    assert(!names.count(n));
  }
  assert(IsError(Call(s, "run_script", {{"script", "1"}})));
  assert(IsError(Call(s, "no_such_tool")));
  assert(Text(Call(s, "get_version")).size() > 0);
  // Sessions are isolated.
  assert(!IsError(Call(s, "stage_new")));
  assert(s.SelectContext("b"));
  assert(IsError(Call(s, "stage_info")));
}

void TestStageAndAttributes(const std::string& usda_dir) {
  Server s;
  s.CreateContext("t");
  json r = Call(s, "stage_new", {{"upAxis", "Z"}, {"metersPerUnit", 1.0}});
  assert(r["success"] == true);
  r = Call(s, "stage_info");
  assert(r["upAxis"] == "Z" && r["metersPerUnit"] == 1.0);

  assert(!IsError(Call(s, "prim_create", {{"path", "/World"}, {"type_name", "Xform"}})));
  assert(!IsError(Call(s, "prim_create", {{"path", "/World/Mesh"}, {"type_name", "Mesh"}})));
  assert(!IsError(Call(s, "prim_create", {{"path", "/World/Cube"}, {"type_name", "Cube"}})));
  assert(IsError(Call(s, "prim_create", {{"path", "/World/1bad"}, {"type_name", "Xform"}})));

  r = Call(s, "attr_set", {{"path", "/World/Mesh"}, {"attr_name", "points"},
                           {"value", {{"type", "point3f[]"},
                                      {"value", json::array({json::array({0, 0, 0}),
                                                             json::array({1, 0, 0}),
                                                             json::array({0, 1, 0})})}}}});
  assert(r["success"] == true);
  r = Call(s, "attr_get", {{"path", "/World/Mesh"}, {"attr_name", "points"}});
  assert(r["hasValue"] == true);
  assert(r["value"]["type"] == "point3f[]" && r["value"]["count"] == 3);
  assert(r["value"]["value"][1] == json::array({1, 0, 0}));

  assert(!IsError(Call(s, "attr_set", {{"path", "/World/Mesh"}, {"attr_name", "subdivisionScheme"},
                                       {"uniform", true},
                                       {"value", {{"type", "token"}, {"value", "none"}}}})));
  assert(!IsError(Call(s, "attr_set", {{"path", "/World/Mesh"}, {"attr_name", "doubleSided"},
                                       {"value", {{"type", "bool"}, {"value", true}}}})));
  // A string value for a non-string type is a USDA literal.
  assert(!IsError(Call(s, "attr_set",
                       {{"path", "/World"}, {"attr_name", "xformOp:transform"},
                        {"value", {{"type", "matrix4d"},
                                   {"value", "( (1,0,0,0), (0,1,0,0), (0,0,1,0), (2,3,4,1) )"}}}})));
  r = Call(s, "attr_get", {{"path", "/World"}, {"attr_name", "xformOp:transform"}});
  assert(r["value"]["value"][3] == json::array({2, 3, 4, 1}));
  assert(IsError(Call(s, "attr_set", {{"path", "/World/Mesh"}, {"attr_name", "x"},
                                      {"value", {{"type", "float3"}, {"value", "(1, 2"}}}})));

  r = Call(s, "prim_get", {{"path", "/World/Mesh"}});
  bool saw_uniform = false;
  for (const json& a : r["prim"]["attributes"]) {
    if (a["name"] == "subdivisionScheme") saw_uniform = a["variability"] == "Uniform";
  }
  assert(saw_uniform);
  r = Call(s, "attr_list", {{"path", "/World/Mesh"}});
  bool saw_fallback = false;
  for (const json& a : r["attributes"]) saw_fallback |= a.value("schemaFallback", false);
  assert(saw_fallback);

  assert(!IsError(Call(s, "attr_block", {{"path", "/World/Mesh"}, {"attr_name", "doubleSided"}})));
  r = Call(s, "attr_get", {{"path", "/World/Mesh"}, {"attr_name", "doubleSided"}});
  assert(r["isBlocked"] == true);

  r = Call(s, "attr_connections", {{"path", "/World/Mesh"}, {"attr_name", "inputs:x"},
                                   {"add", "/World/Cube.outputs:y"}});
  assert(r["count"] == 1 && r["connections"][0] == "/World/Cube.outputs:y");

  r = Call(s, "prim_rename", {{"path", "/World/Cube"}, {"new_name", "Box"}});
  assert(r["path"] == "/World/Box");
  assert(!IsError(Call(s, "prim_get", {{"path", "/World/Box"}})));
  assert(IsError(Call(s, "prim_get", {{"path", "/World/Cube"}})));
  assert(IsError(Call(s, "prim_rename", {{"path", "/World/Box"}, {"new_name", "Mesh"}})));

  r = Call(s, "prim_list", {{"max_depth", 1}});
  assert(r["count"] == 1 && r["prims"][0]["children"].size() == 2);
  r = Call(s, "prim_list", {{"path", "/Nope"}});
  assert(r.contains("availableRootPrims"));

  // Composition arcs and variants.
  r = Call(s, "reference_add", {{"path", "/World/Mesh"}, {"asset_path", "ref.usda"},
                                {"prim_path", "/Asset"}, {"offset", 5.0}, {"scale", 2.0}});
  assert(r["success"] == true);
  r = Call(s, "reference_list", {{"path", "/World/Mesh"}});
  assert(r["count"] == 1);
  assert(r["references"][0]["asset_path"] == "ref.usda");
  assert(r["references"][0]["prim_path"] == "/Asset");
  assert(r["references"][0]["offset"] == 5.0 && r["references"][0]["scale"] == 2.0);
  assert(!IsError(Call(s, "payload_add", {{"path", "/World/Mesh"}, {"asset_path", "p.usdc"}})));
  assert(Call(s, "payload_list", {{"path", "/World/Mesh"}})["count"] == 1);
  assert(!IsError(Call(s, "inherit_add", {{"path", "/World/Mesh"}, {"prim_path", "/_class"}})));
  assert(!IsError(Call(s, "specialize_add", {{"path", "/World/Mesh"}, {"prim_path", "/_base"}})));
  r = Call(s, "prim_get_metadata", {{"path", "/World/Mesh"}});
  assert(r["metadata"]["inherits"].size() == 1 && r["metadata"]["specializes"].size() == 1);
  assert(!IsError(Call(s, "reference_clear", {{"path", "/World/Mesh"}})));
  assert(Call(s, "reference_list", {{"path", "/World/Mesh"}})["count"] == 0);

  assert(!IsError(Call(s, "variant_define", {{"path", "/World"}, {"variant_set", "shape"},
                                             {"variant_name", "round"}})));
  assert(!IsError(Call(s, "variant_define", {{"path", "/World"}, {"variant_set", "shape"},
                                             {"variant_name", "square"}})));
  assert(!IsError(Call(s, "variant_set_selection", {{"path", "/World"}, {"variant_set", "shape"},
                                                    {"variant", "square"}})));
  r = Call(s, "variant_get_selection", {{"path", "/World"}, {"variant_set", "shape"}});
  assert(r["selection"] == "square");
  r = Call(s, "variant_list_sets", {{"path", "/World"}});
  assert(r["count"] == 1 && r["variantSets"][0]["variants"].size() == 2);

  // Query, schemas, validation.
  r = Call(s, "query_prims_by_type", {{"type_name", "Mesh"}});
  assert(r["count"] == 1 && r["paths"][0] == "/World/Mesh");
  r = Call(s, "search", {{"query", "box"}});
  assert(r["byName"][0] == "/World/Box");
  r = Call(s, "schema_list_types");
  assert(r["count"].get<int>() > 20);
  r = Call(s, "schema_get_type", {{"type_name", "Mesh"}});
  bool saw_fvi = false;
  for (const json& a : r["attributes"]) saw_fvi |= a["name"] == "faceVertexIndices";
  assert(saw_fvi);
  assert(IsError(Call(s, "schema_get_type", {{"type_name", "NoSuchType"}})));
  r = Call(s, "usd_validate");
  assert(r.contains("ok") && r["source"] == "stage");
  r = Call(s, "usd_validate", {{"groups", json::array({"all"})}});
  assert(r["checked_groups"].size() > 1);

  // Serialization round trip through stage_load_data.
  r = Call(s, "stage_to_string");
  const std::string usda = r["usda"].get<std::string>();
  assert(usda.find("def Mesh \"Mesh\"") != std::string::npos);
  assert(usda.find("point3f[] points") != std::string::npos);
  r = Call(s, "stage_to_string", {{"format", "usdc"}});
  assert(r["length"].get<size_t>() > 0);
  r = Call(s, "usdz_pack");
  std::string usdz;
  assert(lightusd::mcp::DecodeBase64(r["data"].get<std::string>(), &usdz, nullptr));
  assert(usdz.compare(0, 2, "PK") == 0);

  Server s2;
  s2.CreateContext("t");
  // This is a raw serialization round-trip: the exported layer still carries
  // external arc targets (e.g. p.usdc) that are not resolvable in memory.
  // Load it uncomposed, as Authors/Editors expect from stage_load_data.
  r = Call(s2, "stage_load_data",
           {{"data", B64(usda)},
            {"format", "usda"},
            {"options", {{"doComposition", false}}}});
  assert(r["success"] == true && r["upAxis"] == "Z");
  r = Call(s2, "attr_get", {{"path", "/World/Mesh"}, {"attr_name", "points"}});
  assert(r["value"]["count"] == 3);

  // File-based load (native builds).
  r = Call(s2, "stage_load", {{"uri", usda_dir + "/xform-resetxformstack-001.usda"}});
  assert(r["success"] == true);
  assert(IsError(Call(s2, "stage_load", {{"uri", usda_dir + "/does-not-exist.usda"}})));
}

void TestLayersAndDiff() {
  Server s;
  s.CreateContext("t");
  const std::string a = "#usda 1.0\ndef Xform \"Root\" {\n  float size = 1\n  def Mesh \"M\" {}\n}\n";
  const std::string b = "#usda 1.0\ndef Xform \"Root\" {\n  float size = 2\n  def Mesh \"N\" {}\n}\n";
  json r = Call(s, "load_usd_layer_from_data", {{"name", "L1"}, {"data", B64(a)}});
  const std::string uuid = Text(r);
  assert(uuid.size() == 36);
  r = Call(s, "load_usd_layer_from_data", {{"name", "L1"}, {"data", B64(a)}});
  assert(Text(r) == uuid);  // same name, same layer slot
  assert(Text(Call(s, "to_usda", {{"name", "L1"}})).find("def Xform \"Root\"") !=
         std::string::npos);
  assert(Text(Call(s, "list_primspecs", {{"name", "L1"}})) == "Root");
  r = Call(s, "debug_primspec_dump", {{"uuid", uuid}, {"path", "/Root"}});
  assert(json::parse(Text(r))["children"].size() == 1);
  // Arc edits reach loaded layers when no stage holds the prim.
  assert(!IsError(Call(s, "reference_add", {{"path", "/Root"}, {"asset_path", "x.usda"}})));
  assert(Call(s, "reference_list", {{"path", "/Root"}})["layer"] == "L1");
  assert(Call(s, "usd_validate", {{"layer_uuid", uuid}})["source"] == "layer_uuid");
  Call(s, "load_usd_layer_from_data",
       {{"name", "L2"}, {"data", B64(b)}, {"description", "second"}});
  assert(Text(Call(s, "get_usd_description", {{"name", "L2"}})) == "second");
  assert(Call(s, "get_all_usd_descriptions")["content"].size() == 2);

  r = Call(s, "diff_open", {{"left", {{"data", B64(a)}, {"name", "a.usda"}}},
                            {"right", {{"data", B64(b)}, {"name", "b.usda"}}}});
  assert(!IsError(r));
  r = Call(s, "diff_summary");
  assert(!IsError(r));
  r = Call(s, "diff_paths");
  assert(!IsError(r));
  r = Call(s, "diff_prim", {{"path", "/Root"}});
  assert(!IsError(r));
  r = Call(s, "diff_tree");
  assert(!IsError(r));
  assert(Call(s, "diff_text")["text"].get<std::string>().find("size") != std::string::npos);
  assert(!IsError(Call(s, "diff_json")));
  assert(!IsError(Call(s, "diff_open", {{"left", {{"uuid", uuid}}},
                                        {"right", {{"data", B64(b)}}},
                                        {"flatten", true}})));
}

void TestAssetsAndResources() {
  Server s;
  s.CreateContext("t");
  json r = Call(s, "store_asset", {{"name", "chair"}, {"data", B64("chair-bytes")},
                                   {"description", "a chair"},
                                   {"preview", {{"data", B64("png")}, {"mimeType", "image/png"}}}});
  assert(!IsError(r));
  assert(!IsError(Call(s, "get_asset_description", {{"name", "chair"}})));
  assert(Call(s, "get_all_asset_descriptions")["content"].size() == 1);
  r = Call(s, "read_asset_preview", {{"name", "chair"}});
  assert(r["content"][0]["type"] == "image");
  assert(IsError(Call(s, "read_asset", {{"name", "chair"}})));  // not selected
  assert(!IsError(Call(s, "select_assets", {{"assets", json::array({{{"name", "chair"}}})}})));
  assert(!IsError(Call(s, "get_selected_assets")));
  assert(!IsError(Call(s, "read_asset", {{"name", "chair"}})));
  assert(!IsError(Call(s, "save_screenshot", {{"name", "shot"}, {"data", B64("img")},
                                              {"mimeType", "image/png"}})));
  assert(!IsError(Call(s, "list_screenshots")));
  assert(!IsError(Call(s, "read_screenshot", {{"name", "shot"}})));
  const json res = json::parse(s.ResourcesList());
  assert(res["resources"].size() == 1 && res["resources"][0]["name"] == "chair");
  assert(json::parse(s.ResourcesRead("chair"))["contents"].size() == 1);
  assert(json::parse(s.ResourcesRead("nope")).value("isError", false));
}

void TestJsonRpc() {
  Server s;
  auto rpc = [&](const json& m) {
    const std::string out = s.HandleJsonRpc(m.dump());
    return out.empty() ? json() : json::parse(out);
  };
  json r = rpc({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                {"params", {{"protocolVersion", "2025-06-18"}}}});
  assert(r["result"]["serverInfo"]["name"] == "lightusd-mcp");
  assert(r["result"]["capabilities"].contains("tools"));
  assert(rpc({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}).is_null());
  r = rpc({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
  assert(r["result"]["tools"].size() >= 55);
  r = rpc({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
           {"params", {{"name", "stage_new"}, {"arguments", json::object()}}}});
  assert(r["result"]["structuredContent"]["success"] == true);
  assert(r["result"]["content"][0]["type"] == "text");
  r = rpc({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"},
           {"params", {{"name", "prim_get"}, {"arguments", {{"path", "/Missing"}}}}}});
  assert(r["result"]["isError"] == true);
  r = rpc({{"jsonrpc", "2.0"}, {"id", 5}, {"method", "bogus"}});
  assert(r["error"]["code"] == -32601);
  assert(json::parse(s.HandleJsonRpc("{not json"))["error"]["code"] == -32700);
  r = rpc({{"jsonrpc", "2.0"}, {"id", 6}, {"method", "ping"}});
  assert(r["result"].is_object());
  // Untrusted arguments: wrong types become tool errors, never a crash.
  r = rpc({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"},
           {"params", {{"name", "prim_list"}, {"arguments", {{"max_depth", "deep"}}}}}});
  assert(r["result"]["isError"] == true);
  r = rpc({{"jsonrpc", "2.0"}, {"id", 8}, {"method", "tools/call"},
           {"params", {{"name", "store_asset"}, {"arguments", {{"name", 5}, {"data", "aGk="}}}}}});
  assert(r["result"]["isError"] == true);
  r = rpc({{"jsonrpc", "2.0"}, {"id", 9}, {"method", "tools/call"}, {"params", "oops"}});
  assert(r["error"]["code"] == -32602 && r["id"] == 9);
  assert(json::parse(s.ToolsCall("attr_set", "{\"path\": 1}")).value("isError", false));
}


// Physics tools: a small inline MJCF through robot_convert, inspect, validate and the MJCF export.
const char* kRobotMjcf = R"(<mujoco model="arm">
  <compiler angle="radian"/>
  <option timestep="0.004" integrator="RK4"/>
  <worldbody>
    <geom name="floor" type="plane" size="0 0 0.05"/>
    <body name="base" pos="0 0 0.5">
      <geom name="base_geom" type="box" size="0.1 0.1 0.1" mass="2"/>
      <site name="tip" pos="0 0 0.1" size="0.01"/>
      <body name="link" pos="0 0 0.2">
        <joint name="shoulder" type="hinge" axis="0 1 0" range="-1 1" damping="0.3"/>
        <geom name="link_geom" type="capsule" size="0.03 0.1" mass="1"/>
      </body>
    </body>
  </worldbody>
  <actuator><position name="motor" joint="shoulder" kp="50" ctrlrange="-1 1"/></actuator>
</mujoco>)";

void TestPhysicsTools() {
  Server s;
  s.CreateContext("p");
  // No stage yet.
  assert(IsError(Call(s, "physics_inspect")));
  assert(IsError(Call(s, "physics_export_mjcf")));

  // Bad arguments are tool errors.
  assert(IsError(Call(s, "robot_convert")));
  assert(IsError(Call(s, "robot_convert", {{"uri", "a.xml"}, {"text", "<mujoco/>"}})));
  assert(IsError(Call(s, "robot_convert", {{"text", kRobotMjcf}, {"profile", "bogus"}})));
  assert(IsError(Call(s, "robot_convert", {{"text", kRobotMjcf}, {"input_format", "sdf"}})));
  assert(IsError(Call(s, "robot_convert", {{"uri", "/nonexistent/robot.urdf"}})));

  json r = Call(s, "robot_convert", {{"text", kRobotMjcf}, {"name", "arm.xml"}});
  assert(!IsError(r));
  assert(r["success"] == true && r["input_format"] == "mjcf" && r["profile"] == "newton");
  assert(r["links"].get<int>() == 2 && r["joints"].get<int>() == 1 && r["actuators"].get<int>() == 1);
  assert(r["collision_shapes"].get<int>() == 3);

  r = Call(s, "physics_inspect", {{"include_properties", false}});
  assert(!IsError(r));
  assert(r["counts"]["rigid_bodies"].get<int>() >= 2);
  assert(r["counts"]["joints"].get<int>() >= 1 && r["counts"]["actuators"].get<int>() == 1);
  assert(r["counts"]["colliders"].get<int>() >= 3);
  r = Call(s, "physics_inspect", {{"groups", json::array({"actuators"})}});
  assert(r["returned"].get<int>() == 1 && r["truncated"] == false);
  const json& motor = r["records"][0];
  assert(motor["type"] == "MjcActuator" && motor["groups"][0] == "actuators");
  assert(motor["properties"].contains("mjc:gainPrm"));
  assert(motor["relationships"]["mjc:target"][0].get<std::string>().find("/Joints/") != std::string::npos);
  // property filter and limit
  r = Call(s, "physics_inspect", {{"groups", json::array({"joints"})}, {"property_prefix", "physics:lower"}, {"limit", 1}});
  assert(r["returned"].get<int>() == 1 && r["matched"].get<int>() >= 1);
  for (auto& kv : r["records"][0]["properties"].items()) assert(kv.key().compare(0, 13, "physics:lower") == 0);
  r = Call(s, "physics_inspect", {{"groups", json::array({"joints"})}, {"limit", 0}});
  assert(r["returned"].get<int>() == 0 && r["truncated"] == true);
  r = Call(s, "physics_inspect", {{"path_prefix", "/World/Links/base"}, {"include_properties", false}});
  for (const json& rec : r["records"]) assert(rec["path"].get<std::string>().compare(0, 17, "/World/Links/base") == 0);
  assert(IsError(Call(s, "physics_inspect", {{"groups", json::array({"nonsense"})}})));
  assert(IsError(Call(s, "physics_inspect", {{"limit", -1}})));
  assert(IsError(Call(s, "physics_inspect", {{"time", "now"}})));

  r = Call(s, "physics_validate");
  assert(!IsError(r));
  assert(r["checked_groups"].size() == 1 && r["checked_groups"][0] == "physics");
  assert(r["ok"] == true && r.contains("by_rule") && r["error_count"].get<int>() == 0);

  r = Call(s, "physics_export_mjcf");
  assert(!IsError(r));
  const std::string xml = r["xml"].get<std::string>();
  assert(xml.find("<body name=\"base\"") != std::string::npos);
  assert(xml.find("type=\"hinge\"") != std::string::npos && xml.find("range=\"-1 1\"") != std::string::npos);
  assert(xml.find("<general name=\"motor\" joint=\"shoulder\"") != std::string::npos && xml.find("gainprm=\"50 ") != std::string::npos);
  assert(xml.find("integrator=\"RK4\"") != std::string::npos && xml.find("timestep=\"0.004\"") != std::string::npos);
  assert(r["bodies"].get<int>() == 2 && r["actuators"].get<int>() == 1);
  assert(IsError(Call(s, "physics_export_mjcf", {{"mesh_dir", "../escape"}})));
  assert(IsError(Call(s, "physics_export_mjcf", {{"output_dir", 5}})));
  r = Call(s, "physics_export_mjcf", {{"include_xml", false}});
  assert(!r.contains("xml") && r["xml_bytes"].get<int>() > 100);

  // simulation data tools on the same session robot
  r = Call(s, "physics_randomize", {{"ranges", {{"mass", {0.5, 2.0}}}}, {"count", 3}, {"seed", 4}});
  assert(!IsError(r));
  assert(r["values"].size() == 3 && !r["parameters"].empty() && r["layers"].size() == 3);
  const json again = Call(s, "physics_randomize", {{"ranges", {{"mass", {0.5, 2.0}}}}, {"count", 3}, {"seed", 4}});
  assert(again["values"] == r["values"]);
  assert(IsError(Call(s, "physics_randomize")));
  assert(IsError(Call(s, "physics_randomize", {{"ranges", {{"nope", {1, 2}}}}})));
  assert(IsError(Call(s, "physics_randomize", {{"ranges", {{"mass", {2.0, 1.0}}}}})));
  assert(IsError(Call(s, "physics_randomize", {{"ranges", {{"mass", {1.0, 2.0}}}}, {"count", 100000}})));
  // textures alone are a valid request (this robot has none, so there is nothing to draw)
  const json tex = Call(s, "physics_randomize", {{"textures", {"./a.png"}}});
  assert(!IsError(tex) && tex["parameters"].empty() && !tex["warnings"].empty());
  assert(IsError(Call(s, "physics_randomize", {{"textures", {1}}})));
  assert(IsError(Call(s, "physics_randomize", {{"textures", {"a@b.png"}}})));

  r = Call(s, "sensor_cast", {{"mode", "lidar"}, {"sensor", "/World/Links/base"}, {"azimuth_count", 8}, {"range_min", 0.0}});
  assert(!IsError(r));
  assert(r["rays"].get<int>() == 8 && r.contains("points"));
  assert(IsError(Call(s, "sensor_cast", {{"mode", "sonar"}})));
  assert(IsError(Call(s, "sensor_cast", {{"mode", "rangefinder"}, {"sites", json::array({"/World/none"})}})));
  assert(IsError(Call(s, "sensor_cast", {{"mode", "camera"}, {"camera", "/World/Links/base"}})));
  assert(IsError(Call(s, "sensor_cast", {{"mode", "lidar"}, {"sensor", "/World/Links/base"}, {"azimuth_count", 100000},
                                         {"elevations", json::array({0, 1, 2})}})));

  r = Call(s, "episode_layer", {{"csv", "time,shoulder\n0,0\n1,0.5\n"}, {"fps", 10}});
  assert(!IsError(r));
  assert(r["frames"].get<int>() == 2 && r["end_time_code"].get<double>() == 10.0);
  assert(r["layer"].get<std::string>().find("state:angular:physics:position.timeSamples") != std::string::npos);
  assert(IsError(Call(s, "episode_layer", {{"csv", "time,nope\n0,1\n"}})));
  assert(IsError(Call(s, "episode_layer")));

  r = Call(s, "collision_decompose");
  assert(!IsError(r));
  assert(r.contains("meshes") && r.contains("layer"));
  assert(IsError(Call(s, "collision_decompose", {{"concavity", 0}})));

  // File round trip: robot_convert from a URDF file with a mesh, export to a directory.
  const std::string dir = "mcp_physics_test_out";
  {
    std::ofstream f(dir + ".urdf");
    f << "<robot name=\"r\"><link name=\"base\"><inertial><mass value=\"1\"/><inertia ixx=\"0.1\" ixy=\"0\" ixz=\"0\" "
         "iyy=\"0.1\" iyz=\"0\" izz=\"0.1\"/></inertial><collision><geometry><box size=\"1 1 1\"/></geometry></collision></link>"
         "<link name=\"arm\"><inertial><mass value=\"1\"/><inertia ixx=\"0.1\" ixy=\"0\" ixz=\"0\" iyy=\"0.1\" iyz=\"0\" "
         "izz=\"0.1\"/></inertial><collision><geometry><sphere radius=\"0.1\"/></geometry></collision></link>"
         "<joint name=\"j\" type=\"revolute\"><parent link=\"base\"/><child link=\"arm\"/><origin xyz=\"0 0 1\"/>"
         "<axis xyz=\"0 1 0\"/><limit lower=\"-1\" upper=\"1\" effort=\"5\" velocity=\"2\"/></joint></robot>";
  }
  r = Call(s, "robot_convert", {{"uri", dir + ".urdf"}, {"profile", "openusd"}});
  assert(!IsError(r) && r["input_format"] == "urdf" && r["profile"] == "openusd" && r["joints"].get<int>() == 1);
  r = Call(s, "physics_export_mjcf", {{"output_dir", dir}, {"file_name", "robot.xml"}, {"include_xml", false}});
  assert(!IsError(r) && r["written"].back().get<std::string>() == dir + "/robot.xml");
  {
    std::ifstream f(dir + "/robot.xml");
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    assert(text.find("<joint name=\"j\" type=\"hinge\"") != std::string::npos);
  }
  assert(IsError(Call(s, "physics_export_mjcf", {{"output_dir", dir}, {"file_name", "sub/robot.xml"}})));
  std::remove((dir + "/robot.xml").c_str());
  std::remove((dir + ".urdf").c_str());
  rmdir(dir.c_str());

  // A stage without physics: the export says so, inspect reports empty groups.
  assert(!IsError(Call(s, "stage_new")));
  assert(IsError(Call(s, "physics_export_mjcf")));
  r = Call(s, "physics_inspect");
  assert(r["record_count"].get<int>() == 0);

  // validate finds a real problem: a joint that points at a body that is not a rigid body
  const std::string bad =
      "#usda 1.0\n(\n    defaultPrim = \"W\"\n)\ndef Xform \"W\"\n{\n"
      "    def Xform \"a\" (\n        prepend apiSchemas = [\"PhysicsRigidBodyAPI\"]\n    )\n    {\n    }\n"
      "    def PhysicsRevoluteJoint \"j\"\n    {\n        rel physics:body0 = </W/a>\n"
      "        rel physics:body1 = </W/missing>\n    }\n}\n";
  r = Call(s, "stage_load_data", {{"data", B64(bad)}});
  assert(!IsError(r));
  r = Call(s, "physics_validate");
  assert(!IsError(r));
  assert(r["ok"] == false && r["error_count"].get<int>() == 1);
  assert(r["by_rule"][0]["rule_id"] == "physics.joint.bodyTarget" && r["by_rule"][0]["count"].get<int>() == 1);
  assert(r["issues"][0]["location"] == "/W/j");
  r = Call(s, "physics_validate", {{"max_issues", 0}});
  assert(r["issues"].empty() && r["issues_truncated"] == true && r["issues_total"].get<int>() == 1);

  // sim-readiness lint on the same stage: the dangling body1 is an error, the scene is missing, and the score drops
  assert(!r.contains("simready"));
  r = Call(s, "physics_validate", {{"simready", true}});
  assert(!IsError(r) && r.contains("simready"));
  const json& sim = r["simready"];
  assert(sim["errors"].get<int>() >= 2 && sim["score"].get<int>() < 100 && sim["bodies"].get<int>() == 1);
  bool dangling = false, no_scene = false;
  for (const json& i : sim["issues"]) {
    dangling = dangling || (i["rule_id"] == "simready.joint.bodies" && i["severity"] == "error" && i["location"] == "/W/j");
    no_scene = no_scene || i["rule_id"] == "simready.scene.missing";
  }
  assert(dangling && no_scene);
  assert(sim["issues"][0]["severity"] == "error");  // most severe first
  assert(IsError(Call(s, "physics_validate", {{"simready", true}, {"data", B64(bad)}})));
}

}  // namespace

int main(int argc, char** argv) {
  const std::string usda_dir = argc > 1 ? argv[1] : "tests/usda";
  TestSessionsAndToolList();
  TestStageAndAttributes(usda_dir);
  TestLayersAndDiff();
  TestAssetsAndResources();
  TestJsonRpc();
  TestPhysicsTools();
  std::printf("next MCP server tests: PASSED\n");
  return 0;
}
