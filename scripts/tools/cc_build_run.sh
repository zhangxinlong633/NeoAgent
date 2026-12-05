#!/usr/bin/env bash
# neo cc_build_run：编译并运行一个 C 源文件（相对 capability_matrix.root）。
# 仅读 NEO_TOOL_ARGS.source / .args，不拼 shell；产物写入 .neo/cc_build_run/。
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

src = obj.get("source") if isinstance(obj, dict) else None
if not isinstance(src, str) or not src.strip():
    print("ERROR: source (string) required", file=sys.stderr)
    sys.exit(2)
src = src.strip()

# 路径沙箱：相对路径，禁止绝对路径与 .. 段
if src.startswith("/") or ".." in src.split("/"):
    print("ERROR: source must be a relative path without '..'", file=sys.stderr)
    sys.exit(2)
if not re.fullmatch(r"[0-9A-Za-z_\-\./]+", src):
    print("ERROR: invalid source path characters", file=sys.stderr)
    sys.exit(2)
if not src.endswith(".c"):
    print("ERROR: source must end with .c", file=sys.stderr)
    sys.exit(2)
if not os.path.isfile(src):
    print("ERROR: source file not found: " + src, file=sys.stderr)
    sys.exit(2)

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
stem = os.path.splitext(os.path.basename(src))[0]
binary = os.path.join(outdir, stem)

try:
    build = subprocess.run(
        [cc, "-O0", "-Wall", "-o", binary, src],
        capture_output=True, text=True, timeout=60,
    )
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
print("binary:   " + binary)
print("exit:     %d" % run.returncode)
print("--- stdout ---")
sys.stdout.write(run.stdout)
if run.stderr:
    print("--- stderr ---")
    sys.stderr.write(run.stderr)
PY
