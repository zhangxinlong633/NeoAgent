#include "capability_matrix.h"
#include "mcp_stdio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 本文件：矩阵行生命周期、OpenAI tools JSON 发射、从 conf 物化 builtin/commands/MCP。 */

static const char *DEFAULT_PARAMS = "{\"type\":\"object\"}";

static const char *PARAMS_READ =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":"
    "\"Relative path under workspace root\"},"
    "\"offset\":{\"type\":\"integer\",\"description\":\"0-based first line to return. Use with limit for large files.\"},"
    "\"limit\":{\"type\":\"integer\",\"description\":\"How many lines to return from offset.\"}},"
    "\"required\":[\"path\"]}";
static const char *PARAMS_WRITE =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},"
    "\"required\":[\"path\",\"content\"]}";
static const char *PARAMS_LIST =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":"
    "\"Relative directory; use . for workspace root\"}},\"required\":[\"path\"]}";
static const char *PARAMS_SYMBOL =
    "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":\"Symbol name\"},"
    "\"path\":{\"type\":\"string\",\"description\":\"Optional relative file or directory; default .\"},"
    "\"glob\":{\"type\":\"string\",\"description\":\"Optional filename filter, e.g. *.c\"},"
    "\"max\":{\"type\":\"integer\",\"description\":\"Max hits, default 80, cap 200\"}},"
    "\"required\":[\"name\"]}";
static const char *PARAMS_DELETE =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":"
    "\"Relative file path under workspace root\"}},\"required\":[\"path\"]}";
static const char *PARAMS_COPY =
    "{\"type\":\"object\",\"properties\":{\"source\":{\"type\":\"string\"},\"dest\":{\"type\":\"string\"}},"
    "\"required\":[\"source\",\"dest\"]}";
static const char *PARAMS_HTTP =
    "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}";
static const char *PARAMS_SEARCH =
    "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":"
    "\"Search query\"}},\"required\":[\"query\"]}";
static const char *PARAMS_GREP =
    "{\"type\":\"object\",\"properties\":{"
    "\"pattern\":{\"type\":\"string\",\"description\":\"Literal text, or a POSIX extended regex when regex=true\"},"
    "\"path\":{\"type\":\"string\",\"description\":\"Directory or file under root to search; default .\"},"
    "\"glob\":{\"type\":\"string\",\"description\":\"Optional filename filter, e.g. *.c or Makefile\"},"
    "\"regex\":{\"type\":\"boolean\",\"description\":\"Treat pattern as a POSIX extended regex (default false = literal)\"},"
    "\"context\":{\"type\":\"integer\",\"description\":\"Lines of context before and after each match (0-5, default 0)\"}},"
    "\"required\":[\"pattern\"]}";
static const char *PARAMS_RUN =
    "{\"type\":\"object\",\"properties\":{\"argv\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},"
    "\"description\":\"Executable relative to capability_matrix.root, then args (no shell)\"}},\"required\":[\"argv\"]}";
static const char *PARAMS_STAT =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":"
    "\"Relative path under workspace root\"}},\"required\":[\"path\"]}";
static const char *PARAMS_MKDIR =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"parents\":{\"type\":\"boolean\","
    "\"description\":\"Create intermediate directories (default false)\"}},\"required\":[\"path\"]}";
static const char *PARAMS_APPEND =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},"
    "\"required\":[\"path\",\"content\"]}";
static const char *PARAMS_EDIT =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"old_string\":{\"type\":\"string\",\"description\":\"Exact text to replace; must be unique unless replace_all. Omit when using start_line/end_line.\"},"
    "\"new_string\":{\"type\":\"string\",\"description\":\"Replacement for old_string. Omit when using start_line/end_line.\"},"
    "\"replace_all\":{\"type\":\"boolean\",\"description\":\"Replace every occurrence (default false)\"},"
    "\"start_line\":{\"type\":\"integer\",\"description\":\"1-based first line to replace. Use with end_line + content instead of old_string when exact text is awkward.\"},"
    "\"end_line\":{\"type\":\"integer\",\"description\":\"1-based last line to replace, inclusive. Same line as start_line replaces one line.\"},"
    "\"content\":{\"type\":\"string\",\"description\":\"Replacement text for the start_line..end_line range. Empty string deletes those lines.\"}},"
    "\"required\":[\"path\"]}";
static const char *PARAMS_PATCH =
    "{\"type\":\"object\",\"properties\":{\"edits\":{\"type\":\"array\",\"items\":{\"type\":\"object\","
    "\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"Relative path under root\"},"
    "\"old_string\":{\"type\":\"string\",\"description\":\"Exact text to replace (omit for line mode)\"},"
    "\"new_string\":{\"type\":\"string\",\"description\":\"Replacement for old_string\"},"
    "\"replace_all\":{\"type\":\"boolean\"},"
    "\"start_line\":{\"type\":\"integer\",\"description\":\"1-based first line (line mode)\"},"
    "\"end_line\":{\"type\":\"integer\",\"description\":\"1-based last line, inclusive (line mode)\"},"
    "\"content\":{\"type\":\"string\",\"description\":\"Replacement lines for the range (line mode)\"}},"
    "\"required\":[\"path\"]},"
    "\"description\":\"Edits applied in order; same file may appear more than once\"}},"
    "\"required\":[\"edits\"]}";
static const char *PARAMS_OUTLINE =
    "{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"File or directory under root; default .\"},"
    "\"glob\":{\"type\":\"string\",\"description\":\"Optional filename filter, e.g. *.c\"},"
    "\"max\":{\"type\":\"integer\",\"description\":\"Max definition lines to return (default 200, cap 500)\"}}}";
static const char *PARAMS_GLOB =
    "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\","
    "\"description\":\"Relative glob. * stays in one path segment; ** crosses directories.\"},"
    "\"path\":{\"type\":\"string\",\"description\":\"Directory under root to search; default .\"}},"
    "\"required\":[\"pattern\"]}";
static const char *PARAMS_PROPOSE =
    "{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\",\"description\":\"Capability id (letters, digits, underscore)\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"What it does and produces\"},"
    "\"when\":{\"type\":\"string\",\"description\":\"When the model should choose this capability\"},"
    "\"when_not\":{\"type\":\"string\",\"description\":\"When to avoid this capability\"},"
    "\"tags\":{\"type\":\"string\",\"description\":\"Optional coarse tags\"},"
    "\"outcome\":{\"type\":\"string\",\"description\":\"What success looks like\"},"
    "\"argv\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},"
    "\"description\":\"Executable relative to root, then args\"},"
    "\"parameters\":{\"type\":\"object\"},"
    "\"timeout_sec\":{\"type\":\"integer\"},"
    "\"pass_args\":{\"type\":\"string\"}},"
    "\"required\":[\"name\",\"description\",\"argv\"]}";
static const char *PARAMS_UNIVERSAL =
    "{\"type\":\"object\",\"properties\":{"
    "\"question\":{\"type\":\"string\",\"description\":\"The user question Neo could not answer\"}},"
    "\"required\":[\"question\"]}";
static const char *PARAMS_MEMORY_ADD =
    "{\"type\":\"object\",\"properties\":{"
    "\"text\":{\"type\":\"string\",\"description\":\"Fact or preference to remember\"}},"
    "\"required\":[\"text\"]}";

void capability_matrix_init(capability_matrix_t *m) {
  if (!m) return;
  m->rows = NULL;
  m->count = 0;
  m->cap = 0;
}

static void free_row(cap_row_t *r) {
  if (!r) return;
  free(r->name);
  free(r->source_detail);
  free(r->description);
  free(r->when);
  free(r->when_not);
  free(r->tags);
  free(r->parameters_json);
  free(r->mcp_server);
  free(r->mcp_tool);
  memset(r, 0, sizeof(*r));
}

void capability_matrix_free(capability_matrix_t *m) {
  int i;
  if (!m) return;
  for (i = 0; i < m->count; i++) free_row(&m->rows[i]);
  free(m->rows);
  m->rows = NULL;
  m->count = 0;
  m->cap = 0;
}

const cap_row_t *capability_matrix_find(const capability_matrix_t *m, const char *name) {
  int i;
  if (!m || !name) return NULL;
  for (i = 0; i < m->count; i++) {
    if (m->rows[i].enabled && m->rows[i].name && strcmp(m->rows[i].name, name) == 0)
      return &m->rows[i];
  }
  return NULL;
}

static char *dup_s(const char *s) {
  size_t n;
  char *p;
  if (!s) return NULL;
  n = strlen(s) + 1;
  p = malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

static int ensure_cap(capability_matrix_t *m) {
  cap_row_t *np;
  int ncap;
  if (m->count < m->cap) return 0;
  ncap = m->cap ? m->cap * 2 : 16;
  np = realloc(m->rows, (size_t)ncap * sizeof(cap_row_t));
  if (!np) return -1;
  m->rows = np;
  m->cap = ncap;
  return 0;
}

/* 把选型元数据折进 OpenAI function.description / listing。 */
static char *enrich_desc(const char *base, const char *when, const char *when_not, const char *tags,
                         const char *outcome) {
  char buf[2048];
  if (!when && !when_not && !tags && !outcome) return dup_s(base ? base : "");
  snprintf(buf, sizeof(buf), "%s%s%s%s%s%s%s%s%s", base ? base : "", when ? " When: " : "",
           when ? when : "", when_not ? " Avoid: " : "", when_not ? when_not : "",
           tags ? " Tags: " : "", tags ? tags : "", outcome ? " Outcome: " : "",
           outcome ? outcome : "");
  return dup_s(buf);
}

static int add_row(capability_matrix_t *m, const char *name, cap_source_t src, const char *desc,
                   const char *params, cap_effect_t effect, int builtin_id,
                   const tool_command_t *cmd, const char *when, const char *when_not,
                   const char *tags, const char *outcome) {
  cap_row_t *r;
  const char *use_when = when;
  const char *use_when_not = when_not;
  const char *use_tags = tags;
  const char *use_outcome = outcome;
  if (cmd) {
    if (cmd->when) use_when = cmd->when;
    if (cmd->when_not) use_when_not = cmd->when_not;
    if (cmd->tags) use_tags = cmd->tags;
    if (cmd->outcome) use_outcome = cmd->outcome;
  }
  if (ensure_cap(m) != 0) return -1;
  r = &m->rows[m->count];
  memset(r, 0, sizeof(*r));
  r->name = dup_s(name);
  r->when = use_when ? dup_s(use_when) : NULL;
  r->when_not = use_when_not ? dup_s(use_when_not) : NULL;
  r->tags = use_tags ? dup_s(use_tags) : NULL;
  r->description =
      enrich_desc(desc ? desc : name, use_when, use_when_not, use_tags, use_outcome);
  r->parameters_json = dup_s(params && params[0] ? params : DEFAULT_PARAMS);
  r->source = src;
  r->effect = effect;
  r->enabled = 1;
  r->builtin_id = builtin_id;
  r->command = cmd;
  if (cmd) {
    r->timeout_sec = cmd->timeout_sec;
    r->max_output_bytes = cmd->max_output_bytes;
  }
  if (!r->name || !r->description || !r->parameters_json) {
    free_row(r);
    return -1;
  }
  m->count++;
  return 0;
}

int capability_matrix_build_from_config(capability_matrix_t *m, const agent_config_t *conf) {
  /* 清空后按 Policy 注册：路径 builtin 常驻；run_command/http_get 看开关；
   * commands 来自配置+目录加载；最后 mcp_stdio_load_into_matrix。 */
  int i;
  if (!m) return -1;
  capability_matrix_free(m);
  capability_matrix_init(m);
  if (!conf || !conf->tools.enabled) return 0;

  if (add_row(m, "read_file", CAP_SRC_BUILTIN,
              "Read a UTF-8 text file under the workspace root.", PARAMS_READ, CAP_EFFECT_READ,
              CAP_BUILTIN_READ_FILE, NULL, "Need file contents by relative path.",
              "Do not use for directory listings (list_dir) or search (grep).", "fs,read",
              "File text or ERROR.") != 0)
    return -1;
  if (add_row(m, "write_file", CAP_SRC_BUILTIN,
              "Write content to a file under the workspace root (create/overwrite).", PARAMS_WRITE,
              CAP_EFFECT_WRITE, CAP_BUILTIN_WRITE_FILE, NULL, "Create or fully replace a file.",
              "Do not use to append (append_file) or create dirs only (mkdir).", "fs,write",
              "OK or ERROR.") != 0)
    return -1;
  if (add_row(m, "list_dir", CAP_SRC_BUILTIN,
              "List names of files and subdirectories at a path under the workspace root (non-recursive).",
              PARAMS_LIST, CAP_EFFECT_READ, CAP_BUILTIN_LIST_DIR, NULL,
              "Need names in one directory level.", "Do not use for file contents or recursive trees.",
              "fs,read", "Newline-separated names.") != 0)
    return -1;
  if (add_row(m, "grep", CAP_SRC_BUILTIN,
              "Search files under the workspace root for literal text, or a POSIX extended regex when "
              "regex=true. Optionally return surrounding context lines; each hit is reported as "
              "path:line:text so the next read_file/edit_file can use the line number.",
              PARAMS_GREP, CAP_EFFECT_READ, CAP_BUILTIN_GREP, NULL,
              "Find which files/lines contain a pattern, or locate a definition before editing.",
              "Do not use to read a known single file (read_file) or list one directory (list_dir).",
              "fs,search", "Matching lines as path:line:text.") != 0)
    return -1;
  if (add_row(m, "stat", CAP_SRC_BUILTIN,
              "Return type/size/mtime for a path under the workspace root.", PARAMS_STAT,
              CAP_EFFECT_READ, CAP_BUILTIN_STAT, NULL, "Need metadata without reading body.",
              "Do not use when you need file contents.", "fs,read", "type/size/mtime text.") != 0)
    return -1;
  if (add_row(m, "mkdir", CAP_SRC_BUILTIN,
              "Create a directory under the workspace root. Optional parents=true for mkdir -p.",
              PARAMS_MKDIR, CAP_EFFECT_WRITE, CAP_BUILTIN_MKDIR, NULL, "Need a directory to exist.",
              "Do not use to write file contents.", "fs,write", "OK or ERROR.") != 0)
    return -1;
  if (add_row(m, "append_file", CAP_SRC_BUILTIN,
              "Append UTF-8 text to a file under the workspace root (create if missing).",
              PARAMS_APPEND, CAP_EFFECT_WRITE, CAP_BUILTIN_APPEND_FILE, NULL,
              "Add to end of an existing or new file.", "Do not use to overwrite whole file.",
              "fs,write", "OK or ERROR.") != 0)
    return -1;
  if (add_row(m, "edit_file", CAP_SRC_BUILTIN,
              "Replace an exact snippet in a file under the workspace root.",
              PARAMS_EDIT, CAP_EFFECT_WRITE, CAP_BUILTIN_EDIT_FILE, NULL,
              "Change part of an existing file without rewriting the whole body. "
              "Either replace exact old_string, or replace a start_line..end_line range with content.",
              "Do not use when old_string is not unique, or to create a new file from scratch.",
              "fs,write,code", "OK with replacement count, or ERROR.") != 0)
    return -1;
  if (add_row(m, "glob", CAP_SRC_BUILTIN,
              "List files under the workspace root whose relative path matches a glob.",
              PARAMS_GLOB, CAP_EFFECT_READ, CAP_BUILTIN_GLOB, NULL,
              "Find files by name or relative path pattern.",
              "Do not use to search file contents (grep) or to list one directory (list_dir).",
              "fs,search,code", "Newline-separated relative paths.") != 0)
    return -1;
  if (add_row(m, "apply_patch", CAP_SRC_BUILTIN,
              "Apply several file edits as one unit. Each edit uses either exact old_string/new_string "
              "or a 1-based start_line..end_line range plus content. All edits are validated in memory "
              "first; if any edit fails, no file is written.",
              PARAMS_PATCH, CAP_EFFECT_WRITE, CAP_BUILTIN_APPLY_PATCH, NULL,
              "Change more than one file, or several places, and they must all succeed together.",
              "Do not use for a single small replacement (edit_file) or to create brand-new files.",
              "fs,write,code", "ok files=N edits=M, or ERROR naming the failing edit.") != 0)
    return -1;
  if (add_row(m, "read_document", CAP_SRC_BUILTIN,
              "Extract readable text from a workspace file: PDF, xlsx, csv, plain text. "
              "Images report format and pixel size only; Neo cannot see image content.",
              PARAMS_READ, CAP_EFFECT_READ, CAP_BUILTIN_READ_DOCUMENT, NULL,
              "The file is a PDF, spreadsheet, or other document that read_file would return as binary.",
              "Do not use for ordinary source files (read_file) or to modify the document.",
              "fs,read,document", "Extracted text, image metadata, or ERROR.") != 0)
    return -1;
  if (add_row(m, "delete_file", CAP_SRC_BUILTIN,
              "Delete one regular file under the workspace root. Directories are refused.",
              PARAMS_DELETE, CAP_EFFECT_WRITE, CAP_BUILTIN_DELETE_FILE, NULL,
              "Remove a file that should no longer exist.",
              "Do not use to delete a directory or to clear file contents (edit_file).",
              "fs,write,code", "ok, or ERROR.") != 0)
    return -1;
  if (add_row(m, "copy_file", CAP_SRC_BUILTIN,
              "Copy one regular file to a new path under the workspace root. Fails if dest already exists.",
              PARAMS_COPY, CAP_EFFECT_WRITE, CAP_BUILTIN_COPY_FILE, NULL,
              "Duplicate a source file before editing the copy.",
              "Do not use when dest already exists, or to copy a directory.",
              "fs,write,code", "ok, or ERROR.") != 0)
    return -1;
  if (add_row(m, "move_file", CAP_SRC_BUILTIN,
              "Rename or move one regular file under the workspace root. Fails if dest already exists.",
              PARAMS_COPY, CAP_EFFECT_WRITE, CAP_BUILTIN_MOVE_FILE, NULL,
              "Rename a file or move it to another directory in the workspace.",
              "Do not use when dest already exists, or to move a directory.",
              "fs,write,code", "ok, or ERROR.") != 0)
    return -1;
  if (add_row(m, "find_symbol", CAP_SRC_BUILTIN,
              "Find likely definitions of a symbol name and return path:line:text. "
              "Heuristic, not a language server.",
              PARAMS_SYMBOL, CAP_EFFECT_READ, CAP_BUILTIN_FIND_SYMBOL, NULL,
              "Need where a function, type, class, or macro is defined before reading or editing.",
              "Do not use for arbitrary text search (grep) or a file overview (outline).",
              "fs,search,code", "path:line: definition lines, or no definitions found.") != 0)
    return -1;
  if (add_row(m, "find_references", CAP_SRC_BUILTIN,
              "Find whole-word uses of a symbol and return path:line:text.",
              PARAMS_SYMBOL, CAP_EFFECT_READ, CAP_BUILTIN_FIND_REFERENCES, NULL,
              "Need call sites or uses of a known symbol before changing it.",
              "Do not use to find the definition first (find_symbol) or for regex search (grep).",
              "fs,search,code", "path:line: reference lines, or no references found.") != 0)
    return -1;
  if (add_row(m, "outline", CAP_SRC_BUILTIN,
              "List top-level definitions (functions, structs, classes, macros) with line numbers for one "
              "file or a directory. A quick structural map of unfamiliar code before reading files.",
              PARAMS_OUTLINE, CAP_EFFECT_READ, CAP_BUILTIN_OUTLINE, NULL,
              "Need an overview of a module or repo to find where to start reading.",
              "Do not use to read exact bodies (read_file) or find text matches (grep).",
              "fs,search,code", "path:line: definition lines.") != 0)
    return -1;

  if (conf->tools.directory && conf->tools.directory[0]) {
    if (add_row(m, "propose_capability", CAP_SRC_BUILTIN,
                "Propose a new command capability as a JSON5 file under directory/proposed/ "
                "(not loaded until moved to a load subdir and neo restarts).",
                PARAMS_PROPOSE, CAP_EFFECT_WRITE, CAP_BUILTIN_PROPOSE_CAPABILITY, NULL,
                "Need a new external command capability that is missing from the matrix.",
                "Do not use for one-off shell; drafts are not hot-loaded.", "meta,propose",
                "Path of proposed JSON5 + reminder to move+restart.") != 0)
      return -1;
    if (conf->tools.universal) {
      if (add_row(m, "universal_consult", CAP_SRC_BUILTIN,
                  "When the matrix cannot answer, ask the model for one new capability, "
                  "record it under proposed/, and return a direct answer so the same question can be asked again.",
                  PARAMS_UNIVERSAL, CAP_EFFECT_WRITE, CAP_BUILTIN_NONE, NULL,
                  "The user question is unanswered and no existing cell fits.",
                  "Do not use when an existing capability already answers, or when capability_matrix.universal is false.",
                  "meta,propose", "Recorded capability path plus a direct answer.") != 0)
        return -1;
    }
  }

  /* 仅本地向量记忆开启时暴露；写入 vdb，不写 MEMORY.md */
  if (conf->memory.vector_enabled) {
    if (add_row(m, "memory_add", CAP_SRC_BUILTIN,
                "Store a short fact or preference into Neo local vector memory (not MEMORY.md).",
                PARAMS_MEMORY_ADD, CAP_EFFECT_WRITE, CAP_BUILTIN_MEMORY_ADD, NULL,
                "User asked to remember something, or a durable preference/fact should persist.",
                "Do not store secrets, one-off task chatter, or huge dumps.", "memory",
                "OK with chunk count, or ERROR.") != 0)
      return -1;
  }

  if (conf->tools.shell_enabled) {
    if (add_row(m, "run_command", CAP_SRC_BUILTIN,
                "Run an allowlisted argv under tools.root (no shell). Requires tools.shell_enabled.",
                PARAMS_RUN, CAP_EFFECT_EXEC, CAP_BUILTIN_RUN_COMMAND, NULL,
                "Need a one-off argv under root when no named command fits.",
                "Prefer named commands when available; no shell metacharacters.", "exec",
                "Command stdout/stderr text.") != 0)
      return -1;
  }

  if (conf->tools.web_search_enabled) {
    if (add_row(m, "web_search", CAP_SRC_BUILTIN,
                "Search the public web and return result titles, URLs, and snippets.",
                PARAMS_SEARCH, CAP_EFFECT_NETWORK, CAP_BUILTIN_WEB_SEARCH, NULL,
                "Need current public information and do not already know the page URL.",
                "Do not use when the URL is already known (web_fetch or http_get).",
                "network,search", "Ranked search hits, or ERROR.") != 0)
      return -1;
  }
  if (conf->tools.web_fetch_enabled) {
    if (add_row(m, "web_fetch", CAP_SRC_BUILTIN,
                "Fetch one public https URL and return truncated page text. "
                "Rejects loopback and private addresses.",
                PARAMS_HTTP, CAP_EFFECT_NETWORK, CAP_BUILTIN_WEB_FETCH, NULL,
                "Need the text of a public https page, usually after web_search.",
                "Do not use for local files or non-https URLs.",
                "network,http", "Response body text (may truncate).") != 0)
      return -1;
  }

  if (conf->tools.http_fetch_enabled && conf->tools.http_allow_hosts &&
      conf->tools.http_allow_hosts[0]) {
    if (add_row(m, "http_get", CAP_SRC_BUILTIN,
                "HTTPS GET for allowlisted hosts only. Follows up to 3 redirects, re-checking the allowlist on every hop. Body truncated.", PARAMS_HTTP,
                CAP_EFFECT_NETWORK, CAP_BUILTIN_HTTP_GET, NULL,
                "Fetch HTTPS body from an allowlisted host.",
                "Do not use for non-HTTPS or non-allowlisted hosts.", "network,http",
                "Response body text (may truncate).") != 0)
      return -1;
  }

  for (i = 0; i < conf->tools.command_count; i++) {
    const tool_command_t *cmd = &conf->tools.commands[i];
    const char *desc;
    const char *params;
    cap_effect_t effect = CAP_EFFECT_EXEC;
    if (!cmd->name || !cmd->name[0]) continue;
    if (capability_matrix_find(m, cmd->name)) {
      fprintf(stderr, "neo: capability matrix: skip duplicate name '%s'\n", cmd->name);
      continue;
    }
    desc = (cmd->description && cmd->description[0]) ? cmd->description : cmd->name;
    params = (cmd->parameters_json && cmd->parameters_json[0]) ? cmd->parameters_json : DEFAULT_PARAMS;
    if (strcmp(cmd->name, "project_list") == 0 || strcmp(cmd->name, "project_read") == 0)
      effect = CAP_EFFECT_READ;
    else if (strcmp(cmd->name, "project_write") == 0)
      effect = CAP_EFFECT_WRITE;
    if (add_row(m, cmd->name, CAP_SRC_COMMAND, desc, params, effect, CAP_BUILTIN_NONE, cmd,
                NULL, NULL, NULL, NULL) != 0)
      return -1;
  }

  mcp_stdio_load_into_matrix(conf, m);
  return 0;
}

static int buf_grow(char **buf, size_t *cap, size_t need) {
  char *nbuf;
  size_t ncap = *cap ? *cap : 256;
  while (ncap < need) ncap *= 2;
  if (ncap == *cap) return 0;
  nbuf = realloc(*buf, ncap);
  if (!nbuf) return -1;
  *buf = nbuf;
  *cap = ncap;
  return 0;
}

static int buf_append(char **buf, size_t *len, size_t *cap, const char *s) {
  size_t n;
  if (!s) s = "";
  n = strlen(s);
  if (buf_grow(buf, cap, *len + n + 1) != 0) return -1;
  memcpy(*buf + *len, s, n + 1);
  *len += n;
  return 0;
}

static int buf_append_json_str(char **buf, size_t *len, size_t *cap, const char *s) {
  size_t i;
  if (buf_append(buf, len, cap, "\"") != 0) return -1;
  if (!s) s = "";
  for (i = 0; s[i]; i++) {
    char tmp[8];
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') {
      tmp[0] = '\\';
      tmp[1] = (char)c;
      tmp[2] = '\0';
      if (buf_append(buf, len, cap, tmp) != 0) return -1;
    } else if (c < 0x20) {
      snprintf(tmp, sizeof(tmp), "\\u%04x", c);
      if (buf_append(buf, len, cap, tmp) != 0) return -1;
    } else {
      tmp[0] = (char)c;
      tmp[1] = '\0';
      if (buf_append(buf, len, cap, tmp) != 0) return -1;
    }
  }
  return buf_append(buf, len, cap, "\"");
}

/* 大小写不敏感子串匹配（支持定长 needle，兼容 UTF-8 多字节词片）。 */
static int cap_ci_contains(const char *hay, const char *needle, size_t nlen) {
  size_t hlen, i, j;
  if (!hay || !needle || nlen == 0) return 0;
  hlen = strlen(hay);
  if (hlen < nlen) return 0;
  for (i = 0; i + nlen <= hlen; i++) {
    for (j = 0; j < nlen; j++) {
      unsigned char a = (unsigned char)hay[i + j];
      unsigned char b = (unsigned char)needle[j];
      if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
      if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
      if (a != b) break;
    }
    if (j == nlen) return 1;
  }
  return 0;
}

/*
 * 按 query_hint 对单条能力行计算相关性分数（供弱模型 max_tools_per_turn Top-K 预筛）：
 * - 提取 ASCII 词（长度>=2）与 UTF-8 多字节字符（如中文单字/双字）作为匹配项；
 * - 命中 name +8，命中 tags/when +4，命中 description +2；基础只读导航能力保底 +1。
 */
static int cap_score_row_for_query(const cap_row_t *r, const char *query) {
  int score = 0;
  const unsigned char *p;
  if (!r || !r->name) return 0;
  if (r->builtin_id == CAP_BUILTIN_READ_FILE || r->builtin_id == CAP_BUILTIN_LIST_DIR ||
      r->builtin_id == CAP_BUILTIN_GLOB || r->builtin_id == CAP_BUILTIN_GREP)
    score += 1;
  if (!query || !query[0]) return score;

  p = (const unsigned char *)query;
  while (*p) {
    if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
        *p == '_') {
      const char *start = (const char *)p;
      size_t len = 0;
      while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
             *p == '_') {
        p++;
        len++;
      }
      if (len >= 2) {
        if (cap_ci_contains(r->name, start, len)) score += 8;
        if (cap_ci_contains(r->tags, start, len)) score += 4;
        if (cap_ci_contains(r->when, start, len)) score += 4;
        if (cap_ci_contains(r->description, start, len)) score += 2;
      }
    } else if (*p >= 0xE0 && p[1] && p[2]) {
      /* 3 字节 UTF-8（主要为中文）：按双字词与单字匹配 name/when/tags/description。 */
      const char *ch = (const char *)p;
      if (p[3] >= 0xE0 && p[4] && p[5]) {
        if (cap_ci_contains(r->when, ch, 6) || cap_ci_contains(r->tags, ch, 6)) score += 6;
        if (cap_ci_contains(r->description, ch, 6)) score += 4;
      }
      if (cap_ci_contains(r->when, ch, 3) || cap_ci_contains(r->tags, ch, 3)) score += 2;
      if (cap_ci_contains(r->description, ch, 3)) score += 1;
      p += 3;
    } else {
      p++;
    }
  }
  return score;
}

typedef struct {
  int idx;
  int score;
} cap_ranked_t;

static int cap_cmp_ranked(const void *a, const void *b) {
  const cap_ranked_t *ra = (const cap_ranked_t *)a;
  const cap_ranked_t *rb = (const cap_ranked_t *)b;
  if (rb->score != ra->score) return rb->score - ra->score;
  return ra->idx - rb->idx;
}

/* 按 Model Driver 与任务相关性构造 OpenAI tools JSON：
 * - drv->max_tools_per_turn > 0 且存在 query_hint 时做 Top-K 相关性预筛，避免机械截断漏掉关键工具；
 * - drv->tool_mode == "compact" 时截断过长 description，节省小上下文窗口。
 */
char *capability_matrix_tools_json_for_task(const capability_matrix_t *m,
                                            const model_driver_t *drv,
                                            const char *query_hint) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  int i, first = 1;
  int max_tools = (drv && drv->max_tools_per_turn > 0) ? drv->max_tools_per_turn : 0;
  int compact = (drv && drv->tool_mode && strcmp(drv->tool_mode, "compact") == 0) ? 1 : 0;
  cap_ranked_t *ranked = NULL;
  int n_en = 0;
  int emit_n;

  if (buf_append(&buf, &len, &cap, "[") != 0) {
    free(buf);
    return NULL;
  }
  if (m && m->count > 0) {
    ranked = calloc((size_t)m->count, sizeof(cap_ranked_t));
    if (!ranked) {
      free(buf);
      return NULL;
    }
    for (i = 0; i < m->count; i++) {
      if (!m->rows[i].enabled || !m->rows[i].name) continue;
      ranked[n_en].idx = i;
      ranked[n_en].score =
          (max_tools > 0 && query_hint && query_hint[0])
              ? cap_score_row_for_query(&m->rows[i], query_hint)
              : 0;
      n_en++;
    }
    if (max_tools > 0 && query_hint && query_hint[0] && n_en > max_tools) {
      qsort(ranked, (size_t)n_en, sizeof(cap_ranked_t), cap_cmp_ranked);
    }
    emit_n = (max_tools > 0 && n_en > max_tools) ? max_tools : n_en;

    for (i = 0; i < emit_n; i++) {
      const cap_row_t *r = &m->rows[ranked[i].idx];
      char short_desc[140];
      const char *desc;
      if (!first && buf_append(&buf, &len, &cap, ",") != 0) {
        free(ranked);
        free(buf);
        return NULL;
      }
      first = 0;
      desc = r->description ? r->description : "";
      if (compact && strlen(desc) > 120) {
        size_t n = 120;
        while (n > 0 && ((unsigned char)desc[n] & 0xC0) == 0x80) n--;
        if (n >= sizeof(short_desc) - 4) n = sizeof(short_desc) - 4;
        memcpy(short_desc, desc, n);
        memcpy(short_desc + n, "...", 4);
        desc = short_desc;
      }
      if (buf_append(&buf, &len, &cap, "{\"type\":\"function\",\"function\":{\"name\":") != 0 ||
          buf_append_json_str(&buf, &len, &cap, r->name) != 0 ||
          buf_append(&buf, &len, &cap, ",\"description\":") != 0 ||
          buf_append_json_str(&buf, &len, &cap, desc) != 0 ||
          buf_append(&buf, &len, &cap, ",\"parameters\":") != 0 ||
          buf_append(&buf, &len, &cap,
                     r->parameters_json && r->parameters_json[0] ? r->parameters_json : DEFAULT_PARAMS) !=
              0 ||
          buf_append(&buf, &len, &cap, "}}") != 0) {
        free(ranked);
        free(buf);
        return NULL;
      }
    }
    free(ranked);
  }
  if (buf_append(&buf, &len, &cap, "]") != 0) {
    free(buf);
    return NULL;
  }
  return buf;
}

char *capability_matrix_tools_json_for_driver(const capability_matrix_t *m,
                                              const model_driver_t *drv) {
  return capability_matrix_tools_json_for_task(m, drv, NULL);
}

char *capability_matrix_tools_json(const capability_matrix_t *m) {
  return capability_matrix_tools_json_for_task(m, NULL, NULL);
}

static const char *src_label(cap_source_t s) {
  switch (s) {
    case CAP_SRC_BUILTIN: return "builtin";
    case CAP_SRC_COMMAND: return "command";
    case CAP_SRC_MCP: return "mcp";
    default: return "?";
  }
}

static const char *effect_label(cap_effect_t e) {
  switch (e) {
    case CAP_EFFECT_READ: return "read";
    case CAP_EFFECT_WRITE: return "write";
    case CAP_EFFECT_EXEC: return "exec";
    case CAP_EFFECT_NETWORK: return "network";
    default: return "?";
  }
}

/* 张量的领域轴。标签和名字不够时，按副作用落到 fs 或 ops。 */
static const char *tensor_domain(const cap_row_t *r) {
  const char *n = r && r->name ? r->name : "";
  const char *t = r && r->tags ? r->tags : "";
  if (strstr(t, "code") || strstr(t, "compile") || strncmp(n, "cc_", 3) == 0) return "code";
  if (strstr(t, "git") || strncmp(n, "git_", 4) == 0) return "git";
  if (!r || r->effect == CAP_EFFECT_NETWORK || strncmp(n, "http_", 5) == 0) return "net";
  if (strcmp(n, "propose_capability") == 0 || strcmp(n, "memory_add") == 0 ||
      strcmp(n, "universal_consult") == 0)
    return "meta";
  if (strcmp(n, "date_iso") == 0 || strcmp(n, "uname_info") == 0 || strcmp(n, "pwd_print") == 0)
    return "ops";
  if (r->effect == CAP_EFFECT_EXEC) return "ops";
  return "fs";
}

static const char *tensor_place(const cap_row_t *r) {
  if (r && r->effect == CAP_EFFECT_NETWORK) return "remote";
  return "local";
}

/* 同一格里数字越小越先用：本地读 < 本地写 < 执行 < 出网。 */
static int tensor_cost(const cap_row_t *r) {
  if (!r) return 9;
  if (r->effect == CAP_EFFECT_NETWORK) return 3;
  if (r->effect == CAP_EFFECT_EXEC) return 2;
  if (r->effect == CAP_EFFECT_WRITE) return 1;
  return 0;
}

static int tensor_domain_rank(const char *d) {
  if (!d) return 9;
  if (strcmp(d, "code") == 0) return 0;
  if (strcmp(d, "fs") == 0) return 1;
  if (strcmp(d, "git") == 0) return 2;
  if (strcmp(d, "ops") == 0) return 3;
  if (strcmp(d, "net") == 0) return 4;
  if (strcmp(d, "meta") == 0) return 5;
  return 6;
}

static int tensor_cmp_rows(const cap_row_t *a, const cap_row_t *b) {
  int c = tensor_domain_rank(tensor_domain(a)) - tensor_domain_rank(tensor_domain(b));
  if (c) return c;
  c = tensor_cost(a) - tensor_cost(b);
  if (c) return c;
  return strcmp(a->name ? a->name : "", b->name ? b->name : "");
}

/* 失败的那一格做不到时，在已有行里按「同领域、更高 cost、同一位置」挑下一步。 */
int capability_tensor_expand(const capability_matrix_t *m, const char *failed_name, char *out,
                             size_t out_sz) {
  cap_row_t fake;
  const cap_row_t *failed = NULL;
  const char *domain;
  int failed_cost, i, n = 0, written;
  struct {
    int score;
    const char *name;
  } best[8];
  if (!out || out_sz < 8) return 0;
  out[0] = '\0';
  if (!m || !failed_name || !failed_name[0]) return 0;
  failed = capability_matrix_find(m, failed_name);
  if (!failed) {
    memset(&fake, 0, sizeof(fake));
    fake.name = (char *)failed_name;
    fake.effect = CAP_EFFECT_EXEC;
    failed = &fake;
  }
  domain = tensor_domain(failed);
  failed_cost = tensor_cost(failed);
  for (i = 0; i < m->count; i++) {
    const cap_row_t *r = &m->rows[i];
    const char *rd;
    int score, gap, k;
    if (!r->enabled || !r->name || strcmp(r->name, failed_name) == 0) continue;
    rd = tensor_domain(r);
    score = 0;
    if (strcmp(rd, domain) == 0) score += 4;
    gap = tensor_domain_rank(rd) - tensor_domain_rank(domain);
    if (gap < 0) gap = -gap;
    if (gap == 1) score += 2;
    if (tensor_cost(r) > failed_cost) score += 3;
    else if (tensor_cost(r) == failed_cost) score += 1;
    if (strcmp(tensor_place(r), tensor_place(failed)) == 0) score += 1;
    if (score < 4) continue;
    if (n == 8 && score <= best[7].score) continue;
    k = n < 8 ? n : 7;
    while (k > 0 && best[k - 1].score < score) {
      best[k] = best[k - 1];
      k--;
    }
    if (n < 8) n++;
    best[k].score = score;
    best[k].name = r->name;
  }
  if (n > 4) n = 4;
  if (n == 0) {
    snprintf(out, out_sz, "沿能力张量继续，不要停。用已有能力组合把任务做完。");
    return 0;
  }
  written = snprintf(out, out_sz, "沿能力张量继续，不要停。下一格可调用:");
  for (i = 0; i < n && written > 0 && (size_t)written < out_sz; i++) {
    written += snprintf(out + written, out_sz - (size_t)written, " %s", best[i].name);
  }
  return n;
}

char *capability_matrix_prompt_listing(const capability_matrix_t *m) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  int i, n = 0, any = 0;
  int *idx;
  char line[1536];
  char slice[96];
  char prev_slice[96];
  if (!m || m->count == 0) return dup_s("(none)\n");
  idx = malloc((size_t)m->count * sizeof(int));
  if (!idx) return NULL;
  prev_slice[0] = '\0';
  for (i = 0; i < m->count; i++) {
    if (!m->rows[i].enabled || !m->rows[i].name) continue;
    idx[n++] = i;
  }
  for (i = 1; i < n; i++) {
    int v = idx[i];
    int j = i;
    while (j > 0 && tensor_cmp_rows(&m->rows[idx[j - 1]], &m->rows[v]) > 0) {
      idx[j] = idx[j - 1];
      j--;
    }
    idx[j] = v;
  }
  if (buf_append(&buf, &len, &cap,
                 "# 能力张量  domain × effect × place\n"
                 "名称是某一格上的可执行行。先选领域和位置，再选 cost 更小的本地能力。\n") != 0) {
    free(idx);
    free(buf);
    return NULL;
  }
  for (i = 0; i < n; i++) {
    const cap_row_t *r = &m->rows[idx[i]];
    any = 1;
    snprintf(slice, sizeof(slice), "%s × %s × %s", tensor_domain(r), effect_label(r->effect),
             tensor_place(r));
    if (strcmp(prev_slice, slice) != 0) {
      snprintf(line, sizeof(line), "\n## %s  cost=%d\n", slice, tensor_cost(r));
      if (buf_append(&buf, &len, &cap, line) != 0) {
        free(idx);
        free(buf);
        return NULL;
      }
      snprintf(prev_slice, sizeof(prev_slice), "%s", slice);
    }
    snprintf(line, sizeof(line), "- %s (%s): %s\n", r->name, src_label(r->source),
             r->description ? r->description : "");
    if (buf_append(&buf, &len, &cap, line) != 0) {
      free(idx);
      free(buf);
      return NULL;
    }
    if (r->when) {
      snprintf(line, sizeof(line), "  when: %s\n", r->when);
      if (buf_append(&buf, &len, &cap, line) != 0) {
        free(idx);
        free(buf);
        return NULL;
      }
    }
    if (r->when_not) {
      snprintf(line, sizeof(line), "  when_not: %s\n", r->when_not);
      if (buf_append(&buf, &len, &cap, line) != 0) {
        free(idx);
        free(buf);
        return NULL;
      }
    }
  }
  free(idx);
  if (!any) {
    free(buf);
    return dup_s("(none)\n");
  }
  return buf;
}

int capability_warn_tool_truncation(size_t n_calls, int max_per_turn, FILE *err) {
  if (!err || max_per_turn < 1) return 0;
  if (n_calls <= (size_t)max_per_turn) return 0;
  fprintf(err, "neo: tool_calls truncated to %d (got %zu)\n", max_per_turn, n_calls);
  return 1;
}

int capability_matrix_add_mcp(capability_matrix_t *m, const char *name, const char *description,
                              const char *parameters_json, const char *mcp_server,
                              const char *mcp_tool) {
  cap_row_t *r;
  if (!m || !name || !mcp_server || !mcp_tool) return -1;
  if (capability_matrix_find(m, name)) {
    fprintf(stderr, "neo: capability matrix: skip duplicate MCP name '%s'\n", name);
    return 0;
  }
  if (ensure_cap(m) != 0) return -1;
  r = &m->rows[m->count];
  memset(r, 0, sizeof(*r));
  r->name = dup_s(name);
  r->description = dup_s(description ? description : name);
  r->parameters_json = dup_s(parameters_json && parameters_json[0] ? parameters_json : DEFAULT_PARAMS);
  r->source = CAP_SRC_MCP;
  r->source_detail = dup_s(mcp_server);
  r->mcp_server = dup_s(mcp_server);
  r->mcp_tool = dup_s(mcp_tool);
  r->effect = CAP_EFFECT_EXEC;
  r->enabled = 1;
  r->builtin_id = CAP_BUILTIN_NONE;
  if (!r->name || !r->description || !r->parameters_json || !r->mcp_server || !r->mcp_tool) {
    free_row(r);
    return -1;
  }
  m->count++;
  return 0;
}
