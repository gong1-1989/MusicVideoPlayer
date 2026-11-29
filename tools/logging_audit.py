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

LOG_START_RE = re.compile(r"MVP_LOG_(DEBUG|INFO|WARNING|ERROR|FATAL)\s*\(")
STRING_LITERAL_RE = re.compile(r'"(?:\\.|[^"\\])*"')
URL_TEXT_RE = re.compile(r"\.(?:toString|toEncoded)\s*\(", re.IGNORECASE)
SAFE_URL_WRAP_RE = re.compile(
    r"(?:HttpClient::|HeaderPolicy::|Logging::)?(?:redactUrl|originOnly|redactText)\s*\(",
    re.IGNORECASE,
)
SENSITIVE_FIELD_RE = re.compile(
    r"\b[A-Za-z0-9_]*(?:token|secret|password|passwd|authorization|cookie|"
    r"api[_-]?key|signature|session[_-]?id)\b",
    re.IGNORECASE,
)
URLISH_NAME_RE = re.compile(
    r"\b(?:[A-Za-z0-9_]*(?:Url|URL|url|Uri|URI|uri|Link|link|Href|href)|"
    r"upstream|sourceOrigin)\b"
)
SAFE_URL_ACCESSOR_RE = re.compile(
    r"\.(?:host|scheme|path|fileName|isValid|isEmpty|port|userName|toLocalFile)\s*\(",
    re.IGNORECASE,
)
TOKEN_PREFIX_RE = re.compile(r"\s*\.\s*left\s*\(\s*(\d+)\s*\)", re.IGNORECASE)
BEARER_LITERAL_RE = re.compile(r"Bearer\s+[A-Za-z0-9._~+/=-]{8,}", re.IGNORECASE)


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def strip_string_literals(text: str) -> str:
    return STRING_LITERAL_RE.sub('""', text)


def iter_log_statements(text: str):
    """从宏起点扫描到分号，避免只看单行漏掉跨行日志。"""
    for match in LOG_START_RE.finditer(text):
        index = match.end()
        quote = ""
        escaped = False
        while index < len(text):
            ch = text[index]
            if escaped:
                escaped = False
            elif ch == "\\" and quote:
                escaped = True
            elif quote:
                if ch == quote:
                    quote = ""
            elif ch in {'"', "'"}:
                quote = ch
            elif ch == ";":
                break
            index += 1
        line = text.count("\n", 0, match.start()) + 1
        yield line, text[match.start() : index + 1]


def log_redaction_issues(statement: str) -> list[str]:
    """检查单条日志是否直接输出 URL、令牌、密码、Cookie 等敏感值。"""
    issues: list[str] = []
    code = strip_string_literals(statement)
    # 去掉宏头部的日志分类名，避免 lcSecret 这类变量被误判为敏感字段。
    code = re.sub(r"^\s*MVP_LOG_[A-Z]+\([^)]*\)\s*", "", code)

    if (URL_TEXT_RE.search(code) and URLISH_NAME_RE.search(code)
            and not SAFE_URL_WRAP_RE.search(code)):
        issues.append("URL 直接 toString/toEncoded，未使用 redactUrl/originOnly")

    if BEARER_LITERAL_RE.search(statement):
        issues.append("日志字面量包含 Bearer 凭据")

    for match in SENSITIVE_FIELD_RE.finditer(code):
        prefix = code[max(0, match.start() - 32) : match.start()]
        current_expression = prefix.rsplit("<<", 1)[-1]
        if SAFE_URL_WRAP_RE.search(current_expression):
            continue
        tail = code[match.end() :]
        prefix_match = TOKEN_PREFIX_RE.match(tail)
        if prefix_match and int(prefix_match.group(1)) <= 8:
            # 只允许不足以还原凭据的短前缀，用于把日志和请求对上。
            continue
        issues.append(f"敏感字段 {match.group(0)} 未脱敏")

    # 检查每个 `<<` 后的第一个表达式。安全包装、主机名/路径等访问器放行。
    for chunk in code.split("<<")[1:]:
        expression = chunk.strip().rstrip(";").strip()
        if not expression or expression.startswith('""'):
            continue
        if SAFE_URL_WRAP_RE.match(expression):
            continue
        if URLISH_NAME_RE.search(expression) and not SAFE_URL_ACCESSOR_RE.search(expression):
            issues.append(f"URL 值未脱敏：{expression[:80]}")
    return issues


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


def run_self_test() -> int:
    """验证脱敏检查本身能区分原文、脱敏、短前缀和安全访问器。"""
    cases = [
        ('MVP_LOG_INFO(lcX) << url.toString();', True, "URL 原文"),
        ('MVP_LOG_INFO(lcX) << HttpClient::redactUrl(url);', False, "redactUrl 包装"),
        ('MVP_LOG_INFO(lcX) << "token=" << token.left(6);', False, "令牌短前缀"),
        ('MVP_LOG_INFO(lcX) << token;', True, "完整令牌"),
        ('MVP_LOG_INFO(lcX) << m_token;', True, "成员令牌"),
        ('MVP_LOG_INFO(lcX) << accessToken;', True, "驼峰令牌"),
        ('MVP_LOG_WARNING(lcX) << "Authorization: " << authorization;', True, "鉴权头"),
        ('MVP_LOG_WARNING(lcX) << reply->header(QNetworkRequest::ContentTypeHeader).toString();',
         False, "非 URL 的 toString"),
        ('MVP_LOG_DEBUG(lcX) << localUrl.toLocalFile();', False, "本地路径"),
        ('MVP_LOG_DEBUG(lcX) << finalUrl;', True, "驼峰 URL 变量"),
        ('MVP_LOG_DEBUG(lcX) << url.host();', False, "仅主机名"),
        ('MVP_LOG_INFO(lcX) << "Bearer abcdefghijk";', True, "Bearer 字面量"),
    ]
    failed = False
    for statement, should_fail, label in cases:
        issues = log_redaction_issues(statement)
        if bool(issues) != should_fail:
            print(f"FAIL 自测：{label}，问题={issues}")
            failed = True
        else:
            print(f"PASS 自测：{label}")
    return 1 if failed else 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=".", help="仓库根目录")
    parser.add_argument("--strict", action="store_true", help="把警告也视为失败")
    parser.add_argument("--self-test", action="store_true", help="只验证脱敏检查规则")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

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
    redaction_problems: list[str] = []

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

        for line, statement in iter_log_statements(text):
            for issue in log_redaction_issues(statement):
                redaction_problems.append(f"{relative}:{line} {issue}")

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
    if redaction_problems:
        print("\n[日志脱敏问题]")
        for item in redaction_problems:
            print(f"  - {item}")
    if problems:
        print("\n[清单/配置问题]")
        for item in problems:
            print(f"  - {item}")
    if chinese_warnings:
        print("\n[中文文案提示]")
        for item in chinese_warnings:
            print(f"  - {item}")

    failed = bool(missing or raw_calls or category_problems or problems
                  or redaction_problems)
    if args.strict and chinese_warnings:
        failed = True
    if failed:
        print("\n日志审计失败。")
        return 1
    print("\n日志审计通过。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
