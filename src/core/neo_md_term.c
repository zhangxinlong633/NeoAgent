/* neo_md_term.c — md4c 回调渲染为终端文本（标题加粗、表格竖线、代码块弱化色）。
 * 不做完整 TUI；目标是 CLI `--render` 可读，失败时由调用方回退原文。 */
#include "neo_md_term.h"

#include "md4c.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NEO_MD_CSI "\033["
#define NEO_MD_RESET NEO_MD_CSI "0m"
#define NEO_MD_BOLD NEO_MD_CSI "1m"
#define NEO_MD_DIM NEO_MD_CSI "2m"
#define NEO_MD_ITALIC NEO_MD_CSI "3m"
#define NEO_MD_UNDER NEO_MD_CSI "4m"
#define NEO_MD_STRIKE NEO_MD_CSI "9m"
#define NEO_MD_CYAN NEO_MD_CSI "36m"
#define NEO_MD_YELLOW NEO_MD_CSI "33m"
#define NEO_MD_GREEN NEO_MD_CSI "32m"
#define NEO_MD_MAGENTA NEO_MD_CSI "35m"
#define NEO_MD_BLUE NEO_MD_CSI "34m"
#define NEO_MD_BRI_GREEN NEO_MD_CSI "92m"
#define NEO_MD_BRI_YELLOW NEO_MD_CSI "93m"
#define NEO_MD_BRI_CYAN NEO_MD_CSI "96m"
#define NEO_MD_BRI_MAGENTA NEO_MD_CSI "95m"

typedef struct {
  FILE *out;
  int color;
  int list_depth;
  int ol_stack[16];
  int in_code;
  int table_col;
  int in_thead;
  int cell_open;
} neo_md_ctx;

static void neo_md_puts(neo_md_ctx *c, const char *s) {
  if (s && *s) fputs(s, c->out);
}

static void neo_md_put(neo_md_ctx *c, const char *s, size_t n) {
  if (n) fwrite(s, 1, n, c->out);
}

static void neo_md_style(neo_md_ctx *c, const char *on) {
  if (c->color) neo_md_puts(c, on);
}

static void neo_md_reset(neo_md_ctx *c) {
  if (c->color) neo_md_puts(c, NEO_MD_RESET);
}

static void neo_md_attr_text(neo_md_ctx *c, const MD_ATTRIBUTE *a) {
  size_t i;
  if (!a || !a->text || a->size == 0) return;
  /* 链接 URL 等属性按原文写出（实体不展开，够用）。 */
  if (!a->substr_offsets) {
    neo_md_put(c, a->text, (size_t)a->size);
    return;
  }
  for (i = 0; a->substr_offsets[i] < a->size; i++) {
    MD_OFFSET off = a->substr_offsets[i];
    MD_OFFSET end = a->substr_offsets[i + 1];
    if (end > a->size) end = a->size;
    if (end > off) neo_md_put(c, a->text + off, (size_t)(end - off));
  }
}

static int enter_block(MD_BLOCKTYPE type, void *detail, void *userdata) {
  neo_md_ctx *c = (neo_md_ctx *)userdata;
  switch (type) {
  case MD_BLOCK_DOC:
    break;
  case MD_BLOCK_QUOTE:
    neo_md_style(c, NEO_MD_DIM);
    neo_md_puts(c, "│ ");
    break;
  case MD_BLOCK_UL:
    if (c->list_depth < 16) c->ol_stack[c->list_depth] = 0;
    c->list_depth++;
    break;
  case MD_BLOCK_OL:
    if (c->list_depth < 16) {
      MD_BLOCK_OL_DETAIL *od = (MD_BLOCK_OL_DETAIL *)detail;
      c->ol_stack[c->list_depth] = od ? od->start : 1;
    }
    c->list_depth++;
    break;
  case MD_BLOCK_LI: {
    int d = c->list_depth > 0 ? c->list_depth - 1 : 0;
    int i;
    for (i = 0; i < d; i++) neo_md_puts(c, "  ");
    if (detail) {
      MD_BLOCK_LI_DETAIL *li = (MD_BLOCK_LI_DETAIL *)detail;
      if (li->is_task) {
        neo_md_puts(c, (li->task_mark == 'x' || li->task_mark == 'X') ? "[x] " : "[ ] ");
        break;
      }
    }
    if (d < 16 && c->ol_stack[d] > 0) {
      neo_md_style(c, NEO_MD_BRI_YELLOW);
      fprintf(c->out, "%d. ", c->ol_stack[d]);
      neo_md_reset(c);
      c->ol_stack[d]++;
    } else {
      neo_md_style(c, NEO_MD_BRI_MAGENTA);
      neo_md_puts(c, "• ");
      neo_md_reset(c);
    }
    break;
  }
  case MD_BLOCK_HR:
    neo_md_style(c, NEO_MD_DIM);
    neo_md_puts(c, "────────\n");
    neo_md_reset(c);
    break;
  case MD_BLOCK_H: {
    MD_BLOCK_H_DETAIL *h = (MD_BLOCK_H_DETAIL *)detail;
    int level = h ? (int)h->level : 1;
    neo_md_puts(c, "\n");
    neo_md_style(c, NEO_MD_BOLD);
    if (level <= 1) neo_md_style(c, NEO_MD_BRI_YELLOW);
    else if (level == 2) neo_md_style(c, NEO_MD_BRI_CYAN);
    else neo_md_style(c, NEO_MD_BLUE);
    break;
  }
  case MD_BLOCK_CODE:
    c->in_code = 1;
    neo_md_puts(c, "\n");
    neo_md_style(c, NEO_MD_DIM);
    neo_md_style(c, NEO_MD_BRI_GREEN);
    break;
  case MD_BLOCK_P:
    break;
  case MD_BLOCK_TABLE:
    neo_md_puts(c, "\n");
    break;
  case MD_BLOCK_THEAD:
    c->in_thead = 1;
    break;
  case MD_BLOCK_TBODY:
    c->in_thead = 0;
    break;
  case MD_BLOCK_TR:
    c->table_col = 0;
    break;
  case MD_BLOCK_TH:
  case MD_BLOCK_TD:
    if (c->table_col > 0) neo_md_puts(c, " │ ");
    if (type == MD_BLOCK_TH) {
      neo_md_style(c, NEO_MD_BOLD);
      neo_md_style(c, NEO_MD_BRI_CYAN);
    }
    c->cell_open = 1;
    c->table_col++;
    break;
  default:
    break;
  }
  return 0;
}

static int leave_block(MD_BLOCKTYPE type, void *detail, void *userdata) {
  neo_md_ctx *c = (neo_md_ctx *)userdata;
  (void)detail;
  switch (type) {
  case MD_BLOCK_QUOTE:
    neo_md_reset(c);
    neo_md_puts(c, "\n");
    break;
  case MD_BLOCK_UL:
  case MD_BLOCK_OL:
    if (c->list_depth > 0) c->list_depth--;
    neo_md_puts(c, "\n");
    break;
  case MD_BLOCK_LI:
    neo_md_puts(c, "\n");
    break;
  case MD_BLOCK_H:
    neo_md_reset(c);
    neo_md_puts(c, "\n\n");
    break;
  case MD_BLOCK_CODE:
    c->in_code = 0;
    neo_md_reset(c);
    neo_md_puts(c, "\n");
    break;
  case MD_BLOCK_P:
    neo_md_puts(c, "\n\n");
    break;
  case MD_BLOCK_TH:
  case MD_BLOCK_TD:
    if (c->cell_open) {
      neo_md_reset(c);
      c->cell_open = 0;
    }
    break;
  case MD_BLOCK_TR:
    neo_md_puts(c, "\n");
    if (c->in_thead && c->table_col > 0) {
      int i;
      for (i = 0; i < c->table_col; i++) {
        if (i) neo_md_puts(c, "─┼─");
        neo_md_puts(c, "──");
      }
      neo_md_puts(c, "\n");
    }
    break;
  case MD_BLOCK_TABLE:
    neo_md_puts(c, "\n");
    break;
  default:
    break;
  }
  return 0;
}

static int enter_span(MD_SPANTYPE type, void *detail, void *userdata) {
  neo_md_ctx *c = (neo_md_ctx *)userdata;
  switch (type) {
  case MD_SPAN_EM:
    neo_md_style(c, NEO_MD_ITALIC);
    break;
  case MD_SPAN_STRONG:
    neo_md_style(c, NEO_MD_BOLD);
    neo_md_style(c, NEO_MD_CSI "97m");
    break;
  case MD_SPAN_A:
    neo_md_style(c, NEO_MD_UNDER);
    neo_md_style(c, NEO_MD_CYAN);
    break;
  case MD_SPAN_IMG:
    neo_md_puts(c, "[img:");
    break;
  case MD_SPAN_CODE:
    neo_md_style(c, NEO_MD_BRI_GREEN);
    break;
  case MD_SPAN_DEL:
    neo_md_style(c, NEO_MD_STRIKE);
    break;
  default:
    (void)detail;
    break;
  }
  return 0;
}

static int leave_span(MD_SPANTYPE type, void *detail, void *userdata) {
  neo_md_ctx *c = (neo_md_ctx *)userdata;
  switch (type) {
  case MD_SPAN_EM:
  case MD_SPAN_STRONG:
  case MD_SPAN_CODE:
  case MD_SPAN_DEL:
    neo_md_reset(c);
    break;
  case MD_SPAN_A: {
    MD_SPAN_A_DETAIL *a = (MD_SPAN_A_DETAIL *)detail;
    neo_md_reset(c);
    if (a && a->href.text && a->href.size) {
      neo_md_style(c, NEO_MD_DIM);
      neo_md_puts(c, " (");
      neo_md_attr_text(c, &a->href);
      neo_md_puts(c, ")");
      neo_md_reset(c);
    }
    break;
  }
  case MD_SPAN_IMG:
    neo_md_puts(c, "]");
    break;
  default:
    break;
  }
  return 0;
}

static int on_text(MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *userdata) {
  neo_md_ctx *c = (neo_md_ctx *)userdata;
  switch (type) {
  case MD_TEXT_NULLCHAR:
    neo_md_puts(c, "\xEF\xBF\xBD");
    break;
  case MD_TEXT_BR:
    neo_md_puts(c, "\n");
    break;
  case MD_TEXT_SOFTBR:
    neo_md_puts(c, " ");
    break;
  case MD_TEXT_ENTITY:
  case MD_TEXT_HTML:
  case MD_TEXT_LATEXMATH:
  case MD_TEXT_NORMAL:
  case MD_TEXT_CODE:
  default:
    if (text && size) neo_md_put(c, text, (size_t)size);
    break;
  }
  return 0;
}

int neo_md_term_render(const char *md, size_t len, FILE *out, int use_color) {
  neo_md_ctx ctx;
  MD_PARSER parser;
  int rc;

  if (!md || !out) return -1;
  if (len == 0) return 0;
  if (len > (size_t)UINT_MAX) return -1;

  memset(&ctx, 0, sizeof(ctx));
  ctx.out = out;
  ctx.color = use_color ? 1 : 0;

  memset(&parser, 0, sizeof(parser));
  parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
                 MD_FLAG_PERMISSIVEAUTOLINKS;
  parser.enter_block = enter_block;
  parser.leave_block = leave_block;
  parser.enter_span = enter_span;
  parser.leave_span = leave_span;
  parser.text = on_text;

  rc = md_parse(md, (MD_SIZE)len, &parser, &ctx);
  if (rc != 0) return rc;
  fflush(out);
  return 0;
}

/* 去掉行首尾空白，判断是不是「结果」或「总结」标题行。返回 1 / 2，否则 0。 */
static int reply_heading_kind(const char *s, size_t n) {
  while (n && (*s == ' ' || *s == '\t')) {
    s++;
    n--;
  }
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
  if (n == 6 && memcmp(s, "结果", 6) == 0) return 1;
  if (n == 6 && memcmp(s, "总结", 6) == 0) return 2;
  return 0;
}

static int reply_has_heading(const char *s, size_t n) {
  const char *p = s;
  const char *end = s + n;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    size_t ln = nl ? (size_t)(nl - p) : (size_t)(end - p);
    if (reply_heading_kind(p, ln)) return 1;
    if (!nl) break;
    p = nl + 1;
  }
  return 0;
}

static int reply_looks_like_md(const char *s, size_t n) {
  const char *p = s;
  const char *end = s + n;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    const char *line = p;
    size_t ln = nl ? (size_t)(nl - p) : (size_t)(end - p);
    size_t i = 0;
    while (i < ln && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i < ln && line[i] == '#') return 1;
    if (i + 2 < ln && line[i] >= '0' && line[i] <= '9') {
      size_t j = i;
      while (j < ln && line[j] >= '0' && line[j] <= '9') j++;
      if (j + 1 < ln && line[j] == '.' && line[j + 1] == ' ') return 1;
    }
    if (!nl) break;
    p = nl + 1;
  }
  for (p = s; p + 2 < end; p++) {
    if (p[0] == '`' && p[1] == '`' && p[2] == '`') return 1;
    if (p[0] == '*' && p[1] == '*') return 1;
    if (p[0] == '\n' && p[1] == '|') return 1;
  }
  return 0;
}

/* 正文里的键、路径、反引号代码用不同颜色。UTF-8 其它字节原样写出。 */
static void reply_paint_span(FILE *out, const char *s, size_t n, int color) {
  size_t i = 0;
  if (!color) {
    if (n) fwrite(s, 1, n, out);
    return;
  }
  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    if (c == '`' ) {
      size_t j = i + 1;
      while (j < n && s[j] != '`') j++;
      if (j < n) {
        fputs("\033[92m", out);
        fwrite(s + i, 1, j - i + 1, out);
        fputs("\033[0m", out);
        i = j + 1;
        continue;
      }
    }
    if (c == '/' || (c == '.' && i + 1 < n && s[i + 1] == '/')) {
      size_t j = i;
      while (j < n && s[j] != ' ' && s[j] != '\t' && (unsigned char)s[j] < 0x80) j++;
      if (j > i + 1) {
        fputs("\033[4;96m", out);
        fwrite(s + i, 1, j - i, out);
        fputs("\033[0m", out);
        i = j;
        continue;
      }
    }
    if (c >= '0' && c <= '9') {
      size_t j = i;
      while (j < n && ((s[j] >= '0' && s[j] <= '9') || s[j] == '.' || s[j] == '%' || s[j] == '-'))
        j++;
      fputs("\033[93m", out);
      fwrite(s + i, 1, j - i, out);
      fputs("\033[0m", out);
      i = j;
      continue;
    }
    if (c >= 0x80) {
      int need = 1;
      if ((c & 0xe0) == 0xc0) need = 2;
      else if ((c & 0xf0) == 0xe0) need = 3;
      else if ((c & 0xf8) == 0xf0) need = 4;
      if (i + (size_t)need > n) need = 1;
      fwrite(s + i, 1, (size_t)need, out);
      i += (size_t)need;
      continue;
    }
    fputc(s[i], out);
    i++;
  }
}

static void reply_paint_line(FILE *out, const char *s, size_t n, int color, int section) {
  size_t colon = 0;
  int kv = 0;
  while (n && (*s == ' ' || *s == '\t')) {
    s++;
    n--;
  }
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\t')) n--;
  fputs("  ", out);
  if (section == 2 && color) fputs("\033[93m", out);
  if (n >= 2 && (s[0] == '-' || s[0] == '*') && s[1] == ' ') {
    if (color) fputs("\033[95m•\033[0m ", out);
    else fputs("• ", out);
    reply_paint_span(out, s + 2, n - 2, color && section != 2);
    if (section == 2 && color) fputs("\033[0m", out);
    fputc('\n', out);
    return;
  }
  for (colon = 0; colon + 2 < n; colon++) {
    if (s[colon] == ':' && s[colon + 1] == ' ' && colon > 0 && colon <= 32) {
      kv = 1;
      break;
    }
    if (colon + 4 < n && (unsigned char)s[colon] == 0xef && (unsigned char)s[colon + 1] == 0xbc &&
        (unsigned char)s[colon + 2] == 0x9a && colon > 0 && colon <= 32) {
      kv = 2;
      break;
    }
  }
  if (kv && section != 2) {
    if (color) fputs("\033[96m", out);
    fwrite(s, 1, colon, out);
    if (color) fputs("\033[0m", out);
    if (kv == 1) {
      fputs(": ", out);
      reply_paint_span(out, s + colon + 2, n - colon - 2, color);
    } else {
      fwrite(s + colon, 1, 3, out);
      reply_paint_span(out, s + colon + 3, n - colon - 3, color);
    }
  } else {
    reply_paint_span(out, s, n, color && section != 2);
  }
  if (section == 2 && color) fputs("\033[0m", out);
  fputc('\n', out);
}

/* 一段正文里若有 Markdown，交给 md4c；否则按行上色。 */
static void reply_emit_body(FILE *out, const char *body, size_t n, int color, int section) {
  const char *p;
  const char *end;
  if (!body || n == 0) return;
  while (n && (body[n - 1] == '\n' || body[n - 1] == '\r')) n--;
  if (n == 0) return;
  if (reply_looks_like_md(body, n)) {
    if (neo_md_term_render(body, n, out, color) == 0) return;
  }
  p = body;
  end = body + n;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    size_t ln = nl ? (size_t)(nl - p) : (size_t)(end - p);
    if (ln > 0) reply_paint_line(out, p, ln, color, section);
    else fputc('\n', out);
    if (!nl) break;
    p = nl + 1;
  }
}

int neo_term_print_reply(const char *data, size_t len, FILE *out, int use_color) {
  const char *p;
  const char *end;
  char *body;
  size_t bn = 0;
  int section = 0;
  if (!data || !out) return -1;
  if (len == 0) return 0;
  if (!reply_has_heading(data, len) && reply_looks_like_md(data, len))
    return neo_md_term_render(data, len, out, use_color);
  body = malloc(len + 2);
  if (!body) return -1;
  p = data;
  end = data + len;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    size_t n = nl ? (size_t)(nl - p) : (size_t)(end - p);
    int kind = reply_heading_kind(p, n);
    if (kind == 2) {
      /* 总结段整段丢掉，连同收尾那一句。 */
      reply_emit_body(out, body, bn, use_color, section);
      bn = 0;
      section = 2;
    } else if (kind) {
      reply_emit_body(out, body, bn, use_color, section);
      bn = 0;
      if (section) fputc('\n', out);
      section = kind;
    } else if (section != 2) {
      if (n) memcpy(body + bn, p, n);
      bn += n;
      body[bn++] = '\n';
    }
    if (!nl) break;
    p = nl + 1;
  }
  reply_emit_body(out, body, bn, use_color, section);
  free(body);
  fflush(out);
  return 0;
}
