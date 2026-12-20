/* doc_read.c — read_document 的抽取实现。
 * PDF 只做常见文本流的尽力抽取，不是完整 PDF 解析器。
 * xlsx 只读共享字符串和工作表单元格。图片只读文件头尺寸，不解释像素。 */
#include "doc_read.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct {
  char *s;
  size_t len;
  size_t cap;
} DocBuf;

static int buf_add(DocBuf *b, const char *s, size_t n) {
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 256;
    char *grown;
    while (cap < b->len + n + 1) cap *= 2;
    grown = realloc(b->s, cap);
    if (!grown) return -1;
    b->s = grown;
    b->cap = cap;
  }
  memcpy(b->s + b->len, s, n);
  b->len += n;
  b->s[b->len] = '\0';
  return 0;
}

static int buf_puts(DocBuf *b, const char *s) { return buf_add(b, s, strlen(s)); }

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static unsigned rd32(const unsigned char *p) {
  return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static int ends_with(const char *path, const char *suf) {
  size_t n = strlen(path), m = strlen(suf), i;
  if (n < m) return 0;
  for (i = 0; i < m; i++) {
    char a = path[n - m + i], b = suf[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    if (a != b) return 0;
  }
  return 1;
}

static int inflate_raw(const unsigned char *in, size_t in_len, unsigned char **out, size_t *out_len) {
  z_stream zs;
  size_t cap = in_len * 4 + 64;
  unsigned char *buf = malloc(cap);
  int rc;
  if (!buf) return -1;
  memset(&zs, 0, sizeof(zs));
  zs.next_in = (unsigned char *)in;
  zs.avail_in = (uInt)in_len;
  if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
    free(buf);
    return -1;
  }
  for (;;) {
    if (zs.total_out + 1024 > cap) {
      unsigned char *grown;
      cap *= 2;
      grown = realloc(buf, cap);
      if (!grown) {
        inflateEnd(&zs);
        free(buf);
        return -1;
      }
      buf = grown;
    }
    zs.next_out = buf + zs.total_out;
    zs.avail_out = (uInt)(cap - zs.total_out);
    rc = inflate(&zs, Z_NO_FLUSH);
    if (rc == Z_STREAM_END) break;
    if (rc != Z_OK) {
      inflateEnd(&zs);
      free(buf);
      return -1;
    }
  }
  *out_len = zs.total_out;
  inflateEnd(&zs);
  *out = buf;
  return 0;
}

/* 从 ZIP 里取出一个成员。只支持 stored 与 deflate，够读 xlsx。 */
static int zip_member(const unsigned char *zip, size_t zip_len, const char *name,
                      unsigned char **out, size_t *out_len) {
  size_t i;
  if (zip_len < 22) return -1;
  for (i = zip_len - 22; i > 0; i--) {
    if (rd32(zip + i) == 0x06054b50) break;
  }
  if (rd32(zip + i) != 0x06054b50) return -1;
  {
    unsigned count = rd16(zip + i + 10);
    unsigned cd_off = rd32(zip + i + 16);
    unsigned n;
    size_t pos = cd_off;
    for (n = 0; n < count; n++) {
      unsigned method, comp, uncomp, namelen, extralen, commentlen, local;
      if (pos + 46 > zip_len || rd32(zip + pos) != 0x02014b50) return -1;
      method = rd16(zip + pos + 10);
      comp = rd32(zip + pos + 20);
      uncomp = rd32(zip + pos + 24);
      namelen = rd16(zip + pos + 28);
      extralen = rd16(zip + pos + 30);
      commentlen = rd16(zip + pos + 32);
      local = rd32(zip + pos + 42);
      if (pos + 46 + namelen > zip_len) return -1;
      if (namelen == strlen(name) && memcmp(zip + pos + 46, name, namelen) == 0) {
        unsigned lnamelen, lextra;
        size_t data;
        if (local + 30 > zip_len || rd32(zip + local) != 0x04034b50) return -1;
        lnamelen = rd16(zip + local + 26);
        lextra = rd16(zip + local + 28);
        data = local + 30 + lnamelen + lextra;
        if (data + comp > zip_len) return -1;
        if (method == 0) {
          unsigned char *copy = malloc(comp + 1);
          if (!copy) return -1;
          memcpy(copy, zip + data, comp);
          *out = copy;
          *out_len = comp;
          return 0;
        }
        if (method == 8) return inflate_raw(zip + data, comp, out, out_len);
        (void)uncomp;
        return -1;
      }
      pos += 46 + namelen + extralen + commentlen;
    }
  }
  return -1;
}

static void xml_unescape_append(DocBuf *b, const char *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    if (s[i] == '&') {
      if (i + 4 <= n && memcmp(s + i, "&lt;", 4) == 0) {
        buf_add(b, "<", 1);
        i += 4;
        continue;
      }
      if (i + 4 <= n && memcmp(s + i, "&gt;", 4) == 0) {
        buf_add(b, ">", 1);
        i += 4;
        continue;
      }
      if (i + 5 <= n && memcmp(s + i, "&amp;", 5) == 0) {
        buf_add(b, "&", 1);
        i += 5;
        continue;
      }
      if (i + 6 <= n && memcmp(s + i, "&quot;", 6) == 0) {
        buf_add(b, "\"", 1);
        i += 6;
        continue;
      }
    }
    buf_add(b, s + i, 1);
    i++;
  }
}

static int xml_tag_text(const char *xml, const char *tag, DocBuf *out, const char *sep) {
  char open[32], close[32];
  const char *p = xml;
  snprintf(open, sizeof(open), "<%s", tag);
  snprintf(close, sizeof(close), "</%s>", tag);
  while ((p = strstr(p, open)) != NULL) {
    const char *gt = strchr(p, '>');
    const char *end;
    if (!gt) break;
    if (gt > p && gt[-1] == '/') {
      p = gt + 1;
      continue;
    }
    end = strstr(gt + 1, close);
    if (!end) break;
    xml_unescape_append(out, gt + 1, (size_t)(end - gt - 1));
    if (sep) buf_puts(out, sep);
    p = end + strlen(close);
  }
  return 0;
}

static int read_xlsx(const unsigned char *data, size_t len, DocBuf *out) {
  unsigned char *shared = NULL, *sheet = NULL;
  size_t shared_len = 0, sheet_len = 0;
  DocBuf strings = {0};
  char *items[4096];
  int nitems = 0;
  if (zip_member(data, len, "xl/sharedStrings.xml", &shared, &shared_len) == 0) {
    char *copy = malloc(shared_len + 1);
    if (!copy) {
      free(shared);
      return -1;
    }
    memcpy(copy, shared, shared_len);
    copy[shared_len] = '\0';
    xml_tag_text(copy, "t", &strings, "\n");
    free(copy);
    free(shared);
  }
  if (strings.s) {
    char *line = strings.s;
    while (line && nitems < 4096) {
      char *nl = strchr(line, '\n');
      if (nl) *nl = '\0';
      items[nitems++] = line;
      line = nl ? nl + 1 : NULL;
    }
  }
  if (zip_member(data, len, "xl/worksheets/sheet1.xml", &sheet, &sheet_len) != 0) {
    free(strings.s);
    return buf_puts(out, "ERROR: xlsx has no xl/worksheets/sheet1.xml");
  }
  {
    char *xml = malloc(sheet_len + 1);
    const char *p;
    if (!xml) {
      free(sheet);
      free(strings.s);
      return -1;
    }
    memcpy(xml, sheet, sheet_len);
    xml[sheet_len] = '\0';
    free(sheet);
    buf_puts(out, "sheet1\n");
    p = xml;
    while ((p = strstr(p, "<c")) != NULL) {
      if (p[2] != ' ' && p[2] != '>') {
        p += 2;
        continue;
      }
      const char *cell_end = strstr(p, "</c>");
      const char *v;
      int shared_type = strstr(p, "t=\"s\"") && (!cell_end || strstr(p, "t=\"s\"") < cell_end);
      if (!cell_end) break;
      v = strstr(p, "<v>");
      if (v && v < cell_end) {
        const char *vend = strstr(v, "</v>");
        if (vend && vend < cell_end) {
          if (shared_type) {
            int idx = atoi(v + 3);
            if (idx >= 0 && idx < nitems) buf_puts(out, items[idx]);
          } else {
            buf_add(out, v + 3, (size_t)(vend - v - 3));
          }
          buf_puts(out, "\t");
        }
      }
      p = cell_end + 4;
      if (p < xml + sheet_len && strstr(p, "</row>") == NULL) break;
    }
    /* 行结束处换行：按 </row> 粗分不够稳，上面已用制表符分隔单元格。 */
    buf_puts(out, "\n");
    free(xml);
  }
  free(strings.s);
  return 0;
}

static void pdf_append_literal(DocBuf *out, const char *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    if (s[i] == '\\' && i + 1 < n) {
      char c = s[i + 1];
      if (c == 'n') buf_add(out, "\n", 1);
      else if (c == 'r') buf_add(out, "\r", 1);
      else if (c == 't') buf_add(out, "\t", 1);
      else buf_add(out, &c, 1);
      i += 2;
      continue;
    }
    buf_add(out, s + i, 1);
    i++;
  }
}

static void pdf_extract_text(const unsigned char *data, size_t len, DocBuf *out) {
  size_t i = 0;
  while (i < len) {
    if (data[i] == '(') {
      size_t j = i + 1;
      int depth = 1;
      while (j < len && depth > 0) {
        if (data[j] == '\\' && j + 1 < len) {
          j += 2;
          continue;
        }
        if (data[j] == '(') depth++;
        else if (data[j] == ')') depth--;
        if (depth == 0) break;
        j++;
      }
      if (j < len && data[j] == ')') {
        size_t k = j + 1;
        while (k < len && isspace(data[k])) k++;
        /* 只收后面跟着 Tj/TJ/'/" 的字符串，减少把二进制噪声当成正文。 */
        if (k < len && (data[k] == 'T' || data[k] == '\'' || data[k] == '"')) {
          pdf_append_literal(out, (const char *)data + i + 1, j - i - 1);
          buf_puts(out, " ");
        }
        i = j + 1;
        continue;
      }
    }
    i++;
  }
}

static int read_pdf(const unsigned char *data, size_t len, DocBuf *out) {
  size_t i = 0;
  int streams = 0;
  buf_puts(out, "pdf text (best effort)\n");
  while (i + 6 < len) {
    if (memcmp(data + i, "stream", 6) == 0) {
      size_t start = i + 6;
      size_t end;
      size_t dict_from = i > 400 ? i - 400 : 0;
      int flate = 0;
      if (start < len && data[start] == '\r') start++;
      if (start < len && data[start] == '\n') start++;
      end = start;
      while (end + 9 < len && memcmp(data + end, "endstream", 9) != 0) end++;
      if (end + 9 >= len) break;
      {
        size_t d;
        for (d = dict_from; d + 11 < i; d++) {
          if (memcmp(data + d, "FlateDecode", 11) == 0) flate = 1;
        }
      }
      if (flate) {
        unsigned char *plain = NULL;
        size_t plain_len = 0;
        size_t body = end;
        while (body > start && (data[body - 1] == '\n' || data[body - 1] == '\r')) body--;
        if (inflate_raw(data + start, body - start, &plain, &plain_len) == 0) {
          pdf_extract_text(plain, plain_len, out);
          free(plain);
          streams++;
        }
      } else {
        pdf_extract_text(data + start, end - start, out);
        streams++;
      }
      i = end + 9;
      continue;
    }
    i++;
  }
  if (streams == 0) pdf_extract_text(data, len, out);
  buf_puts(out, "\n");
  return 0;
}

static int read_image(const unsigned char *data, size_t len, DocBuf *out) {
  char line[128];
  if (len >= 24 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
    unsigned w = ((unsigned)data[16] << 24) | ((unsigned)data[17] << 16) | ((unsigned)data[18] << 8) | data[19];
    unsigned h = ((unsigned)data[20] << 24) | ((unsigned)data[21] << 16) | ((unsigned)data[22] << 8) | data[23];
    snprintf(line, sizeof(line), "image png %ux%u\nNeo cannot see pixel content.\n", w, h);
    return buf_puts(out, line);
  }
  if (len >= 10 && data[0] == 0xff && data[1] == 0xd8) {
    size_t i = 2;
    while (i + 9 < len) {
      unsigned marker, seglen;
      if (data[i] != 0xff) {
        i++;
        continue;
      }
      marker = data[i + 1];
      seglen = ((unsigned)data[i + 2] << 8) | data[i + 3];
      if (marker >= 0xc0 && marker <= 0xc3 && i + 8 < len) {
        unsigned h = ((unsigned)data[i + 5] << 8) | data[i + 6];
        unsigned w = ((unsigned)data[i + 7] << 8) | data[i + 8];
        snprintf(line, sizeof(line), "image jpeg %ux%u\nNeo cannot see pixel content.\n", w, h);
        return buf_puts(out, line);
      }
      if (seglen < 2) break;
      i += 2 + seglen;
    }
    return buf_puts(out, "image jpeg\nNeo cannot see pixel content.\n");
  }
  if (len >= 10 && memcmp(data, "GIF8", 4) == 0) {
    unsigned w = rd16(data + 6), h = rd16(data + 8);
    snprintf(line, sizeof(line), "image gif %ux%u\nNeo cannot see pixel content.\n", w, h);
    return buf_puts(out, line);
  }
  return -1;
}

int neo_doc_read(const char *path, int max_bytes, char **out, size_t *out_len) {
  FILE *f;
  long sz;
  unsigned char *data;
  DocBuf buf = {0};
  int cap = max_bytes > 0 ? max_bytes : 262144;
  if (!path || !out) return -1;
  *out = NULL;
  if (out_len) *out_len = 0;
  f = fopen(path, "rb");
  if (!f) {
    *out = strdup("ERROR: open failed");
    return -1;
  }
  if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0) {
    fclose(f);
    *out = strdup("ERROR: stat failed");
    return -1;
  }
  if (sz > cap) sz = cap;
  rewind(f);
  data = malloc((size_t)sz + 1);
  if (!data) {
    fclose(f);
    return -1;
  }
  if (fread(data, 1, (size_t)sz, f) != (size_t)sz) {
    free(data);
    fclose(f);
    *out = strdup("ERROR: read failed");
    return -1;
  }
  fclose(f);
  data[sz] = 0;

  if ((sz >= 5 && memcmp(data, "%PDF-", 5) == 0) || ends_with(path, ".pdf")) {
    if (read_pdf(data, (size_t)sz, &buf) != 0) goto fail;
  } else if (ends_with(path, ".xlsx") || (sz >= 4 && memcmp(data, "PK\x03\x04", 4) == 0 && ends_with(path, ".xlsx"))) {
    if (read_xlsx(data, (size_t)sz, &buf) != 0) goto fail;
  } else if (read_image(data, (size_t)sz, &buf) == 0) {
    /* 图片只报告尺寸。 */
  } else {
    /* csv、txt 和其他按文本返回；二进制里的 NUL 换成空格，避免截断 C 字符串。 */
    size_t i;
    for (i = 0; i < (size_t)sz; i++) {
      if (data[i] == 0) data[i] = ' ';
    }
    if (buf_add(&buf, (char *)data, (size_t)sz) != 0) goto fail;
  }
  free(data);
  if (!buf.s) buf.s = strdup("");
  *out = buf.s;
  if (out_len) *out_len = buf.len;
  return 0;
fail:
  free(data);
  free(buf.s);
  *out = strdup("ERROR: document read failed");
  return -1;
}
