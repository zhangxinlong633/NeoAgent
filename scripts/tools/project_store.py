#!/usr/bin/env python3
"""Project text storage behind the project_list/read/write matrix rows."""

from __future__ import annotations

import json
import os
import sys
import tempfile
from pathlib import Path


CANONICAL_KINDS = ["requirements", "design", "backlog", "implementation", "testing"]
KIND_ALIASES = {
    "requirements": ["requirements", "requirement", "需求", "需求文档"],
    "design": ["design", "designs", "设计"],
    "backlog": ["backlog", "requirement_pool", "requirements_pool", "tasks", "todo", "需求池", "待办"],
    "implementation": ["implementation", "src", "source", "源码", "实现"],
    "testing": ["testing", "test", "tests", "测试"],
}
KIND_INPUT_ALIASES = {
    "requirements": "requirements", "requirement": "requirements", "需求": "requirements",
    "design": "design", "设计": "design",
    "backlog": "backlog", "requirement_pool": "backlog", "requirements_pool": "backlog", "task": "backlog", "tasks": "backlog", "todo": "backlog", "需求池": "backlog", "待办": "backlog",
    "implementation": "implementation", "implement": "implementation", "src": "implementation", "source": "implementation", "源码": "implementation", "实现": "implementation",
    "testing": "testing", "test": "testing", "tests": "testing", "测试": "testing",
}
BINARY_SUFFIXES = {
    ".png", ".jpg", ".jpeg", ".gif", ".webp", ".pdf", ".zip", ".tar", ".gz",
    ".bz2", ".xz", ".7z", ".exe", ".dll", ".so", ".dylib", ".o", ".a", ".bin",
}
READ_MAX = 65536
WRITE_MAX = 262144


class StoreError(Exception):
    pass


def repository_root() -> Path:
    return Path.cwd().resolve()


def ensure_within(path: Path, root: Path) -> Path:
    resolved = path.resolve(strict=False)
    try:
        resolved.relative_to(root)
    except ValueError as error:
        raise StoreError(f"path escapes repository: {path}") from error
    return resolved


def safe_project_name(value: str) -> str:
    name = str(value or "").strip()
    if not name or name in {".", ".."} or len(name) > 80:
        raise StoreError("project name is empty or invalid")
    if "/" in name or "\\" in name or any(ord(ch) < 32 for ch in name) or name.startswith("."):
        raise StoreError("project name must be one safe directory component")
    return name


def has_material_dir(path: Path) -> bool:
    if not path.is_dir() or path.is_symlink():
        return False
    for aliases in KIND_ALIASES.values():
        for alias in aliases:
            candidate = path / alias
            if candidate.is_dir() and not candidate.is_symlink():
                return True
    return False


def project_root_spec() -> tuple[Path, str]:
    repo = repository_root()
    override = os.environ.get("NEO_PROJECT_ROOT", "").strip()
    if override:
        root = ensure_within(repo / override, repo)
        if root.is_symlink():
            raise StoreError("NEO_PROJECT_ROOT must not be a symlink")
        mode = "single" if has_material_dir(root) else "container"
        return root, mode
    plural = repo / "projects"
    singular = repo / "project"
    if plural.is_dir() and not plural.is_symlink():
        return plural, "container"
    if singular.is_dir() and not singular.is_symlink():
        return singular, "single" if has_material_dir(singular) else "container"
    return plural, "container"


def normalize_kind(value: str) -> str:
    value = str(value or "").strip().lower()
    if value not in KIND_INPUT_ALIASES:
        raise StoreError(f"unknown material kind '{value}'; use {'|'.join(CANONICAL_KINDS)}")
    return KIND_INPUT_ALIASES[value]


def find_kind_dir(project_dir: Path, kind: str) -> Path | None:
    for alias in KIND_ALIASES[kind]:
        candidate = project_dir / alias
        if candidate.is_dir() and not candidate.is_symlink():
            return candidate
    return None


def list_projects(root: Path, mode: str) -> list[dict]:
    if not root.exists():
        return []
    if mode == "single":
        entries = [("project", root)]
    else:
        entries = []
        for child in sorted(root.iterdir(), key=lambda item: item.name):
            if child.name.startswith(".") or child.is_symlink() or not child.is_dir():
                continue
            if has_material_dir(child):
                entries.append((child.name, child))
    result = []
    for name, directory in entries:
        materials = {}
        for kind in CANONICAL_KINDS:
            found = find_kind_dir(directory, kind)
            if not found:
                materials[kind] = None
                continue
            count = sum(1 for item in found.rglob("*") if item.is_file() and not item.is_symlink())
            materials[kind] = {"path": found.relative_to(root).as_posix(), "files": count}
        result.append({"name": name, "materials": materials})
    return result


def configured_project() -> str:
    value = os.environ.get("NEO_PROJECT", "").strip()
    if value:
        return value
    marker = repository_root() / ".neo" / "current_project"
    try:
        if marker.is_file() and not marker.is_symlink():
            return marker.read_text(encoding="utf-8").strip()
    except OSError:
        pass
    return ""


def resolve_project(root: Path, mode: str, requested: str = "", create: bool = False) -> tuple[str, Path]:
    repo = repository_root()
    wanted = str(requested or "").strip()
    if not wanted or wanted.lower() == "current":
        wanted = configured_project()
    if mode == "single":
        if wanted and wanted not in {"project", str(root.name)}:
            raise StoreError("this workspace uses single-project root 'project/'; omit project or use 'project'")
        return "project", root
    projects = list_projects(root, mode)
    if not wanted:
        if len(projects) == 1:
            wanted = projects[0]["name"]
        elif not projects and create:
            raise StoreError("project is required when creating in an empty multi-project root")
        else:
            raise StoreError("project is required; choose one from project_list or set NEO_PROJECT")
    name = safe_project_name(wanted)
    directory = ensure_within(root / name, repo)
    if not directory.exists():
        if not create:
            raise StoreError(f"project '{name}' does not exist")
        directory.mkdir(parents=True, exist_ok=False)
    if not directory.is_dir() or directory.is_symlink():
        raise StoreError(f"project '{name}' is not a directory")
    return name, directory


def relative_file(value: str) -> Path:
    raw = str(value or "").strip()
    if not raw:
        raise StoreError("file is required")
    path = Path(raw)
    if path.is_absolute() or any(part in {"", ".", ".."} for part in path.parts):
        raise StoreError("file must be a clean relative path without '..'")
    if any(ord(ch) < 32 for ch in raw):
        raise StoreError("file contains control characters")
    return path


def read_text(path: Path) -> str:
    if path.is_symlink() or not path.is_file():
        raise StoreError(f"text file does not exist: {path.name}")
    if path.suffix.lower() in BINARY_SUFFIXES:
        raise StoreError(f"binary files are not supported: {path.name}")
    data = path.read_bytes()
    if b"\0" in data[:4096]:
        raise StoreError(f"binary files are not supported: {path.name}")
    return data[:READ_MAX].decode("utf-8", errors="replace")


def action_list(_args: dict) -> str:
    root, mode = project_root_spec()
    projects = list_projects(root, mode)
    return json.dumps({
        "root": root.relative_to(repository_root()).as_posix() if root != repository_root() else ".",
        "mode": mode,
        "projects": projects,
    }, ensure_ascii=False, indent=2)


def action_read(args: dict) -> str:
    repo = repository_root()
    root, mode = project_root_spec()
    name, project_dir = resolve_project(root, mode, args.get("project", ""))
    kind = normalize_kind(args.get("kind", ""))
    material_dir = find_kind_dir(project_dir, kind)
    if not material_dir:
        raise StoreError(f"project '{name}' has no {kind} material directory")
    material_dir = ensure_within(material_dir, repo)
    if args.get("file"):
        path = ensure_within(material_dir / relative_file(args["file"]), repo)
        text = read_text(path)
        return f"# {name} / {kind} / {path.relative_to(material_dir).as_posix()}\n\n{text}"
    chunks = []
    used = 0
    files = sorted(
        (item for item in material_dir.rglob("*") if item.is_file() and not item.is_symlink()),
        key=lambda item: item.relative_to(material_dir).as_posix(),
    )
    for path in files[:64]:
        if path.suffix.lower() in BINARY_SUFFIXES:
            continue
        text = read_text(path)
        header = f"\n## {path.relative_to(material_dir).as_posix()}\n\n"
        room = READ_MAX - used - len(header.encode())
        if room <= 0:
            break
        encoded = text.encode("utf-8")
        if len(encoded) > room:
            text = encoded[:room].decode("utf-8", errors="ignore") + "\n\n[truncated]"
        chunks.append(header + text)
        used += len((header + text).encode("utf-8"))
        if used >= READ_MAX:
            break
    if not chunks:
        return f"# {name} / {kind}\n\n(no text files)"
    return f"# {name} / {kind}\n" + "".join(chunks)


def action_write(args: dict) -> str:
    repo = repository_root()
    root, mode = project_root_spec()
    root.mkdir(parents=True, exist_ok=True)
    if root.is_symlink():
        raise StoreError("project root must not be a symlink")
    name, project_dir = resolve_project(root, mode, args.get("project", ""), create=bool(args.get("create_project")))
    kind = normalize_kind(args.get("kind", ""))
    material_dir = find_kind_dir(project_dir, kind)
    if not material_dir:
        material_dir = project_dir / kind
        material_dir.mkdir(parents=True, exist_ok=False)
    material_dir = ensure_within(material_dir, repo)
    relative = relative_file(args.get("file", ""))
    target = ensure_within(material_dir / relative, repo)
    if target.suffix.lower() in BINARY_SUFFIXES:
        raise StoreError("project_write accepts text files only")
    content = args.get("content")
    if not isinstance(content, str) or "\0" in content:
        raise StoreError("content must be text")
    if len(content.encode("utf-8")) > WRITE_MAX:
        raise StoreError("content exceeds 256 KiB limit")
    write_mode = str(args.get("mode", "replace")).lower()
    if write_mode not in {"replace", "append"}:
        raise StoreError("mode must be 'replace' or 'append'")
    target.parent.mkdir(parents=True, exist_ok=True)
    target = ensure_within(target, repo)
    old = target.read_text(encoding="utf-8") if target.exists() and write_mode == "append" else ""
    if old and not old.endswith("\n"):
        old += "\n"
    final = old + content if write_mode == "append" else content
    fd, temp_name = tempfile.mkstemp(prefix=".project-", suffix=".neotmp", dir=str(target.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(final)
        os.replace(temp_name, target)
    finally:
        if os.path.exists(temp_name):
            os.unlink(temp_name)
    return json.dumps({
        "ok": True,
        "project": name,
        "kind": kind,
        "path": target.relative_to(repo).as_posix(),
        "mode": write_mode,
        "bytes": len(final.encode("utf-8")),
    }, ensure_ascii=False)


def main() -> int:
    action = "list"
    if len(sys.argv) >= 3 and sys.argv[1] == "--action":
        action = sys.argv[2]
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS", "{}"))
        if not isinstance(args, dict):
            raise StoreError("tool arguments must be a JSON object")
        if action == "list":
            output = action_list(args)
        elif action == "read":
            output = action_read(args)
        elif action == "write":
            output = action_write(args)
        else:
            raise StoreError(f"unknown action: {action}")
        print(output)
        return 0
    except (StoreError, OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
