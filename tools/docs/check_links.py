#!/usr/bin/env python3
"""docs/ 链接自检：校验 Markdown 链接与内联代码中的仓库内路径。

用法：
    python3 tools/docs/check_links.py [-v]

检查对象：
  1. Markdown 链接 [text](target)  —— 文件存在性 + 同仓库 .md 的 #anchor；
  2. 形如 `docs/hw_verify/xxx.csv` / `E7_report.md` 的内联代码路径 —— 文件存在性。

解析顺序：先相对当前 Markdown 文件所在目录，再相对仓库根目录；
因此 `build/Debug/can_menu.bin`（根相对）与 `e7_build.log`（同目录）都成立。
通配符（* ? [ ]）、纯锚点、外链与 0x 常量不参与检查。
退出码：0 = 0 断链；1 = 存在断链。
"""
from __future__ import annotations

import re
import sys
import urllib.parse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SKIP_DIRS = {".git", "build", "__pycache__"}
PATH_EXT = {".md", ".csv", ".log", ".txt", ".json", ".bin", ".elf",
            ".py", ".c", ".h", ".map", ".ioc", ".ld"}
# 裸文件名只有在这些“文档/证据”扩展名下才视为路径；
# 源码/产物裸名（can_proto.c、can_menu.bin 等）是符号化引用，不做存在性检查。
BARE_DOC_EXT = {".md", ".csv", ".log", ".json", ".txt"}
LINK_RE = re.compile(r"\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
CODE_RE = re.compile(r"`([^`\n]+)`")
LINE_SUFFIX_RE = re.compile(r":\d+(?:-\d+)?$")


def md_files() -> list[Path]:
    out = []
    for p in ROOT.rglob("*.md"):
        if any(part in SKIP_DIRS for part in p.relative_to(ROOT).parts):
            continue
        out.append(p)
    return sorted(out)


def slugify(text: str) -> str:
    text = re.sub(r"`([^`]*)`", r"\1", text)
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", text)
    text = text.strip().lower()
    text = re.sub(r"[^\w\u4e00-\u9fff\- ]", "", text, flags=re.UNICODE)
    return text.replace(" ", "-")


def anchors(path: Path) -> set[str]:
    found, counts = set(), {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"^#{1,6}\s+(.*?)\s*#*\s*$", line)
        if not m:
            continue
        base = slugify(m.group(1))
        n = counts.get(base, 0)
        counts[base] = n + 1
        found.add(base if n == 0 else f"{base}-{n}")
    return found


def resolve(md: Path, target: str) -> Path | None:
    target = LINE_SUFFIX_RE.sub("", target)
    target = urllib.parse.unquote(target)
    for base in (md.parent, ROOT):
        cand = (base / target).resolve()
        try:
            cand.relative_to(ROOT)
        except ValueError:
            continue
        if cand.is_file():
            return cand
        if target.endswith("/") and cand.is_dir():
            return cand
    return None


def code_candidate(span: str) -> bool:
    s = LINE_SUFFIX_RE.sub("", span.strip())
    if not s or any(ch.isspace() for ch in s):
        return False
    if s.startswith(("http://", "https://", "mailto:", "#", "0x")):
        return False
    if any(ch in s for ch in "*?[]{}<>|="):
        return False
    if "://" in s:
        return False
    if s.endswith("/"):
        return "/" in s          # 仅检查带目录的目录引用
    ext = Path(s).suffix.lower()
    if ext not in PATH_EXT:
        return False
    if "/" not in s:              # 裸文件名：只检查文档/证据类
        return ext in BARE_DOC_EXT
    return True


def main() -> int:
    verbose = "-v" in sys.argv
    broken, checks = [], 0
    md_list = md_files()
    for md in md_list:
        text = md.read_text(encoding="utf-8", errors="replace")
        rel = md.relative_to(ROOT)
        for lineno, line in enumerate(text.splitlines(), 1):
            items = [("md-link", m.group(1)) for m in LINK_RE.finditer(line)]
            items += [("code", m.group(1)) for m in CODE_RE.finditer(line)]
            for kind, raw in items:
                target = raw.strip()
                if kind == "code" and not code_candidate(target):
                    continue
                if target.startswith(("http://", "https://", "mailto:", "#")):
                    continue
                fragment = ""
                path_part = target
                if "#" in target:
                    path_part, fragment = target.split("#", 1)
                if kind == "code":
                    path_part = LINE_SUFFIX_RE.sub("", path_part)
                if not path_part:
                    continue
                checks += 1
                resolved = resolve(md, path_part)
                if resolved is None:
                    broken.append((rel, lineno, kind, target, "missing file"))
                    continue
                if fragment and resolved.suffix == ".md":
                    if slugify(fragment) not in anchors(resolved):
                        broken.append((rel, lineno, kind, target, "missing anchor"))
                if verbose:
                    print(f"OK  {rel}:{lineno}  {target}")
    print(f"checked {checks} references in {len(md_list)} markdown files")
    if broken:
        print(f"BROKEN {len(broken)}:")
        for rel, lineno, kind, target, why in broken:
            print(f"  {rel}:{lineno}  [{kind}] {target}  ({why})")
        return 1
    print("BROKEN 0 — all references resolve")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
