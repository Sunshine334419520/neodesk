#!/usr/bin/env python3
"""Bootstrap the pinned upstream WebRTC for NeoRtc.

What it does (idempotent, cached):
  1. Ensures a private depot_tools checkout under <cache>/depot_tools
  2. Syncs WebRTC source at the commit pinned in neortc/webrtc.version
  3. Resets the source tree and applies neortc/patches/*.patch in order
  4. Runs `gn gen` + builds the complete `webrtc` static library
  5. Exports the archive to <cache>/artifacts/<platform>/libwebrtc.a
     and writes <cache>/.neortc/webrtc.stamp for CMake

All state lives under the cache directory (default: <repo>/third_party/webrtc,
overridable with --cache-dir or NEORT_C_WEBRTC_DIR). The local WebRTC checkout
of the developer is never used.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

DEPOT_TOOLS_URL = "https://chromium.googlesource.com/chromium/tools/depot_tools.git"


def log(message: str) -> None:
    print(f"[neortc/webrtc] {message}", flush=True)


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None,
        check: bool = True) -> subprocess.CompletedProcess:
    log("$ " + " ".join(cmd))
    result = subprocess.run(cmd, cwd=str(cwd) if cwd else None, env=env)
    if check and result.returncode != 0:
        raise SystemExit(
            f"[neortc/webrtc] command failed ({result.returncode}): {' '.join(cmd)}"
        )
    return result


def platform_tag() -> str:
    system = platform.system()
    os_name = {"Darwin": "mac", "Linux": "linux", "Windows": "win"}.get(system)
    if os_name is None:
        raise SystemExit(f"[neortc/webrtc] unsupported platform: {system}")
    machine = platform.machine().lower()
    if machine in ("arm64", "aarch64"):
        arch = "arm64"
    elif machine in ("x86_64", "amd64"):
        arch = "x64"
    else:
        raise SystemExit(f"[neortc/webrtc] unsupported architecture: {machine}")
    return f"{os_name}-{arch}"


def read_version(neortc_dir: Path) -> dict[str, str]:
    version_file = neortc_dir / "webrtc.version"
    values: dict[str, str] = {}
    for line in version_file.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key.strip()] = value.strip()
    for key in ("WEBRTC_REPO", "WEBRTC_COMMIT"):
        if not values.get(key):
            raise SystemExit(f"[neortc/webrtc] missing {key} in {version_file}")
    return values


def gn_args() -> str:
    # Keep this list small and reviewable. Trimming/experiments belong here or in patches.
    args = [
        "is_debug = false",
        "rtc_include_tests = false",
        "rtc_build_examples = false",
        "rtc_build_tools = false",
        "proprietary_codecs = true",
        "rtc_use_h264 = true",
        "symbol_level = 1",
        # Use the system libc++ on macOS/Linux so libwebrtc.a shares the same
        # std ABI (std::__1) as NeoDesk targets compiled by CMake. The unsafe
        # buffer Chromium plugin assumes custom-libc++ annotations.
        "use_custom_libcxx = false",
        "clang_use_unsafe_buffers_plugin = false",
        # Keep the archive self-contained without Rust rlib link inputs.
        "rtc_rust = false",
        # Required so FFmpeg includes the H.264 decoder used by H264DecoderImpl.
        "ffmpeg_branding = \"Chrome\"",
        # NeoDesk captures the screen in platform/; WebRTC's Windows Graphics
        # Capture implementation is unused and requires WinRT interfaces newer
        # than the installed SDK baseline.
        "rtc_enable_win_wgc = false",
    ]
    return "\n".join(args) + "\n"


def patch_info(patches_dir: Path) -> tuple[list[Path], str]:
    files = sorted(patches_dir.glob("*.patch"))
    digest = hashlib.sha256()
    for path in files:
        digest.update(path.name.encode("utf-8"))
        digest.update(path.read_bytes())
    return files, digest.hexdigest()


def detect_windows_sdk_version() -> str | None:
    """Finds an installed Windows SDK version (Include + Lib present)."""
    kit_root = Path(
        os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    ) / "Windows Kits" / "10"
    include_root = kit_root / "Include"
    lib_root = kit_root / "Lib"
    if not include_root.is_dir():
        return None
    versions = []
    for entry in include_root.iterdir():
        if (entry.is_dir() and re.fullmatch(r"\d+\.\d+\.\d+\.\d+", entry.name)
                and (lib_root / entry.name).is_dir()):
            versions.append(entry.name)
    if not versions:
        return None
    return max(versions, key=lambda v: tuple(int(part) for part in v.split(".")))


def tool_env(depot_tools: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["PATH"] = str(depot_tools) + os.pathsep + env.get("PATH", "")
    env["DEPOT_TOOLS_UPDATE"] = "0"
    if platform.system() == "Windows":
        env.setdefault("DEPOT_TOOLS_WIN_TOOLCHAIN", "0")
        if "NEORT_WINDOWS_SDK_VERSION" not in env:
            sdk_version = detect_windows_sdk_version()
            if sdk_version:
                env["NEORT_WINDOWS_SDK_VERSION"] = sdk_version
                log(f"using installed Windows SDK {sdk_version}")
    return env


def ensure_depot_tools(cache_dir: Path) -> Path:
    depot_tools = cache_dir / "depot_tools"
    marker = depot_tools / ("gclient.bat" if platform.system() == "Windows" else "gclient")
    if not marker.exists():
        log("cloning depot_tools (private copy under cache dir)")
        depot_tools.parent.mkdir(parents=True, exist_ok=True)
        run(["git", "clone", "--depth", "1", DEPOT_TOOLS_URL, str(depot_tools)])
    if not marker.exists():
        raise SystemExit(f"[neortc/webrtc] depot_tools bootstrap failed: {marker} missing")
    return depot_tools


def write_gclient(cache_dir: Path, repo_url: str) -> None:
    content = (
        "solutions = [\n"
        "  {\n"
        '    "name": "src",\n'
        f'    "url": "{repo_url}",\n'
        '    "deps_file": "DEPS",\n'
        '    "managed": False,\n'
        '    "custom_deps": {},\n'
        '    "custom_vars": {},\n'
        "  },\n"
        "]\n"
    )
    gclient_file = cache_dir / ".gclient"
    if not gclient_file.exists() or gclient_file.read_text(encoding="utf-8") != content:
        gclient_file.write_text(content, encoding="utf-8")


def git_head(src_dir: Path, env: dict[str, str]) -> str | None:
    if not (src_dir / ".git").exists():
        return None
    result = subprocess.run(
        ["git", "-C", str(src_dir), "rev-parse", "HEAD"],
        env=env, capture_output=True, text=True,
    )
    if result.returncode != 0:
        return None
    return result.stdout.strip()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--cache-dir",
        default=os.environ.get("NEORT_C_WEBRTC_DIR", ""),
        help="where depot_tools/WebRTC source/build artifacts live",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=max(1, os.cpu_count() or 1),
        help="parallel jobs for sync and ninja",
    )
    args = parser.parse_args()

    neortc_dir = Path(__file__).resolve().parents[1]
    repo_root = neortc_dir.parents[1]
    cache_dir = Path(args.cache_dir).expanduser().resolve() if args.cache_dir else (
        repo_root / "third_party" / "webrtc"
    )
    cache_dir.mkdir(parents=True, exist_ok=True)

    version = read_version(neortc_dir)
    commit = version["WEBRTC_COMMIT"]
    repo_url = version["WEBRTC_REPO"]
    tag = platform_tag()

    depot_tools = cache_dir / "depot_tools"
    src_dir = cache_dir / "src"
    out_rel = f"out/neortc-{tag}"
    out_dir = src_dir / out_rel
    artifact_dir = cache_dir / "artifacts" / tag
    artifact_name = "webrtc.lib" if platform.system() == "Windows" else "libwebrtc.a"
    artifact = artifact_dir / artifact_name
    stamp_path = cache_dir / ".neortc" / "webrtc.stamp"

    patches, patches_sha = patch_info(neortc_dir / "patches")
    args_text = gn_args()
    args_sha = hashlib.sha256(args_text.encode("utf-8")).hexdigest()

    expected = {
        "commit": commit,
        "platform": tag,
        "gn_args_sha256": args_sha,
        "patches_sha256": patches_sha,
        "artifact": str(artifact),
    }

    if stamp_path.exists() and artifact.exists():
        try:
            current = json.loads(stamp_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            current = {}
        if all(current.get(k) == v for k, v in expected.items()):
            log(f"WebRTC artifacts up to date ({commit[:12]}, {tag}); skipping")
            return 0

    log(f"pinned WebRTC commit: {commit} ({version.get('WEBRTC_REF', '')})")
    log(f"cache dir: {cache_dir}")

    depot_tools = ensure_depot_tools(cache_dir)
    env = tool_env(depot_tools)
    write_gclient(cache_dir, repo_url)

    head = git_head(src_dir, env)
    # gclient writes .gclient_entries only after a complete sync. Checking it
    # avoids skipping missing DEPS (e.g. an interrupted earlier run whose top
    # level src checkout was already at the pinned commit).
    synced = (cache_dir / ".gclient_entries").exists()
    if head != commit or not synced:
        gclient = depot_tools / ("gclient.bat" if platform.system() == "Windows" else "gclient")
        log(f"syncing WebRTC source and DEPS (current HEAD: {head or 'none'})")
        gclient_cmd = [
            str(gclient), "sync",
            "--revision", f"src@{commit}",
            "--no-history",
            "--force",
            "--jobs", str(args.jobs),
        ]
        if platform.system() == "Windows":
            gclient_cmd = ["cmd", "/c", *gclient_cmd]
        run(gclient_cmd, cwd=cache_dir, env=env)
    else:
        log(f"WebRTC DEPS already synced ({commit[:12]})")
    head = git_head(src_dir, env)
    if head != commit:
        raise SystemExit(
            f"[neortc/webrtc] sync ended at {head}, expected {commit}"
        )

    # Always start from a pristine pinned tree before applying our patch set.
    run(["git", "-C", str(src_dir), "reset", "--hard", commit], env=env)
    run(["git", "-C", str(src_dir), "clean", "-fd"], env=env)
    # Chromium's `build` directory is a nested DEPS checkout ignored by the
    # top-level WebRTC repo; revert our build-script patches there as well.
    nested_build = src_dir / "build"
    if (nested_build / ".git").exists():
        run(["git", "-C", str(nested_build), "checkout", "--", "."], env=env)

    for patch in patches:
        log(f"applying patch: {patch.name}")
        run(["git", "-C", str(src_dir), "apply", "--check", str(patch)], env=env)
        run(["git", "-C", str(src_dir), "apply", str(patch)], env=env)

    out_dir.mkdir(parents=True, exist_ok=True)
    args_file = out_dir / "args.gn"
    if not args_file.exists() or args_file.read_text(encoding="utf-8") != args_text:
        args_file.write_text(args_text, encoding="utf-8")

    # WebRTC's DEPS bring prebuilt gn (buildtools/) and ninja (third_party/ninja/).
    system = platform.system()
    if system == "Darwin":
        gn_candidates = [src_dir / "buildtools/mac/gn", depot_tools / "gn"]
        ninja_candidates = [src_dir / "third_party/ninja/ninja", depot_tools / "ninja"]
    elif system == "Linux":
        gn_candidates = [
            src_dir / "buildtools/linux64/gn",
            src_dir / "buildtools/linux/gn",
            depot_tools / "gn",
        ]
        ninja_candidates = [src_dir / "third_party/ninja/ninja", depot_tools / "ninja"]
    else:
        gn_candidates = [src_dir / "buildtools/win/gn.exe", depot_tools / "gn.bat"]
        ninja_candidates = [
            src_dir / "third_party/ninja/ninja.exe",
            depot_tools / "ninja.bat",
        ]

    env_gn = os.environ.get("NEORT_C_GN")
    env_ninja = os.environ.get("NEORT_C_NINJA")
    if env_gn:
        gn_candidates.insert(0, Path(env_gn))
    if env_ninja:
        ninja_candidates.insert(0, Path(env_ninja))

    def first_existing(candidates: list[Path], name: str) -> Path:
        for candidate in candidates:
            if candidate.exists():
                return candidate
        raise SystemExit(
            f"[neortc/webrtc] {name} not found (tried: "
            f"{', '.join(str(c) for c in candidates)})"
        )

    gn = first_existing(gn_candidates, "gn")
    ninja = first_existing(ninja_candidates, "ninja")

    log("running gn gen")
    run([str(gn), "gen", out_rel], cwd=src_dir, env=env)

    log("building WebRTC static library (target: webrtc) - this can take a while on first run")
    run([str(ninja), "-C", out_rel, "-j", str(args.jobs), "webrtc"], cwd=src_dir, env=env)

    candidates = sorted(out_dir.rglob("libwebrtc.a"))
    if not candidates:
        candidates = sorted(out_dir.rglob("webrtc.lib"))
    if not candidates:
        raise SystemExit(f"[neortc/webrtc] built, but no libwebrtc archive found under {out_dir}")
    archive = candidates[0]
    log(f"built archive: {archive}")

    artifact_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(archive, artifact)

    stamp_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = stamp_path.with_suffix(".tmp")
    tmp.write_text(json.dumps(expected, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    tmp.replace(stamp_path)

    log(f"done: {artifact}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
