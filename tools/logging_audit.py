#!/usr/bin/env python3
"""检查日志契约：零日志文件、裸 q* 调用、未知模块分类和中文文案。

用法：
    python tools/logging_audit.py --root .
    python tools/logging_audit.py --root . --strict

退出码 0 表示通过，1 表示存在必须修复的违反项。
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

LOG_MACRO_RE = re.compile(r"MVP_LOG_(DEBUG|INFO|WARNING|ERROR|FATAL)\s*\(\s*(\w+)\s*\)")
RAW_Q_RE = re.compile(r"\bq(?:Debug|Info|Warning|Critical|Fatal)\s*\(")
RAW_QC_RE = re.compile(r"\bqC(?:Debug|Info|Warning|Critical)\s*\(")
FPRINTF_RE = re.compile(r"\bfprintf\s*\(|\bstd::(?:cerr|cout)\b")
CATEGORY_DEF_RE = re.compile(
    r'Q_LOGGING_CATEGORY\s*\(\s*(\w+)\s*,\s*"([^"]+)"\s*\)'
)
MAP_RE = re.compile(r'QStringLiteral\("([^"]+)"\)\s*,\s*QStringLiteral\("([^"]+)"\)')
CJK_RE = re.compile(r"[\u3400-\u9fff]")


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def load_exempt(root: Path) -> tuple[dict[str, str], list[str]]:
    """读取豁免清单；格式为 `路径 | 原因`。"""
    path = root / "docs" / "logging-exempt.txt"
    exempt: dict[str, str] = {}
    problems: list[str] = []
    if not path.exists():
        return exempt, problems
    for line_number, raw in enumerate(read_text(path).splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "|" not in line:
            problems.append(f"{path}:{line_number} 缺少 `| 原因`")
            continue
        file_part, reason = line.split("|", 1)
        relative = file_part.strip().replace("\\", "/")
        if not reason.strip():
            problems.append(f"{path}:{line_number} 豁免原因为空")
            continue
        if relative in exempt:
            problems.append(f"{path}:{line_number} 豁免路径重复：{relative}")
            continue
        exempt[relative] = reason.strip()
    return exempt, problems


def category_table(root: Path) -> tuple[dict[str, str], dict[str, str], list[str]]:
    """返回变量→分类、分类→中文模块名，以及解析错误。"""
    variables: dict[str, str] = {}
    modules: dict[str, str] = {}
    problems: list[str] = []
    for path in sorted((root / "src").rglob("*")):
        if path.suffix.lower() not in {".cpp", ".h"}:
            continue
        text = read_text(path)
        for match in CATEGORY_DEF_RE.finditer(text):
            variables[match.group(1)] = match.group(2)
    logging_cpp = root / "src" / "util" / "Logging.cpp"
    if not logging_cpp.exists():
        return variables, modules, ["缺少 src/util/Logging.cpp"]
    for match in MAP_RE.finditer(read_text(logging_cpp)):
        if match.group(1).startswith("mvp"):
            modules[match.group(1)] = match.group(2)
    return variables, modules, problems


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=".", help="仓库根目录")
    parser.add_argument("--strict", action="store_true", help="把警告也视为失败")
    args = parser.parse_args()

    root = Path(args.root).resolve()
    exempt, exempt_problems = load_exempt(root)
    variables, modules, table_problems = category_table(root)
    problems = list(exempt_problems) + list(table_problems)

    source_files = sorted(
        path for path in (root / "src").rglob("*.cpp") if "third_party" not in path.parts
    )
    covered: list[str] = []
    exempted: list[str] = []
    missing: list[str] = []
    raw_calls: list[str] = []
    category_problems: list[str] = []
    chinese_warnings: list[str] = []

    for path in source_files:
        relative = path.relative_to(root).as_posix()
        text = read_text(path)
        macro_matches = list(LOG_MACRO_RE.finditer(text))
        if macro_matches:
            covered.append(relative)
        elif relative in exempt:
            exempted.append(relative)
        else:
            missing.append(relative)

        if relative != "src/util/Logging.cpp":
            for match in RAW_Q_RE.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                raw_calls.append(f"{relative}:{line} 裸 q* 调用")
            for match in RAW_QC_RE.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                raw_calls.append(f"{relative}:{line} 裸 qC* 调用")
            for match in FPRINTF_RE.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                raw_calls.append(f"{relative}:{line} 直接写 stderr/stdout")

        for match in macro_matches:
            variable = match.group(2)
            line = text.count("\n", 0, match.start()) + 1
            category = variables.get(variable)
            if category is None:
                category_problems.append(
                    f"{relative}:{line} 分类变量 {variable} 没有 Q_LOGGING_CATEGORY 声明"
                )
            elif category not in modules:
                category_problems.append(
                    f"{relative}:{line} 分类 {category} 没有中文模块映射"
                )

            # 日志可能跨行；检查当前行和后续 3 行是否出现中文。
            lines = text.splitlines()
            window = "\n".join(lines[line - 1 : line + 3])
            if not CJK_RE.search(window):
                chinese_warnings.append(f"{relative}:{line} 日志文案未检测到中文")

    source_set = {path.relative_to(root).as_posix() for path in source_files}
    for relative in exempt:
        if relative not in source_set:
            problems.append(f"豁免文件不存在或已移出 src：{relative}")
        elif relative in covered:
            problems.append(f"豁免文件已有日志，请从清单移除：{relative}")

    print(f"源码文件：{len(source_files)}")
    print(f"已有日志：{len(covered)}")
    print(f"显式豁免：{len(exempted)}")
    print(f"缺少归属：{len(missing)}")

    if missing:
        print("\n[缺少日志或豁免]")
        for item in missing:
            print(f"  - {item}")
    if raw_calls:
        print("\n[绕过统一日志]")
        for item in raw_calls:
            print(f"  - {item}")
    if category_problems:
        print("\n[模块分类问题]")
        for item in category_problems:
            print(f"  - {item}")
    if problems:
        print("\n[清单/配置问题]")
        for item in problems:
            print(f"  - {item}")
    if chinese_warnings:
        print("\n[中文文案提示]")
        for item in chinese_warnings:
            print(f"  - {item}")

    failed = bool(missing or raw_calls or category_problems or problems)
    if args.strict and chinese_warnings:
        failed = True
    if failed:
        print("\n日志审计失败。")
        return 1
    print("\n日志审计通过。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
