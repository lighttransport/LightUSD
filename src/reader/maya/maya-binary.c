/* SPDX-License-Identifier: Apache-2.0 */
/* mayaio: Maya Binary (.mb) reader. An .mb file is an IFF-style chunk tree:
 *
 *   FOR4/FOR8 "Maya"
 *     FOR "HEAD"   VERS, LUNI, AUNI, FINF, PLUG ... (strings)
 *     FOR <tag>    one node: CREA (flags, name, parent), then one chunk per
 *                  attribute: name\0, a flag byte, the value
 *     FOR "SLCT"   SLCT (select -ne of a default node), then attributes
 *     LIS "CONS"   FOR "CONN": CWFL (flags, src\0, dst\0) per connection
 *
 * FOR4 files use 4-byte sizes and 4-byte alignment; FOR8 files a 4-byte pad
 * after the tag, 8-byte sizes and 8-byte alignment of data chunks. Values
 * are big-endian; linear values are in centimeters and angles in radians
 * (Maya's internal units). The tree is walked with explicit loops (no
 * recursion); every size is checked against its enclosing chunk. */
#include <string.h>

#include "maya-internal.h"

typedef struct iff {
  const unsigned char* d;
  size_t end; /* of the enclosing chunk content */
  int wide;   /* FOR8 */
} iff;

typedef struct chunk {
  uint32_t tag;
  int form;          /* FOR/LIS/CAT container */
  uint32_t type;     /* container type */
  size_t data, size; /* content (after the container type for forms) */
  size_t next;
} chunk;

static uint32_t be32(const unsigned char* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t be64(const unsigned char* p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }
static double bedouble(const unsigned char* p) {
  uint64_t u = be64(p);
  double v;
  memcpy(&v, &u, sizeof(v));
  return v;
}
static double befloat(const unsigned char* p) {
  uint32_t u = be32(p);
  float v;
  memcpy(&v, &u, sizeof(v));
  return (double)v;
}

#define TAG(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static int is_container(uint32_t t) {
  uint32_t k = t & 0xffffff00u;
  return k == TAG('F', 'O', 'R', 0) || k == TAG('L', 'I', 'S', 0) || k == TAG('C', 'A', 'T', 0);
}

/* Read the chunk at pos (< end). Returns 1 ok, 0 end, -1 malformed. */
static int read_chunk(const iff* f, size_t pos, chunk* ck) {
  const size_t hdr = f->wide ? 16 : 8;
  if (pos >= f->end) return 0;
  if (f->end - pos < hdr) return -1;
  const unsigned char* p = f->d + pos;
  ck->tag = be32(p);
  uint64_t size = f->wide ? be64(p + 8) : be32(p + 4);
  if (size > f->end - pos - hdr) return -1;
  ck->form = is_container(ck->tag);
  ck->data = pos + hdr;
  ck->size = (size_t)size;
  if (ck->form) {
    if (size < 4) return -1;
    ck->type = be32(f->d + ck->data);
    ck->data += 4;
    ck->size -= 4;
    /* containers are padded to 4 bytes */
    size_t n = (size_t)size, pad = (4 - (n & 3)) & 3;
    ck->next = pos + hdr + n + pad;
  } else {
    ck->type = 0;
    const size_t a = f->wide ? 8 : 4;
    size_t n = (size_t)size, pad = (a - (n % a)) % a;
    ck->next = pos + hdr + n + pad;
  }
  if (ck->next > f->end) ck->next = f->end; /* trailing padding may be cut */
  return 1;
}

const char* maya_binary_type_name(uint32_t tag) {
  static const struct {
    uint32_t tag;
    const char* name;
  } k[] = {
      {TAG('X', 'F', 'R', 'M'), "transform"},
      {TAG('D', 'M', 'S', 'H'), "mesh"},
      {TAG('S', 'H', 'A', 'D'), "shadingEngine"},
      {TAG('L', 'O', 'C', 'T'), "locator"},
      {TAG('G', 'P', 'I', 'D'), "groupId"},
      {TAG('D', 'M', 'T', 'I'), "materialInfo"},
      {TAG('R', 'L', 'L', 'K'), "lightLinker"},
      {TAG('D', 'C', 'A', 'M'), "camera"},
      {TAG('D', 'I', 'R', 'L'), "directionalLight"},
      {TAG('P', 'O', 'I', 'L'), "pointLight"},
      {TAG('S', 'P', 'T', 'L'), "spotLight"},
      {TAG('A', 'M', 'B', 'L'), "ambientLight"},
      {TAG('A', 'R', 'E', 'L'), "areaLight"},
      {TAG('V', 'O', 'L', 'L'), "volumeLight"},
      {TAG('R', 'L', 'A', 'M'), "lambert"},
      {TAG('R', 'B', 'L', 'N'), "blinn"},
      {TAG('R', 'P', 'H', 'O'), "phong"},
      {TAG('R', 'P', 'H', 'E'), "phongE"},
      {TAG('R', 'A', 'N', 'I'), "anisotropic"},
      {TAG('R', 'T', 'F', 'T'), "file"},
      {TAG('R', 'P', 'L', '2'), "place2dTexture"},
      {TAG('J', 'O', 'I', 'N'), "joint"},
      {0x0010A85Eu, "mia_material_x"},
  };
  for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
    if (k[i].tag == tag) return k[i].name;
  return NULL;
}

static void tag_type(uint32_t tag, char* out, size_t cap) {
  const char* n = maya_binary_type_name(tag);
  if (n) {
    strncpy(out, n, cap - 1);
    out[cap - 1] = 0;
    return;
  }
  char t[5] = {(char)(tag >> 24), (char)(tag >> 16), (char)(tag >> 8), (char)tag, 0};
  int printable = 1;
  for (int i = 0; i < 4; ++i) printable &= t[i] >= 0x20 && t[i] < 0x7f;
  if (printable) {
    out[0] = 0;
    strncat(out, "tag:", cap - 1);
    strncat(out, t, cap - 1 - strlen(out));
  } else {
    static const char hex[] = "0123456789abcdef";
    char buf[20] = "plugin:0x";
    for (int i = 0; i < 8; ++i) buf[9 + i] = hex[(tag >> (28 - 4 * i)) & 15];
    buf[17] = 0;
    strncpy(out, buf, cap - 1);
    out[cap - 1] = 0;
  }
}

/* "name\0" + flag byte + value: returns the value offset or 0 if malformed. */
static size_t attr_header(const unsigned char* p, size_t n, size_t* name_len) {
  const unsigned char* z = (const unsigned char*)memchr(p, 0, n);
  if (!z || z == p) return 0;
  *name_len = (size_t)(z - p);
  size_t v = *name_len + 2; /* NUL + flag byte */
  return v <= n ? v : 0;
}

static int read_attr(mx_ctx* c, maya_node* node, uint32_t tag, const unsigned char* p, size_t n,
                     double** scratch, size_t* scratch_cap) {
  size_t name_len, v = attr_header(p, n, &name_len);
  if (!v) return 1; /* tolerate (skip) */
  const char* name = (const char*)p;
  const unsigned char* val = p + v;
  size_t vn = n - v;
  char tname[5] = {(char)(tag >> 24), (char)(tag >> 16), (char)(tag >> 8), (char)tag, 0};
  switch (tag) {
    case TAG('D', 'B', 'L', 'E'):
    case TAG('D', 'B', 'L', '2'):
    case TAG('D', 'B', 'L', '3'):
    case TAG('D', 'B', 'L', '4'):
    case TAG('F', 'L', 'T', '2'):
    case TAG('F', 'L', 'T', '3'):
    case TAG('F', 'L', 'T', '4'): {
      const int is_float = (tag >> 24) == 'F';
      const size_t es = is_float ? 4 : 8;
      size_t cnt = vn / es;
      if (cnt > *scratch_cap && !mx_reserve(c, (void**)scratch, scratch_cap, cnt, sizeof(double))) return 0;
      for (size_t i = 0; i < cnt; ++i) (*scratch)[i] = is_float ? befloat(val + i * es) : bedouble(val + i * es);
      return mx_set_numbers(c, node, name, name_len, tname, *scratch, cnt);
    }
    case TAG('S', 'T', 'R', ' '): {
      const unsigned char* z = (const unsigned char*)memchr(val, 0, vn);
      size_t l = z ? (size_t)(z - val) : vn;
      return mx_set_string(c, node, name, name_len, "string", (const char*)val, l, 0);
    }
    case TAG('M', 'E', 'S', 'H'):
    case TAG('C', 'M', 'P', '#'):
      return mx_set_raw(c, node, name, name_len, tname, val, vn);
    default:
      return 1; /* FLGS, CMPD, STR#, plugin data, ...: not needed */
  }
}

static void head_string(const iff* f, const chunk* ck, char* out, size_t cap) {
  size_t n = ck->size < cap - 1 ? ck->size : cap - 1;
  const unsigned char* z = (const unsigned char*)memchr(f->d + ck->data, 0, n);
  if (z) n = (size_t)(z - (f->d + ck->data));
  memcpy(out, f->d + ck->data, n);
  out[n] = 0;
}

static int read_connections(mx_ctx* c, const iff* top, const chunk* list) {
  iff f = *top;
  f.end = list->data + list->size;
  size_t pos = list->data;
  chunk ck;
  int r;
  while ((r = read_chunk(&f, pos, &ck)) > 0) {
    pos = ck.next;
    if (!ck.form) continue;
    iff g = f;
    g.end = ck.data + ck.size;
    size_t q = ck.data;
    chunk cc;
    int r2;
    while ((r2 = read_chunk(&g, q, &cc)) > 0) {
      q = cc.next;
      if (cc.form || cc.size < 3 || cc.tag != TAG('C', 'W', 'F', 'L')) continue; /* RELA: light links */
      const unsigned char* p = g.d + cc.data + 1; /* flag byte */
      size_t n = cc.size - 1;
      const unsigned char* z = (const unsigned char*)memchr(p, 0, n);
      if (!z) continue;
      size_t sl = (size_t)(z - p);
      const unsigned char* d = z + 1;
      size_t dn = n - sl - 1;
      const unsigned char* z2 = (const unsigned char*)memchr(d, 0, dn);
      size_t dl = z2 ? (size_t)(z2 - d) : dn;
      if (!sl || !dl) continue;
      if (!mx_add_connection(c, (const char*)p, sl, (const char*)d, dl)) return 0;
    }
    if (r2 < 0) return mx_fail(c, "Maya Binary: malformed connection chunk");
  }
  if (r < 0) return mx_fail(c, "Maya Binary: malformed connection list");
  return 1;
}

int mx_parse_binary(mx_ctx* c, const unsigned char* data, size_t size) {
  iff f;
  f.d = data;
  f.end = size;
  f.wide = size >= 4 && memcmp(data, "FOR8", 4) == 0;
  chunk root;
  if (read_chunk(&f, 0, &root) <= 0 || !root.form || root.type != TAG('M', 'a', 'y', 'a'))
    return mx_fail(c, "Maya Binary: missing FOR4/FOR8 Maya header");
  maya_scene* s = c->scene;
  strcpy(s->angle_unit, "rad");
  strcpy(s->linear_unit, "cm");
  iff top = f;
  top.end = root.data + root.size;
  size_t pos = root.data;
  double* scratch = NULL;
  size_t scratch_cap = 0;
  chunk ck;
  int r = 0, ok = 1;
  while (ok && (r = read_chunk(&top, pos, &ck)) > 0) {
    pos = ck.next;
    if (!ck.form) continue;
    if (ck.type == TAG('H', 'E', 'A', 'D')) {
      iff g = top;
      g.end = ck.data + ck.size;
      size_t q = ck.data;
      chunk h;
      while (read_chunk(&g, q, &h) > 0) {
        q = h.next;
        if (h.tag == TAG('V', 'E', 'R', 'S')) head_string(&g, &h, s->version, sizeof(s->version));
      }
      continue;
    }
    if ((ck.tag & 0xffffff00u) == TAG('L', 'I', 'S', 0)) {
      if (ck.type == TAG('C', 'O', 'N', 'S')) ok = read_connections(c, &top, &ck);
      continue;
    }
    /* a node (or SLCT: attributes of an existing default node) */
    iff g = top;
    g.end = ck.data + ck.size;
    size_t q = ck.data;
    chunk a;
    int32_t node = -1;
    int r2 = 0;
    while (ok && (r2 = read_chunk(&g, q, &a)) > 0) {
      q = a.next;
      if (a.form) continue; /* nested data forms: not needed */
      const unsigned char* p = g.d + a.data;
      if (a.tag == TAG('C', 'R', 'E', 'A') && node < 0) {
        if (a.size < 2) break;
        const unsigned char* nm = p + 1;
        size_t rest = a.size - 1;
        const unsigned char* z = (const unsigned char*)memchr(nm, 0, rest);
        size_t nl = z ? (size_t)(z - nm) : rest;
        int32_t parent = -1;
        if (z && (size_t)(z - nm) + 1 < rest) {
          const unsigned char* pp = z + 1;
          size_t pn = rest - nl - 1;
          const unsigned char* z2 = (const unsigned char*)memchr(pp, 0, pn);
          size_t pl = z2 ? (size_t)(z2 - pp) : pn;
          if (pl) {
            parent = mx_find(s, (const char*)pp, pl);
            if (parent < 0) mx_warn(c, "Maya Binary: parent '%.*s' not found", (int)(pl > 200 ? 200 : pl), pp);
          }
        }
        char type[64];
        tag_type(ck.type, type, sizeof(type));
        node = mx_add_node(c, type, strlen(type), (const char*)nm, nl, parent);
        if (node < 0) ok = 0;
        continue;
      }
      if (a.tag == TAG('S', 'L', 'C', 'T') && node < 0) {
        const unsigned char* nm = p;
        size_t n = a.size;
        const unsigned char* z = (const unsigned char*)memchr(nm, 0, n);
        if (z) n = (size_t)(z - nm);
        while (n && *nm == ':') ++nm, --n;
        if (!n) break;
        node = mx_find(s, (const char*)nm, n);
        if (node < 0) {
          node = mx_add_node(c, "", 0, (const char*)nm, n, -1);
          if (node < 0) {
            ok = 0;
            break;
          }
          s->nodes[node].shared = 1;
        }
        continue;
      }
      if (node < 0) continue;
      ok = read_attr(c, &s->nodes[node], a.tag, p, a.size, &scratch, &scratch_cap);
    }
    if (ok && r2 < 0) ok = mx_fail(c, "Maya Binary: malformed node chunk");
  }
  if (ok && r < 0) ok = mx_fail(c, "Maya Binary: malformed chunk (truncated file?)");
  mx_free(s, scratch);
  return ok && !c->failed;
}
