"""Automated 5-layer (L0-L4) architecture, compiler-invariant, LF-only, and branding gate for Sone."""
from __future__ import annotations

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

# L0-L3 must NEVER depend on UI or graphics infra.
FORBIDDEN_IN_L0_L3_PREFIXES = ("x.ui", "x.sone.ui", "x.infra")
ALLOWED_SDK_IN_L1_L3_PREFIXES = ("x.app.service", "x.app.plugin", "x.app.scope", "x.i18n")
ALLOWED_COMMON_PREFIXES = ("std", "x.pal.sys", "builtin")

# Kova 0.5.0 compiler guard: package suffix `transfer` triggers [E0152].
FORBIDDEN_PACKAGE_SUFFIXES = ("transfer",)


def classify_file_layer(rel_posix: str) -> int | None:
    if rel_posix.startswith("x/sone/pal/") or rel_posix == "x/sone/model/types.kova":
        return 0
    if rel_posix.startswith("x/sone/bus/") or rel_posix.startswith("x/sone/i18n/"):
        return 1
    if rel_posix.startswith((
        "x/sone/model/",
        "x/sone/routing/",
        "x/sone/sync/",
        "x/sone/profiles/",
    )):
        return 2
    if rel_posix.startswith("x/sone/service/") or rel_posix.startswith("x/sone/cli/"):
        return 3
    if rel_posix.startswith("x/sone/ui/") or rel_posix.startswith("cmd/sone/"):
        return 4
    return None


def import_target_layer(imp: str) -> int | None:
    if imp == "x.sone.model.types" or imp == "x.sone.pal" or imp.startswith("x.sone.pal."):
        return 0
    if imp == "x.sone.bus" or imp.startswith("x.sone.bus.") or imp == "x.sone.i18n" or imp.startswith("x.sone.i18n."):
        return 1
    if any(
        imp == p or imp.startswith(p + ".")
        for p in ("x.sone.model", "x.sone.routing", "x.sone.sync", "x.sone.profiles")
    ):
        return 2
    if any(imp == p or imp.startswith(p + ".") for p in ("x.sone.service", "x.sone.cli")):
        return 3
    if imp == "x.sone.ui" or imp.startswith("x.sone.ui.") or imp == "cmd.sone" or imp.startswith("cmd.sone."):
        return 4
    return None


def matches_prefix(imp: str, prefixes: tuple[str, ...]) -> bool:
    return any(imp == p or imp.startswith(p + ".") for p in prefixes)


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    out_lines = []
    for line in text.splitlines():
        in_str = False
        esc = False
        cut = len(line)
        for i, ch in enumerate(line):
            if esc:
                esc = False
                continue
            if ch == "\\" and in_str:
                esc = True
                continue
            if ch == '"':
                in_str = not in_str
                continue
            if not in_str and ch == "/" and i + 1 < len(line) and line[i + 1] == "/":
                cut = i
                break
        out_lines.append(line[:cut])
    return "\n".join(out_lines)


def extract_imports(code: str) -> list[str]:
    imports: list[str] = []
    for m in re.finditer(r"^\s*import\s+([A-Za-z_][A-Za-z0-9_.]*)", code, flags=re.M):
        imp = m.group(1).rstrip(".")
        if imp:
            imports.append(imp)
    return imports


def extract_package(code: str) -> str | None:
    m = re.search(r"^\s*package\s+([A-Za-z_][A-Za-z0-9_.]*)", code, flags=re.M)
    return m.group(1) if m else None


def check_kova_invariants(rel: str, code: str, violations: list[str]) -> None:
    pkg = extract_package(code)
    if pkg:
        suffix = pkg.rsplit(".", 1)[-1]
        if suffix in FORBIDDEN_PACKAGE_SUFFIXES:
            violations.append(f"[FORBIDDEN_PKG_SUFFIX] {rel}: package '{pkg}' ends with forbidden '{suffix}' ([E0152])")

    loop_depth = 0
    brace_stack: list[bool] = []
    for lineno, line in enumerate(code.splitlines(), start=1):
        if "Vec[Vec[" in line or "Vec[ Vec[" in line:
            violations.append(f"[NO_NESTED_VEC] {rel}:{lineno}: nested Vec[Vec[...]] is forbidden in Kova 0.5.0")

        stripped = line.strip()
        is_loop_hdr = bool(re.match(r"^(while|for|loop)\b", stripped))
        opens = line.count("{")
        closes = line.count("}")
        if is_loop_hdr and opens > 0:
            loop_depth += 1
            brace_stack.append(True)
            for _ in range(opens - 1):
                brace_stack.append(False)
        else:
            for _ in range(opens):
                brace_stack.append(False)

        if loop_depth > 0 and re.search(r"\b[A-Za-z_][A-Za-z0-9_.]*\s*\+=\s*\"", line):
            violations.append(
                f"[NO_STRING_PLUS_EQ_IN_LOOP] {rel}:{lineno}: avoid String += inside loops; use std.fmt.Buf"
            )

        for _ in range(closes):
            if brace_stack:
                was_loop = brace_stack.pop()
                if was_loop:
                    loop_depth = max(0, loop_depth - 1)


def check_layers(violations: list[str]) -> int:
    checked = 0
    for base in (ROOT / "x" / "sone", ROOT / "cmd" / "sone"):
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*.kova")):
            rel = path.relative_to(ROOT).as_posix()
            layer = classify_file_layer(rel)
            if layer is None:
                violations.append(f"[UNCLASSIFIED_FILE] {rel}: file outside L0-L4 package map")
                continue
            checked += 1
            raw = path.read_text(encoding="utf-8")
            code = strip_comments(raw)
            check_kova_invariants(rel, code, violations)

            if layer == 4:
                continue

            for imp in extract_imports(code):
                if matches_prefix(imp, FORBIDDEN_IN_L0_L3_PREFIXES):
                    violations.append(f"[FORBIDDEN_UI_OR_INFRA] {rel} (L{layer}) imports forbidden '{imp}'")
                    continue
                if matches_prefix(imp, ALLOWED_COMMON_PREFIXES):
                    continue
                if layer >= 1 and matches_prefix(imp, ALLOWED_SDK_IN_L1_L3_PREFIXES):
                    continue
                tgt_layer = import_target_layer(imp)
                if tgt_layer is None:
                    violations.append(f"[UNKNOWN_IMPORT] {rel} (L{layer}) imports unclassified '{imp}'")
                elif tgt_layer > layer:
                    violations.append(f"[LAYER_DAG] {rel} (L{layer}) imports higher layer '{imp}' (L{tgt_layer})")
    return checked


def check_tests(violations: list[str]) -> int:
    checked = 0
    tests_dir = ROOT / "tests"
    if not tests_dir.is_dir():
        return 0
    for path in sorted(tests_dir.rglob("*.kova")):
        checked += 1
        rel = path.relative_to(ROOT).as_posix()
        code = strip_comments(path.read_text(encoding="utf-8"))
        check_kova_invariants(rel, code, violations)
    return checked


def check_branding(violations: list[str]) -> int:
    """Verify user-facing strings in UI, CLI, and README never leak 'Kova' as product brand."""
    checked = 0
    # Check README.md strictly for product brand leakage
    readme = ROOT / "README.md"
    if readme.is_file():
        checked += 1
        txt = readme.read_text(encoding="utf-8")
        for lineno, line in enumerate(txt.splitlines(), start=1):
            if re.search(r"\bkova\b", line, flags=re.I):
                violations.append(f"[BRAND_LEAK] README.md:{lineno}: user-facing README must use 'Sone' branding only")

    # Check string literals in UI, CLI, i18n, and B/S HTML shell for 'Kova' brand leakage
    for base in (ROOT / "x" / "sone" / "ui", ROOT / "x" / "sone" / "i18n", ROOT / "cmd" / "sone", ROOT / "x" / "sone" / "service"):
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*.kova")):
            checked += 1
            rel = path.relative_to(ROOT).as_posix()
            code = strip_comments(path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(code.splitlines(), start=1):
                for m in re.finditer(r'"([^"\\]*(?:\\.[^"\\]*)*)"', line):
                    lit = m.group(1)
                    # Allow HTTP protocol header X-Kova-Service-Major used by x.app.service.http_adapter
                    if "X-Kova-Service" in lit or "kova-" in lit.lower() and "header" in line.lower():
                        continue
                    if re.search(r"\bkova\b", lit, flags=re.I):
                        violations.append(
                            f"[BRAND_LEAK] {rel}:{lineno}: user-facing string literal contains 'Kova': \"{lit}\""
                        )
    return checked


def check_lf_only(violations: list[str]) -> int:
    checked = 0
    exts = {".kova", ".py", ".c", ".h", ".md", ".json", ".ps1"}
    roots = [
        ROOT / "x" / "sone",
        ROOT / "cmd",
        ROOT / "tests",
        ROOT / "scripts",
        ROOT / "src" / "pal",
        ROOT / "driver" / "sone-vad",
        ROOT / "docs",
    ]
    top_files = [ROOT / "mod.kova", ROOT / "README.md", ROOT / ".gitignore", ROOT / ".gitattributes"]
    for path in top_files:
        if path.is_file():
            checked += 1
            if b"\r\n" in path.read_bytes():
                violations.append(f"[CRLF] {path.name}: must use LF-only line endings")
    for base in roots:
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in exts:
                continue
            if "__pycache__" in path.parts:
                continue
            checked += 1
            if b"\r\n" in path.read_bytes():
                rel = path.relative_to(ROOT).as_posix()
                violations.append(f"[CRLF] {rel}: must use LF-only line endings")
    return checked


def main() -> int:
    violations: list[str] = []
    n_layer_files = check_layers(violations)
    n_test_files = check_tests(violations)
    n_brand_files = check_branding(violations)
    n_lf_files = check_lf_only(violations)

    if violations:
        print(f"FAIL check_sone_layers.py ({len(violations)} violation(s)):")
        for v in violations:
            print(f"  - {v}")
        return 1

    print(
        f"PASS check_sone_layers.py: 0 violations "
        f"(L0-L4 files={n_layer_files}, tests={n_test_files}, brand={n_brand_files}, LF files={n_lf_files})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
