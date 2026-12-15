#!/usr/bin/env bash
# neo cc_build_run：编译并运行 C 源文件（相对 capability_matrix.root）。
# 仅读 NEO_TOOL_ARGS 的 source / sources / include / args，不拼 shell；产物写入 .neo/cc_build_run/。
# 单文件：{"source":"hello.c"}；多文件工程：{"sources":["src/main.c","src/math_ops.c"],"include":["src"]}
# 能力：capabilities/local/cc_build_run.json5
set -euo pipefail

exec python3 - <<'PY'
import json, os, re, shutil, subprocess, sys

raw = os.environ.get("NEO_TOOL_ARGS") or "{}"
try:
    obj = json.loads(raw)
except json.JSONDecodeError:
    print("ERROR: bad NEO_TOOL_ARGS JSON", file=sys.stderr)
    sys.exit(2)

PATH_RE = re.compile(r"[0-9A-Za-z_\-\./]+")


def clean_rel(value, what):
    """相对路径校验：禁绝对路径与 .. 段；只允许安全字符。"""
    if not isinstance(value, str) or not value.strip():
        print("ERROR: %s must be a non-empty string" % what, file=sys.stderr)
        sys.exit(2)
    value = value.strip()
    if value.startswith("/") or ".." in value.split("/"):
        print("ERROR: %s must be a relative path without '..'" % what, file=sys.stderr)
        sys.exit(2)
    if not PATH_RE.fullmatch(value):
        print("ERROR: invalid %s path characters" % what, file=sys.stderr)
        sys.exit(2)
    return value


sources = []
if isinstance(obj, dict) and obj.get("sources") is not None:
    if not isinstance(obj["sources"], list) or not obj["sources"]:
        print("ERROR: sources must be a non-empty array", file=sys.stderr)
        sys.exit(2)
    if len(obj["sources"]) > 32:
        print("ERROR: too many sources (max 32)", file=sys.stderr)
        sys.exit(2)
    sources = [clean_rel(s, "source") for s in obj["sources"]]
elif isinstance(obj, dict) and obj.get("source") is not None:
    sources = [clean_rel(obj["source"], "source")]
else:
    print("ERROR: source or sources required", file=sys.stderr)
    sys.exit(2)

for src in sources:
    if not src.endswith(".c"):
        print("ERROR: source must end with .c: " + src, file=sys.stderr)
        sys.exit(2)
    if not os.path.isfile(src):
        print("ERROR: source file not found: " + src, file=sys.stderr)
        sys.exit(2)

includes = []
if isinstance(obj, dict) and obj.get("include") is not None:
    if not isinstance(obj["include"], list):
        print("ERROR: include must be an array of relative dirs", file=sys.stderr)
        sys.exit(2)
    if len(obj["include"]) > 16:
        print("ERROR: too many include dirs", file=sys.stderr)
        sys.exit(2)
    for inc in obj["include"]:
        rel = clean_rel(inc, "include")
        if not os.path.isdir(rel):
            print("ERROR: include dir not found: " + rel, file=sys.stderr)
            sys.exit(2)
        includes.append(rel)

# 源文件各自所在目录自动加入搜索路径：多文件工程通常 #include 同级头文件。
auto_dirs = []
for src in sources:
    d = os.path.dirname(src)
    if d and d not in auto_dirs:
        auto_dirs.append(d)

extra = obj.get("args") or []
if not isinstance(extra, list) or not all(isinstance(a, str) for a in extra):
    print("ERROR: args must be an array of strings", file=sys.stderr)
    sys.exit(2)
if len(extra) > 16:
    print("ERROR: too many args", file=sys.stderr)
    sys.exit(2)
for a in extra:
    if len(a) > 256 or "\x00" in a:
        print("ERROR: invalid arg", file=sys.stderr)
        sys.exit(2)

cc = None
for cand in ("/usr/bin/cc", "/usr/bin/clang", "/usr/bin/gcc"):
    if os.path.isfile(cand):
        cc = cand
        break
if cc is None:
    for name in ("cc", "clang", "gcc"):
        found = shutil.which(name)
        if found:
            cc = found
            break
if cc is None:
    print("ERROR: no C compiler found (cc/clang/gcc)", file=sys.stderr)
    sys.exit(2)

outdir = os.path.join(".neo", "cc_build_run")
os.makedirs(outdir, exist_ok=True)
# 多文件工程用第一个源文件的名字命名产物；单文件保持原样。
stem = os.path.splitext(os.path.basename(sources[0]))[0]
binary = os.path.join(outdir, stem)

cmd = [cc, "-O0", "-Wall", "-o", binary]
for d in includes + auto_dirs:
    cmd.append("-I" + d)
cmd.extend(sources)

try:
    build = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
except subprocess.TimeoutExpired:
    print("ERROR: compile timed out", file=sys.stderr)
    sys.exit(1)

if build.returncode != 0:
    msg = (build.stderr or build.stdout or "").strip()
    print("ERROR: compile failed:\n" + msg[:2000], file=sys.stderr)
    sys.exit(1)

try:
    run = subprocess.run(
        [os.path.abspath(binary)] + extra,
        capture_output=True, text=True, timeout=30,
    )
except subprocess.TimeoutExpired:
    print("ERROR: program timed out", file=sys.stderr)
    sys.exit(1)

print("compiler: " + cc)
print("sources:  " + " ".join(sources))
print("binary:   " + binary)
print("exit:     %d" % run.returncode)
print("--- stdout ---")
sys.stdout.write(run.stdout)
if run.stderr:
    print("--- stderr ---")
    sys.stderr.write(run.stderr)
PY
