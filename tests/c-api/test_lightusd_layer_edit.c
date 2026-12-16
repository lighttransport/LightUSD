/* SPDX-License-Identifier: Apache-2.0
 * C API layer-authoring tests: sublayer list editing, customLayerData
 * setters, layer stitching, sublayer squashing and layer-stack edit targets.
 *
 * Usage: test_lightusd_layer_edit <scratch-dir> [--dump-stitch <out.usda>]
 * --dump-stitch writes the stitched fixture (strong STITCH_STRONG over weak
 * STITCH_WEAK) for the optional pxr UsdUtilsStitchLayers comparison.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lightusd-c.h"

#define CHECK_OK(expr)                                                    \
  do {                                                                    \
    lightusd_status st_ = (expr);                                         \
    if (st_ != LIGHTUSD_OK) {                                             \
      fprintf(stderr, "FAIL %s:%d: %s -> %d (%s)\n", __FILE__, __LINE__,  \
              #expr, (int)st_, lightusd_last_error());                    \
      return 1;                                                           \
    }                                                                     \
  } while (0)

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      return 1;                                                           \
    }                                                                     \
  } while (0)

static const char* g_dir = ".";

static lightusd_stage* LoadText(const char* text) {
  lightusd_load_options opts;
  lightusd_load_options_init(&opts);
  opts.composed = 0;
  lightusd_stage* stage = NULL;
  if (lightusd_stage_load_from_memory((const uint8_t*)text, strlen(text),
                                      &opts, &stage) != LIGHTUSD_OK) {
    fprintf(stderr, "load failed: %s\n", lightusd_last_error());
    return NULL;
  }
  return stage;
}

static char* ExportUsda(const lightusd_stage* stage) {
  lightusd_string* s = NULL;
  if (lightusd_stage_export_usda(stage, &s) != LIGHTUSD_OK) return NULL;
  lightusd_sv v = lightusd_string_view(s);
  char* out = (char*)malloc(v.len + 1);
  memcpy(out, v.data, v.len);
  out[v.len] = 0;
  lightusd_string_destroy(s);
  return out;
}

/* Re-load the stage after a USDA or USDC round trip. */
static lightusd_stage* RoundTrip(const lightusd_stage* stage, int usdc) {
  lightusd_string* s = NULL;
  lightusd_status st = usdc ? lightusd_stage_export_usdc(stage, &s)
                            : lightusd_stage_export_usda(stage, &s);
  if (st != LIGHTUSD_OK) return NULL;
  lightusd_sv v = lightusd_string_view(s);
  lightusd_load_options opts;
  lightusd_load_options_init(&opts);
  opts.composed = 0;
  lightusd_stage* out = NULL;
  st = lightusd_stage_load_from_memory((const uint8_t*)v.data, v.len, &opts,
                                       &out);
  lightusd_string_destroy(s);
  return st == LIGHTUSD_OK ? out : NULL;
}

static int WriteFile(const char* name, const char* text, char* path,
                     size_t cap) {
  snprintf(path, cap, "%s/%s", g_dir, name);
  FILE* f = fopen(path, "wb");
  if (!f) return 0;
  fputs(text, f);
  fclose(f);
  return 1;
}

static int Contains(const char* hay, const char* needle) {
  return hay && strstr(hay, needle) != NULL;
}

/* Text after the layer header, for exact comparisons. */
static int ExpectUsda(const lightusd_stage* stage, const char* expected) {
  char* text = ExportUsda(stage);
  if (!text) return 0;
  const int ok = strcmp(text, expected) == 0;
  if (!ok) {
    fprintf(stderr, "---- expected ----\n%s---- actual ----\n%s----\n",
            expected, text);
  }
  free(text);
  return ok;
}

/* ------------------------------------------------------------ */

static int test_sublayer_editing(void) {
  lightusd_stage* stage = LoadText(
      "#usda 1.0\n(\n    subLayers = [\n        @a.usda@ (offset = 10),\n"
      "        @b.usda@ (offset = 20; scale = 2)\n    ]\n)\n");
  CHECK(stage);
  CHECK_OK(lightusd_stage_insert_sublayer_path(stage, 0, "first.usda"));
  CHECK_OK(lightusd_stage_insert_sublayer_path(stage, 3, "last.usda"));
  CHECK(lightusd_stage_insert_sublayer_path(stage, 9, "x.usda") ==
        LIGHTUSD_ERR_INVALID_ARG);
  CHECK_OK(lightusd_stage_add_sublayer_path(stage, "appended.usda"));
  lightusd_strlist* list = NULL;
  CHECK_OK(lightusd_stage_sublayers(stage, &list));
  CHECK(lightusd_strlist_size(list) == 5);
  CHECK(strcmp(lightusd_strlist_get(list, 0).data, "first.usda") == 0);
  CHECK(strcmp(lightusd_strlist_get(list, 1).data, "a.usda") == 0);
  CHECK(strcmp(lightusd_strlist_get(list, 3).data, "last.usda") == 0);
  lightusd_strlist_destroy(list);
  /* Offsets stay attached to their entries. */
  char* text = ExportUsda(stage);
  CHECK(Contains(text, "@first.usda@,"));
  CHECK(Contains(text, "@a.usda@ (offset = 10)"));
  CHECK(Contains(text, "@b.usda@ (offset = 20; scale = 2)"));
  free(text);

  CHECK_OK(lightusd_stage_remove_sublayer_path(stage, "a.usda"));
  CHECK(lightusd_stage_remove_sublayer_path(stage, "a.usda") ==
        LIGHTUSD_ERR_NOT_FOUND);
  CHECK_OK(lightusd_stage_remove_sublayer(stage, 0));
  CHECK(lightusd_stage_remove_sublayer(stage, 7) == LIGHTUSD_ERR_INVALID_ARG);
  text = ExportUsda(stage);
  CHECK(!Contains(text, "a.usda@ (offset = 10)"));
  CHECK(Contains(text, "@b.usda@ (offset = 20; scale = 2)"));
  CHECK(!Contains(text, "first.usda"));
  free(text);

  /* Both writers keep the edited list and the offsets. */
  for (int usdc = 0; usdc < 2; ++usdc) {
    lightusd_stage* rt = RoundTrip(stage, usdc);
    CHECK(rt);
    CHECK_OK(lightusd_stage_sublayers(rt, &list));
    CHECK(lightusd_strlist_size(list) == 3);
    CHECK(strcmp(lightusd_strlist_get(list, 0).data, "b.usda") == 0);
    CHECK(strcmp(lightusd_strlist_get(list, 2).data, "appended.usda") == 0);
    lightusd_strlist_destroy(list);
    text = ExportUsda(rt);
    CHECK(Contains(text, "@b.usda@ (offset = 20; scale = 2)"));
    free(text);
    lightusd_stage_destroy(rt);
  }

  const char* paths[] = {"x.usda", "y.usda"};
  CHECK_OK(lightusd_stage_set_sublayer_paths(stage, paths, 2));
  text = ExportUsda(stage);
  CHECK(Contains(text, "@x.usda@,") && Contains(text, "@y.usda@"));
  CHECK(!Contains(text, "offset"));
  free(text);
  /* Explicit empty list stays authored. */
  CHECK_OK(lightusd_stage_set_sublayer_paths(stage, NULL, 0));
  text = ExportUsda(stage);
  CHECK(Contains(text, "subLayers = []"));
  free(text);
  lightusd_stage_destroy(stage);
  return 0;
}

static int CheckCustomLayerData(const lightusd_stage* stage) {
  lightusd_dict_ref root;
  CHECK_OK(lightusd_stage_custom_layer_data(stage, &root));
  CHECK(root._dict);
  lightusd_value_view v;
  lightusd_dict_ref sub;
  CHECK_OK(lightusd_dict_find(root, "flag", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_BOOL && *(const uint8_t*)v.data == 1);
  CHECK_OK(lightusd_dict_find(root, "count", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_INT && *(const int32_t*)v.data == 42);
  CHECK_OK(lightusd_dict_find(root, "scale", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_DOUBLE && *(const double*)v.data == 2.5);
  CHECK_OK(lightusd_dict_find(root, "name", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_STRING);
  CHECK_OK(lightusd_dict_find(root, "lattixsi", &v, NULL, &sub));
  CHECK(v.type == LIGHTUSD_TYPE_DICTIONARY && sub._dict);
  CHECK_OK(lightusd_dict_find(sub, "kind", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_TOKEN);
  lightusd_dict_ref edit;
  CHECK_OK(lightusd_dict_find(sub, "edit", &v, NULL, &edit));
  CHECK_OK(lightusd_dict_find(edit, "source", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_ASSET_PATH);
  CHECK_OK(lightusd_dict_find(edit, "ids", &v, NULL, NULL));
  CHECK(v.type == LIGHTUSD_TYPE_INT && v.is_array && v.count == 3);
  CHECK(lightusd_dict_find(edit, "gone", &v, NULL, NULL) == LIGHTUSD_ERR_NOT_FOUND);
  CHECK(lightusd_dict_find(root, "temp", &v, NULL, NULL) == LIGHTUSD_ERR_NOT_FOUND);
  return 0;
}

static int test_custom_layer_data(void) {
  lightusd_stage* stage = NULL;
  CHECK_OK(lightusd_stage_create(&stage));
  const uint8_t flag = 1;
  const int32_t count = 42;
  const double scale = 2.5;
  const int32_t ids[] = {1, 2, 3};
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "flag", LIGHTUSD_TYPE_BOOL, &flag, 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "count", LIGHTUSD_TYPE_INT, &count, 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "scale", LIGHTUSD_TYPE_DOUBLE, &scale, 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "name", LIGHTUSD_TYPE_STRING, "asset \"1\"", 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "temp", LIGHTUSD_TYPE_INT, &count, 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "lattixsi.kind", LIGHTUSD_TYPE_TOKEN, "edit", 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "lattixsi.edit.source", LIGHTUSD_TYPE_ASSET_PATH, "./src.usda", 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "lattixsi.edit.ids", LIGHTUSD_TYPE_INT, ids, 3));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "lattixsi.edit.gone", LIGHTUSD_TYPE_INT, &count, 1));
  CHECK_OK(lightusd_stage_set_custom_layer_data(stage, "empty", LIGHTUSD_TYPE_DICTIONARY, NULL, 0));
  /* Errors leave the data unchanged. */
  CHECK(lightusd_stage_set_custom_layer_data(stage, "count.x", LIGHTUSD_TYPE_INT, &count, 1) ==
        LIGHTUSD_ERR_TYPE_MISMATCH);
  CHECK(lightusd_stage_set_custom_layer_data(stage, "a..b", LIGHTUSD_TYPE_INT, &count, 1) ==
        LIGHTUSD_ERR_INVALID_ARG);
  CHECK_OK(lightusd_stage_remove_custom_layer_data(stage, "temp"));
  CHECK_OK(lightusd_stage_remove_custom_layer_data(stage, "lattixsi.edit.gone"));
  CHECK(lightusd_stage_remove_custom_layer_data(stage, "lattixsi.nope") ==
        LIGHTUSD_ERR_NOT_FOUND);
  CHECK(CheckCustomLayerData(stage) == 0);
  for (int usdc = 0; usdc < 2; ++usdc) {
    lightusd_stage* rt = RoundTrip(stage, usdc);
    CHECK(rt);
    if (CheckCustomLayerData(rt) != 0) {
      fprintf(stderr, "customLayerData round trip failed (%s)\n",
              usdc ? "usdc" : "usda");
      return 1;
    }
    char* text = ExportUsda(rt);
    CHECK(Contains(text, "dictionary empty = {"));
    CHECK(Contains(text, "string name = \"asset \\\"1\\\"\""));
    free(text);
    lightusd_stage_destroy(rt);
  }
  lightusd_stage_destroy(stage);
  return 0;
}

/* ------------------------------------------------------------ */

static const char* STITCH_STRONG =
    "#usda 1.0\n"
    "(\n"
    "    customLayerData = {\n"
    "        string a = \"s\"\n"
    "        dictionary d = {\n"
    "            int x = 1\n"
    "        }\n"
    "    }\n"
    "    subLayers = [\n"
    "        @s1.usda@\n"
    "    ]\n"
    "    upAxis = \"Z\"\n"
    ")\n"
    "\n"
    "over \"A\" (\n"
    "    prepend apiSchemas = [\"X\"]\n"
    "    prepend references = @r1.usda@\n"
    ")\n"
    "{\n"
    "    double t.timeSamples = {\n"
    "        1: 10,\n"
    "        2: 20,\n"
    "    }\n"
    "    double v = 1\n"
    "    prepend rel r = </A/x>\n"
    "    float w.connect = </A/C.out>\n"
    "\n"
    "    def \"S\"\n"
    "    {\n"
    "    }\n"
    "}\n"
    "\n"
    "def \"V\" (\n"
    "    variants = {\n"
    "        string look = \"red\"\n"
    "    }\n"
    "    prepend variantSets = \"look\"\n"
    ")\n"
    "{\n"
    "    variantSet \"look\" = {\n"
    "        \"red\" {\n"
    "            double c = 1\n"
    "\n"
    "        }\n"
    "    }\n"
    "}\n";

static const char* STITCH_WEAK =
    "#usda 1.0\n"
    "(\n"
    "    customLayerData = {\n"
    "        string a = \"w\"\n"
    "        string b = \"w\"\n"
    "        dictionary d = {\n"
    "            int y = 2\n"
    "        }\n"
    "    }\n"
    "    metersPerUnit = 1\n"
    "    subLayers = [\n"
    "        @s1.usda@,\n"
    "        @w1.usda@\n"
    "    ]\n"
    "    upAxis = \"Y\"\n"
    ")\n"
    "\n"
    "def Xform \"A\" (\n"
    "    apiSchemas = [\"Y\", \"Z\"]\n"
    "    customData = {\n"
    "        string note = \"weak\"\n"
    "    }\n"
    "    kind = \"component\"\n"
    "    delete references = @r1.usda@\n"
    "    append references = @r2.usda@\n"
    ")\n"
    "{\n"
    "    double t.timeSamples = {\n"
    "        2: 99,\n"
    "        3: 30,\n"
    "    }\n"
    "    double u = 5\n"
    "    double v = 2\n"
    "    append rel r = </A/y>\n"
    "    float w.connect = </A/D.out>\n"
    "\n"
    "    def \"C\"\n"
    "    {\n"
    "        float out = 3\n"
    "    }\n"
    "}\n"
    "\n"
    "def \"B\"\n"
    "{\n"
    "}\n"
    "\n"
    "over \"V\" (\n"
    "    variants = {\n"
    "        string look = \"blue\"\n"
    "    }\n"
    "    prepend variantSets = \"look\"\n"
    ")\n"
    "{\n"
    "    variantSet \"look\" = {\n"
    "        \"blue\" {\n"
    "            double c = 2\n"
    "\n"
    "        }\n"
    "        \"red\" {\n"
    "            double c = 9\n"
    "            double d = 4\n"
    "\n"
    "        }\n"
    "    }\n"
    "}\n";

static const char* STITCH_EXPECTED =
    "#usda 1.0\n"
    "(\n"
    "    customLayerData = {\n"
    "        string a = \"s\"\n"
    "        string b = \"w\"\n"
    "        dictionary d = {\n"
    "            int x = 1\n"
    "            int y = 2\n"
    "        }\n"
    "    }\n"
    "    metersPerUnit = 1\n"
    "    subLayers = [\n"
    "        @s1.usda@,\n"
    "        @w1.usda@,\n"
    "    ]\n"
    "    upAxis = \"Z\"\n"
    ")\n"
    "\n"
    "def Xform \"A\" (\n"
    "    kind = \"component\"\n"
    "    apiSchemas = [\"X\", \"Y\", \"Z\"]\n"
    "    customData = {\n"
    "        string note = \"weak\"\n"
    "    }\n"
    "    prepend references = @r1.usda@\n"
    "    append references = @r2.usda@\n"
    ")\n"
    "{\n"
    "    prepend rel r = </A/x>\n"
    "    append rel r = </A/y>\n"
    "    double t.timeSamples = {\n"
    "        1: 10,\n"
    "        2: 20,\n"
    "        3: 30,\n"
    "    }\n"
    "    double u = 5\n"
    "    double v = 1\n"
    "    float w.connect = </A/C.out>\n"
    "\n"
    "    def \"S\"\n"
    "    {\n"
    "    }\n"
    "\n"
    "    def \"C\"\n"
    "    {\n"
    "        float out = 3\n"
    "    }\n"
    "}\n"
    "\n"
    "def \"V\" (\n"
    "    variants = {\n"
    "        string look = \"red\"\n"
    "    }\n"
    "    prepend variantSets = \"look\"\n"
    ")\n"
    "{\n"
    "\n"
    "    variantSet \"look\" = {\n"
    "        \"red\" {\n"
    "            double c = 1\n"
    "            double d = 4\n"
    "        }\n"
    "        \"blue\" {\n"
    "            double c = 2\n"
    "        }\n"
    "    }\n"
    "}\n"
    "\n"
    "def \"B\"\n"
    "{\n"
    "}\n"
    "\n";

static int test_stitch(int dump) {
  lightusd_stage* strong = LoadText(STITCH_STRONG);
  lightusd_stage* weak = LoadText(STITCH_WEAK);
  CHECK(strong && weak);
  lightusd_string* warnings = NULL;
  CHECK_OK(lightusd_stage_stitch_layer(strong, weak, &warnings));
  CHECK(warnings == NULL);
  CHECK(lightusd_stage_stitch_layer(strong, strong, NULL) ==
        LIGHTUSD_ERR_INVALID_ARG);
  if (dump) {
    char path[1024];
    char* text = ExportUsda(strong);
    CHECK(text);
    CHECK(WriteFile("stitch_strong.usda", STITCH_STRONG, path, sizeof path));
    CHECK(WriteFile("stitch_weak.usda", STITCH_WEAK, path, sizeof path));
    CHECK(WriteFile("stitch_ours.usda", text, path, sizeof path));
    free(text);
    return 0;
  }
  CHECK(ExpectUsda(strong, STITCH_EXPECTED));
  /* Both writers keep the stitched result. */
  for (int usdc = 0; usdc < 2; ++usdc) {
    lightusd_stage* rt = RoundTrip(strong, usdc);
    CHECK(rt);
    if (!ExpectUsda(rt, STITCH_EXPECTED)) {
      fprintf(stderr, "stitch round trip differs (%s)\n", usdc ? "usdc" : "usda");
      return 1;
    }
    lightusd_stage_destroy(rt);
  }
  lightusd_stage_destroy(strong);

  /* Same stitch with both inputs read back from USDC (crate variant holders,
   * crate list-op encodings). */
  {
    lightusd_stage* s0 = LoadText(STITCH_STRONG);
    lightusd_stage* sc = RoundTrip(s0, 1);
    lightusd_stage* wc = RoundTrip(weak, 1);
    CHECK(s0 && sc && wc);
    CHECK_OK(lightusd_stage_stitch_layer(sc, wc, &warnings));
    CHECK(warnings == NULL);
    CHECK(ExpectUsda(sc, STITCH_EXPECTED));
    lightusd_stage_destroy(s0);
    lightusd_stage_destroy(sc);
    lightusd_stage_destroy(wc);
  }

  /* Non-combinable list ops are reported, strong is kept. */
  strong = LoadText("#usda 1.0\ndef \"P\" (\n    add references = @a.usda@\n)\n{\n}\n");
  lightusd_stage_destroy(weak);
  weak = LoadText("#usda 1.0\ndef \"P\" (\n    prepend references = @b.usda@\n)\n{\n}\n");
  CHECK(strong && weak);
  CHECK_OK(lightusd_stage_stitch_layer(strong, weak, &warnings));
  CHECK(warnings);
  CHECK(Contains(lightusd_string_view(warnings).data, "references"));
  lightusd_string_destroy(warnings);
  char* text = ExportUsda(strong);
  CHECK(Contains(text, "add references = @a.usda@"));
  CHECK(!Contains(text, "b.usda"));
  free(text);
  lightusd_stage_destroy(strong);
  lightusd_stage_destroy(weak);
  return 0;
}

/* ------------------------------------------------------------ */

static int test_squash(void) {
  char root[1024], a[1024], b[1024], nested[1024];
  CHECK(WriteFile("le_sq_nested.usda",
                  "#usda 1.0\ndef \"N\"\n{\n    double n = 1\n}\n",
                  nested, sizeof nested));
  CHECK(WriteFile("le_sq_a.usda",
                  "#usda 1.0\n(\n    subLayers = [@le_sq_nested.usda@]\n)\n"
                  "over \"W\"\n{\n    double x = 1\n"
                  "    double t.timeSamples = {\n        0: 1,\n    }\n}\n",
                  a, sizeof a));
  CHECK(WriteFile("le_sq_b.usda",
                  "#usda 1.0\ndef Xform \"W\" (\n"
                  "    prepend references = @missing.usda@\n)\n{\n"
                  "    double x = 2\n    double y = 3\n}\n",
                  b, sizeof b));
  CHECK(WriteFile("le_sq_root.usda",
                  "#usda 1.0\n(\n    subLayers = [\n"
                  "        @le_sq_a.usda@ (offset = 10),\n"
                  "        @le_sq_b.usda@\n    ]\n)\n"
                  "def \"Root\"\n{\n}\n",
                  root, sizeof root));
  lightusd_load_options opts;
  lightusd_load_options_init(&opts);
  opts.composed = 0;
  lightusd_stage* stage = NULL;
  CHECK_OK(lightusd_stage_load(root, &opts, &stage));
  lightusd_string* warnings = NULL;
  CHECK_OK(lightusd_stage_squash_sublayers(stage, &warnings));
  CHECK(warnings == NULL);
  CHECK(ExpectUsda(stage,
      "#usda 1.0\n"
      "\n"
      "def \"Root\"\n"
      "{\n"
      "}\n"
      "\n"
      "def Xform \"W\" (\n"
      "    prepend references = @missing.usda@\n"
      ")\n"
      "{\n"
      "    double t.timeSamples = {\n"
      "        10: 1,\n"
      "    }\n"
      "    double x = 1\n"
      "    double y = 3\n"
      "}\n"
      "\n"
      "def \"N\"\n"
      "{\n"
      "    double n = 1\n"
      "}\n"
      "\n"));
  lightusd_stage_destroy(stage);

  /* A missing sublayer fails and leaves the root unchanged. */
  CHECK(WriteFile("le_sq_bad.usda",
                  "#usda 1.0\n(\n    subLayers = [@le_sq_nope.usda@]\n)\n",
                  root, sizeof root));
  CHECK_OK(lightusd_stage_load(root, &opts, &stage));
  CHECK(lightusd_stage_squash_sublayers(stage, NULL) != LIGHTUSD_OK);
  lightusd_strlist* list = NULL;
  CHECK_OK(lightusd_stage_sublayers(stage, &list));
  CHECK(lightusd_strlist_size(list) == 1);
  lightusd_strlist_destroy(list);
  lightusd_stage_destroy(stage);
  return 0;
}

/* ------------------------------------------------------------ */

static int test_edit_target(void) {
  char root[1024], base[1024], edit[1024];
  CHECK(WriteFile("le_et_base.usda",
                  "#usda 1.0\ndef Xform \"World\"\n{\n    double size = 1\n}\n",
                  base, sizeof base));
  CHECK(WriteFile("le_et_edit.usda", "#usda 1.0\n", edit, sizeof edit));
  CHECK(WriteFile("le_et_root.usda",
                  "#usda 1.0\n(\n    subLayers = [\n"
                  "        @le_et_edit.usda@,\n        @le_et_base.usda@\n"
                  "    ]\n)\n",
                  root, sizeof root));
  lightusd_stage* stage = NULL;
  CHECK_OK(lightusd_stage_load(root, NULL, &stage));
  lightusd_prim prim;
  prim = lightusd_stage_prim_at_path(stage, "/World");
  CHECK(lightusd_prim_is_valid(prim));

  lightusd_stage* layer = NULL;
  CHECK_OK(lightusd_stage_edit_layer(stage, 1, &layer));
  lightusd_stage* again = NULL;
  CHECK_OK(lightusd_stage_edit_layer(stage, 1, &again));
  CHECK(again == layer); /* the same shared layer object */
  lightusd_stage_destroy(again);
  CHECK(lightusd_stage_edit_layer(stage, 3, &again) == LIGHTUSD_ERR_INVALID_ARG);

  /* Author into sublayer 0 (stack index 1) only. */
  CHECK_OK(lightusd_stage_define_prim(layer, "/World", "", 1, NULL));
  const double size = 5;
  CHECK_OK(lightusd_attr_set(layer, "/World", "size", LIGHTUSD_TYPE_DOUBLE, 0,
                             &size, 1, 0));
  CHECK_OK(lightusd_stage_define_prim(layer, "/World/New", "Scope", 0, NULL));
  prim = lightusd_stage_prim_at_path(stage, "/World/New");
  CHECK(!lightusd_prim_is_valid(prim));

  CHECK_OK(lightusd_stage_recompose(stage));
  prim = lightusd_stage_prim_at_path(stage, "/World/New");
  CHECK(lightusd_prim_is_valid(prim));
  prim = lightusd_stage_prim_at_path(stage, "/World");
  CHECK(lightusd_prim_is_valid(prim));
  lightusd_value_view v;
  CHECK_OK(lightusd_attr_get(prim, "size", &v));
  CHECK(v.type == LIGHTUSD_TYPE_DOUBLE && *(const double*)v.data == 5);
  CHECK(Contains(lightusd_prim_type_name(prim).data, "Xform"));

  /* The edit layer exports on its own: only its own opinions. */
  char* text = ExportUsda(layer);
  CHECK(Contains(text, "over \"World\""));
  CHECK(Contains(text, "double size = 5"));
  CHECK(!Contains(text, "Xform"));
  free(text);
  CHECK_OK(lightusd_stage_save(layer, edit, NULL));
  lightusd_stage_destroy(layer);

  /* The root layer itself is an edit target too. */
  CHECK_OK(lightusd_stage_edit_layer(stage, 0, &layer));
  CHECK_OK(lightusd_stage_remove_sublayer_path(layer, "le_et_base.usda"));
  lightusd_stage_destroy(layer);
  CHECK_OK(lightusd_stage_recompose(stage));
  prim = lightusd_stage_prim_at_path(stage, "/World");
  CHECK(lightusd_prim_is_valid(prim));
  CHECK(lightusd_prim_type_name(prim).len == 0); /* base layer gone */
  lightusd_stage_destroy(stage);

  /* The saved sublayer composes from disk. */
  CHECK(WriteFile("le_et_root.usda",
                  "#usda 1.0\n(\n    subLayers = [\n"
                  "        @le_et_edit.usda@,\n        @le_et_base.usda@\n"
                  "    ]\n)\n",
                  root, sizeof root));
  CHECK_OK(lightusd_stage_load(root, NULL, &stage));
  prim = lightusd_stage_prim_at_path(stage, "/World/New");
  CHECK(lightusd_prim_is_valid(prim));
  lightusd_stage_destroy(stage);

  /* Created / memory stages have no layer stack to target. */
  CHECK_OK(lightusd_stage_create(&stage));
  CHECK(lightusd_stage_edit_layer(stage, 0, &layer) == LIGHTUSD_ERR_UNSUPPORTED);
  CHECK(lightusd_stage_recompose(stage) == LIGHTUSD_ERR_UNSUPPORTED);
  lightusd_stage_destroy(stage);
  return 0;
}

int main(int argc, char** argv) {
  if (argc > 1) g_dir = argv[1];
  if (argc > 2 && strcmp(argv[2], "--dump-stitch") == 0) {
    return test_stitch(1);
  }
  int failures = 0;
  failures += test_sublayer_editing();
  failures += test_custom_layer_data();
  failures += test_stitch(0);
  failures += test_squash();
  failures += test_edit_target();
  if (failures) {
    fprintf(stderr, "%d layer-edit test group(s) failed\n", failures);
    return 1;
  }
  printf("layer-edit C API tests passed\n");
  return 0;
}
