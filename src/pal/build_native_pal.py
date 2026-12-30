#!/usr/bin/env python3
"""Native C11 Audio PAL & Sone executable build driver (`kova build --release`, 0 external DLLs).

Compiles the Sone Windows Core Audio / WASAPI / MMCSS / DSP / Tray PAL with MSVC `/MT`
and links against the static window shell SDK + Windows system libraries only.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT_DIR = ROOT / "kova-out"
OBJ_DIR = OUT_DIR / "obj"
LIB_DIR = OUT_DIR / "lib"
BIN_DIR = OUT_DIR / "bin"

IS_WIN = sys.platform == "win32"
if not IS_WIN:
    raise RuntimeError("Sone native desktop build requires Windows x64 + MSVC Build Tools")

EXE_EXT = ".exe"
OBJ_EXT = ".obj"

# Strictly Windows OS system libraries ONLY — 0 external / third-party runtime DLLs.
WIN_AUDIO_AND_UI_LIBS = [
    # Core Audio / WASAPI / MMCSS / COM / Shell / Hotkeys / Networking
    "ole32.lib",
    "oleaut32.lib",
    "avrt.lib",
    "mmdevapi.lib",
    "propsys.lib",
    "uuid.lib",
    "user32.lib",
    "ws2_32.lib",
    "winmm.lib",
    # Native D2D / DWrite / D3D11 / DComp / Window Shell
    "d2d1.lib",
    "dwrite.lib",
    "windowscodecs.lib",
    "gdi32.lib",
    "shell32.lib",
    "d3d11.lib",
    "dxgi.lib",
    "dcomp.lib",
    "dwmapi.lib",
    "imm32.lib",
    "comctl32.lib",
    "shlwapi.lib",
    "advapi32.lib",
    "bcrypt.lib",
    "psapi.lib",
    "rstrtmgr.lib",
]

# Minimal system libs needed for headless C & Kova L0-L3 unit tests (no D2D/window shell).
WIN_TEST_LIBS = [
    "ole32.lib",
    "oleaut32.lib",
    "avrt.lib",
    "mmdevapi.lib",
    "propsys.lib",
    "uuid.lib",
    "user32.lib",
    "ws2_32.lib",
    "winmm.lib",
    "shell32.lib",
    "advapi32.lib",
    "bcrypt.lib",
    "psapi.lib",
    "shlwapi.lib",
]

# Allowed Windows OS DLLs for `dumpbin /dependents` 0-external-DLL verification.
ALLOWED_SYSTEM_DLL_PREFIXES = (
    "kernel32.dll",
    "user32.dll",
    "gdi32.dll",
    "ole32.dll",
    "oleaut32.dll",
    "avrt.dll",
    "mmdevapi.dll",
    "propsys.dll",
    "ws2_32.dll",
    "winmm.dll",
    "d2d1.dll",
    "dwrite.dll",
    "windowscodecs.dll",
    "shell32.dll",
    "d3d11.dll",
    "dxgi.dll",
    "dcomp.dll",
    "dwmapi.dll",
    "imm32.dll",
    "comctl32.dll",
    "shlwapi.dll",
    "advapi32.dll",
    "bcrypt.dll",
    "psapi.dll",
    "rstrtmgr.dll",
    "ntdll.dll",
    "rpcrt4.dll",
    "combase.dll",
    "api-ms-win-",
    "ext-ms-win-",
)


def lib_path(name: str) -> Path:
    return LIB_DIR / f"{name}.lib"


def find_kova_ui_dir() -> Path:
    candidates: list[Path] = []
    env_dir = os.environ.get("KOVA_UI_DIR", "").strip()
    if env_dir:
        candidates.append(Path(env_dir))
    candidates.append(ROOT / "deps" / "kova-ui")
    candidates.append(ROOT.parent / "kova-ui")
    for cand in candidates:
        if (cand / "include" / "kova" / "pal" / "kova_window_shell.h").is_file():
            return cand.resolve()
    raise RuntimeError(
        "Could not locate kova-ui (include/kova/pal/kova_window_shell.h). "
        "Link deps/kova-ui or set KOVA_UI_DIR."
    )


def ensure_link_dir(target: Path, link: Path) -> None:
    if link.exists() or link.is_symlink():
        return
    link.parent.mkdir(parents=True, exist_ok=True)
    res = subprocess.run(
        ["cmd", "/c", "mklink", "/J", str(link), str(target)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    if res.returncode == 0 and link.exists():
        return
    os.symlink(target, link, target_is_directory=True)


def ensure_kova_ui_links(kova_ui_dir: Path) -> None:
    ensure_link_dir(kova_ui_dir, ROOT / "deps" / "kova-ui")
    for pkg in ("app", "dev", "i18n", "infra", "pal", "ui"):
        ensure_link_dir(kova_ui_dir / "x" / pkg, ROOT / "x" / pkg)


def find_kova_bin() -> str:
    val = os.environ.get("KOVA_BIN", "").strip()
    if val and Path(val).is_file():
        return str(Path(val))
    sdk = os.environ.get("KOVA_SDK_DIR", "").strip()
    if sdk:
        cand = Path(sdk) / "bin" / f"kova{EXE_EXT}"
        if cand.is_file():
            return str(cand)
    found = shutil.which("kova")
    if found:
        return found
    default_nightly = Path(
        r"D:\oss\kova-sdk-nightly-202612242142\kova-v0.0.0-nightly.202612242142-windows-x86_64\bin\kova.exe"
    )
    if default_nightly.is_file():
        return str(default_nightly)
    raise RuntimeError(
        "kova compiler not found. Put <KOVA_SDK_DIR>/bin on PATH or set KOVA_SDK_DIR / KOVA_BIN."
    )


_MSVC_ENV_CACHE: dict[str, str] | None = None


def load_msvc_env() -> dict[str, str]:
    global _MSVC_ENV_CACHE
    if _MSVC_ENV_CACHE is not None:
        return dict(_MSVC_ENV_CACHE)
    env = dict(os.environ)
    if (
        shutil.which("cl", path=env.get("PATH"))
        and shutil.which("lib", path=env.get("PATH"))
        and shutil.which("link", path=env.get("PATH"))
    ):
        _MSVC_ENV_CACHE = dict(env)
        return env

    vswhere_candidates = [
        Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
        / "Microsoft Visual Studio"
        / "Installer"
        / "vswhere.exe",
        Path(os.environ.get("ProgramFiles", r"C:\Program Files"))
        / "Microsoft Visual Studio"
        / "Installer"
        / "vswhere.exe",
    ]
    vs_install = ""
    for vswhere in vswhere_candidates:
        if vswhere.is_file():
            res = subprocess.run(
                [
                    str(vswhere),
                    "-latest",
                    "-products",
                    "*",
                    "-requires",
                    "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-property",
                    "installationPath",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            if res.returncode == 0 and res.stdout.strip():
                vs_install = res.stdout.strip().splitlines()[0].strip()
                break
    if not vs_install:
        raise RuntimeError(
            "MSVC cl.exe not found on PATH and vswhere.exe could not locate Visual Studio Build Tools."
        )
    vcvars = Path(vs_install) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.is_file():
        raise RuntimeError(f"vcvars64.bat not found at {vcvars}")
    res = subprocess.run(
        f'cmd /s /c ""{vcvars}" >nul && set"',
        capture_output=True,
        text=True,
        shell=True,
        check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(f"Failed to run vcvars64.bat (exit {res.returncode}): {res.stderr}")
    msvc_env: dict[str, str] = {}
    for line in res.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if k:
                msvc_env[k] = v
    _MSVC_ENV_CACHE = dict(msvc_env)
    return msvc_env


def run(cmd: list[str], env: dict[str, str] | None = None, cwd: Path = ROOT) -> None:
    res = subprocess.run(cmd, cwd=str(cwd), env=env, check=False)
    if res.returncode != 0:
        raise RuntimeError(f"Command failed (exit {res.returncode}): {' '.join(cmd)}")


def newest_mtime(paths: list[Path]) -> float:
    latest = 0.0
    for p in paths:
        try:
            mt = p.stat().st_mtime
        except OSError:
            continue
        if mt > latest:
            latest = mt
    return latest


def collect_header_mtime(include_dirs: list[Path]) -> float:
    latest = 0.0
    for d in include_dirs:
        if not d.is_dir():
            continue
        for ext in ("*.h", "*.hpp"):
            for p in d.rglob(ext):
                try:
                    mt = p.stat().st_mtime
                except OSError:
                    continue
                if mt > latest:
                    latest = mt
    return latest


def needs_rebuild(out: Path, deps: list[Path], header_mtime: float = 0.0) -> bool:
    if not out.is_file():
        return True
    out_mt = out.stat().st_mtime
    if header_mtime > out_mt:
        return True
    return newest_mtime(deps) > out_mt


def compile_obj(
    src: Path,
    obj: Path,
    includes: list[Path],
    defines: list[str],
    env: dict[str, str],
    header_mtime: float,
) -> Path:
    obj.parent.mkdir(parents=True, exist_ok=True)
    if os.environ.get("SONE_REBUILD_PALS") != "1" and not needs_rebuild(obj, [src, Path(__file__)], header_mtime):
        return obj

    is_cpp = src.suffix.lower() in (".cpp", ".cc", ".cxx")
    cl = shutil.which("cl", path=env.get("PATH")) or "cl.exe"
    cmd = [cl, "/nologo", "/c", "/O2", "/Gy", "/Gw", "/Zc:inline", "/MT", "/utf-8"]
    if is_cpp:
        cmd.extend(["/std:c++20", "/EHsc", "/GR-"])
    else:
        cmd.extend(["/std:c11", "/experimental:c11atomics"])
    for inc in includes:
        cmd.append(f"/I{inc}")
    for d in defines:
        cmd.append(f"/D{d}")
    cmd.extend([f"/Fo{obj}", str(src)])
    run(cmd, env=env)
    return obj


def archive_lib(name: str, objs: list[Path], env: dict[str, str]) -> Path:
    out = lib_path(name)
    out.parent.mkdir(parents=True, exist_ok=True)
    if not needs_rebuild(out, [*objs, Path(__file__)]):
        return out
    if out.is_file():
        out.unlink()
    lib_exe = shutil.which("lib", path=env.get("PATH")) or "lib.exe"
    run([lib_exe, "/nologo", f"/OUT:{out}", *[str(o) for o in objs]], env=env)
    return out


def build_static_lib(
    name: str,
    sources: list[Path],
    includes: list[Path],
    defines: list[str],
    env: dict[str, str],
) -> Path:
    header_mt = collect_header_mtime(includes)
    sub_dir = OBJ_DIR / name
    objs: list[Path] = []
    for src in sources:
        obj = sub_dir / (src.stem + OBJ_EXT)
        objs.append(compile_obj(src, obj, includes, defines, env, header_mt))
    return archive_lib(name, objs, env)


def desktop_sdk(ui: Path) -> Path:
    return Path(os.environ.get("KOVA_UI_DESKTOP_SDK") or ui / "build/window/sdk").resolve()


def sdk_file(ui: Path, relative: str) -> Path:
    path = desktop_sdk(ui) / relative
    if not path.is_file():
        raise RuntimeError(
            f"Missing {path}. Build/install the kova-ui Desktop SDK or set KOVA_UI_DESKTOP_SDK."
        )
    return path


def collect_sone_pal_sources() -> list[Path]:
    pal_dir = ROOT / "src" / "pal"
    # Core Sone C11 PAL translation units (owned by sone-engine-builder).
    ordered = [
        pal_dir / "sone_audio_pal.c",
        pal_dir / "sone_sync_engine.c",
        pal_dir / "sone_mic_dsp.c",
        pal_dir / "sone_win32_shell.c",
    ]
    sources = [p for p in ordered if p.is_file()]
    if not sources:
        raise RuntimeError(
            f"No Sone C11 PAL sources found in {pal_dir}. Expected sone_audio_pal.c etc."
        )
    return sources


def build_pals(kova_ui_dir: Path) -> None:
    env = load_msvc_env()
    ensure_kova_ui_links(kova_ui_dir)
    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    LIB_DIR.mkdir(parents=True, exist_ok=True)
    BIN_DIR.mkdir(parents=True, exist_ok=True)

    pal_inc = ROOT / "src" / "pal"
    drv_inc = ROOT / "driver" / "sone-vad"
    ui_inc = kova_ui_dir / "include"
    ui_pal = kova_ui_dir / "src" / "pal"

    sone_sources = collect_sone_pal_sources()
    build_static_lib(
        "sone_audio_pal",
        [*sone_sources, ui_pal / "sys_pal.c"],
        [pal_inc, drv_inc, ui_inc],
        ["WIN32_LEAN_AND_MEAN", "NOMINMAX", "COBJMACROS"],
        env,
    )
    build_static_lib(
        "sone_render_pal",
        [
            ui_pal / "render_pal.cpp",
            ui_pal / "text_pal_dwrite.cpp",
            ui_pal / "native_host_contract.cpp",
        ],
        [ui_inc, ui_pal],
        ["KOVA_UI_HAS_WEBP=0", "KOVA_UI_CANVAS_D2D=1"],
        env,
    )


def build_kova_app(kova_ui_dir: Path, kova_bin: str, src_rel: str, out_rel: str) -> None:
    env = load_msvc_env()
    ensure_kova_ui_links(kova_ui_dir)
    build_pals(kova_ui_dir)
    out_path = ROOT / out_rel
    out_path.parent.mkdir(parents=True, exist_ok=True)
    libs = [
        str(lib_path("sone_audio_pal")),
        str(lib_path("sone_render_pal")),
        str(sdk_file(kova_ui_dir, "lib/kova_window_shell.lib")),
        *WIN_AUDIO_AND_UI_LIBS,
        "/OPT:REF",
        "/OPT:ICF",
    ]
    env["KOVA_CACHE_DIR"] = str(OUT_DIR / ".kova-cache-app")
    cmd = [
        kova_bin,
        "build",
        str(ROOT / src_rel),
        "--release",
        *[f"--link-lib={lib}" for lib in libs],
        "-o",
        str(out_path),
    ]
    run(cmd, env=env)
    symbols = out_path.with_suffix(out_path.suffix + ".kova_sym")
    if symbols.is_file():
        OBJ_DIR.mkdir(parents=True, exist_ok=True)
        symbols.replace(OBJ_DIR / symbols.name)


def run_c_tests(kova_ui_dir: Path) -> None:
    env = load_msvc_env()
    build_pals(kova_ui_dir)
    test_src = ROOT / "tests" / "test_sone_engine_c.c"
    if not test_src.is_file():
        raise RuntimeError(f"Missing C test source: {test_src}")
    test_exe = BIN_DIR / "test_sone_engine_c.exe"
    cl = shutil.which("cl", path=env.get("PATH")) or "cl.exe"
    cmd = [
        cl,
        "/nologo",
        "/O2",
        "/MT",
        "/std:c11",
        "/experimental:c11atomics",
        "/utf-8",
        f"/I{ROOT / 'src' / 'pal'}",
        f"/I{ROOT / 'driver' / 'sone-vad'}",
        str(test_src),
        str(lib_path("sone_audio_pal")),
        *WIN_TEST_LIBS,
        f"/Fe:{test_exe}",
        f"/Fo:{OBJ_DIR / 'test_sone_engine_c.obj'}",
    ]
    run(cmd, env=env)
    run([str(test_exe)], env=env)


def run_kova_tests(kova_ui_dir: Path, kova_bin: str) -> None:
    env = load_msvc_env()
    ensure_kova_ui_links(kova_ui_dir)
    build_pals(kova_ui_dir)
    libs = [
        str(lib_path("sone_audio_pal")),
        *WIN_TEST_LIBS,
    ]
    link_args = [f"--link-lib={lib}" for lib in libs]
    tests = sorted((ROOT / "tests").glob("test_*.kova"))
    if not tests:
        raise RuntimeError("No Kova test files found in tests/test_*.kova")
    env["KOVA_CACHE_DIR"] = str(OUT_DIR / ".kova-cache-tests")
    for t in tests:
        print(f"=== Running {t.name} ===")
        run([kova_bin, "test", str(t), *link_args], env=env)


def verify_zero_external_dlls(exe_path: Path) -> None:
    env = load_msvc_env()
    if not exe_path.is_file():
        raise RuntimeError(f"Executable not found: {exe_path}")
    dumpbin = shutil.which("dumpbin", path=env.get("PATH")) or "dumpbin.exe"
    res = subprocess.run(
        [dumpbin, "/dependents", str(exe_path)],
        capture_output=True,
        text=True,
        env=env,
        check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(f"dumpbin failed: {res.stderr}")
    deps: list[str] = []
    for line in res.stdout.splitlines():
        s = line.strip()
        if s.lower().endswith(".dll") and " " not in s:
            deps.append(s)
    illegal = [
        d for d in deps
        if not any(d.lower().startswith(pfx) for pfx in ALLOWED_SYSTEM_DLL_PREFIXES)
    ]
    print(f"dumpbin /dependents ({exe_path.name}): {', '.join(deps)}")
    if illegal:
        raise RuntimeError(f"Non-OS external DLL dependencies detected: {illegal}")
    print("PASS: 0 external DLLs (pure Windows OS system libraries only)")


def main() -> int:
    parser = argparse.ArgumentParser(description="Native C11 PAL & Sone executable build driver")
    parser.add_argument("--pal", action="store_true", help="Build native PAL static libs")
    parser.add_argument(
        "--build-kova-app",
        nargs=2,
        metavar=("SRC", "OUT"),
        help="Build Sone executable linked with sone_audio_pal + window shell",
    )
    parser.add_argument("--run-c-tests", action="store_true", help="Compile and run C11 DSP/sync tests")
    parser.add_argument("--run-kova-tests", action="store_true", help="Run all Kova unit & B/S tests")
    parser.add_argument("--verify-zero-dll", metavar="EXE", help="Verify 0 external DLLs via dumpbin")
    args = parser.parse_args()

    kova_ui_dir = find_kova_ui_dir()
    if args.pal:
        build_pals(kova_ui_dir)
        return 0
    if args.build_kova_app:
        kova_bin = find_kova_bin()
        build_kova_app(kova_ui_dir, kova_bin, args.build_kova_app[0], args.build_kova_app[1])
        return 0
    if args.run_c_tests:
        run_c_tests(kova_ui_dir)
        return 0
    if args.run_kova_tests:
        kova_bin = find_kova_bin()
        run_kova_tests(kova_ui_dir, kova_bin)
        return 0
    if args.verify_zero_dll:
        verify_zero_external_dlls(Path(args.verify_zero_dll).resolve())
        return 0

    build_pals(kova_ui_dir)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"build_native_pal.py error: {exc}", file=sys.stderr)
        raise SystemExit(1)
