#!/usr/bin/env python3
"""Build the sketch-independent FMP3 stage for each runtime profile.

This is the release-time half
of the split: CMake, Ninja and Python run here, on a developer machine, and
produce stages that a sketch build can link against with nothing but the
toolchain and esptool that ship with the M5Stack Arduino core.

One directory per profile appears under --output-directory, each holding objs/,
ld/, optionally lib/, link-manifest.json and objects.rsp. See
ports/m5stack_xtensa/runtime/cmake/prebuilt_stage.cmake.

The stages are sketch-independent because cfg is fixed per profile; only the
final link depends on the sketch.

This replaces New-Fmp3PrebuiltStages.ps1, which was the only reason the CI
package job had to run on a Windows runner - everything it drives (CMake, Ninja,
the Xtensa toolchain) is cross-platform already. The PowerShell script was
kept for a while and then deleted, once it was measured on a Windows host that
this script runs there and its stage matches the PowerShell one byte for byte
apart from banner.o's timestamp.

    python scripts/build_prebuilt_stages.py --cmake <path> --ninja <path>
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from arduino_sdk import SdkError, resolve, tool_executable  # noqa: E402

SHIPPED_PROFILES = ["minimal", "m5-unified", "wifi-connect"]
#  'all-in-one' is EXPERIMENTAL: M5Unified + SMP + Wi-Fi in one
#  runtime. Not in the default set and not shipped.
#  bt-classic is LX6 only: the ESP32-S3 has no Bluetooth Classic at all, so
#  it is not a profile the CoreS3 board can offer. build() refuses it for any
#  other chip rather than producing a stage no board can select.
#
#  stock-runtime is ESP32-S3 only: the stock M5Stack core and ESP-IDF archives
#  on FMP3 with FreeRTOS reimplemented (ports/m5stack_xtensa/runtime/stockrt,
#  docs/stock-runtime.md), linked with a script generated from the S3 SDK's
#  sections.ld. It ships from 0.8.0-preview1 on, still labelled experimental
#  in the menu. Like bt-classic it is not in the default set, so it needs its
#  own call (BUILDING.md).
CHIP_ONLY_PROFILES = {"bt-classic": "esp32", "stock-runtime": "esp32s3"}

ALL_PROFILES = SHIPPED_PROFILES + ["all-in-one", "bt-classic", "stock-runtime"]

#  profile -> (application name, application directory, is it outside ports/)
APPLICATIONS = {
    "minimal": ("phase3_arduino_app", "phase3", False),
    "m5-unified": ("phase5_m5_app", "phase5", True),
    "wifi-connect": ("phase9_wifi_connect_app", "wifi_connect", False),
    "all-in-one": ("allinone_app", "allinone", True),
    "bt-classic": ("bt_classic_app", "bt_classic", False),
    "stock-runtime": ("stockrt_app", "stockrt", True),
}
#  (chip, profile) -> the same triple, for a chip whose port keeps a
#  chip-specific application directory for a profile. The esp32c5 wifi-connect
#  application is the C6 one with the attachInterrupt cfg of the C5
#  (arduino_interrupt_c5.cfg, CLIC line 23) in place of arduino_interrupt.cfg:
#  a cfg is not switched with #ifdef (BUILDING.md), so the switch is which
#  .cfg is passed, and that is a directory of its own.
CHIP_APPLICATIONS = {
    ("esp32c5", "wifi-connect"): ("phase9_wifi_connect_app", "wifi_connect_c5", False),
    #  The esp32p4 minimal application is the C6 one with the SMP cfg (the
    #  Arduino task on PRC1, a heartbeat task on PRC2: StampP4 plan P4).
    ("esp32p4", "minimal"): ("phase3_arduino_app", "phase3_p4", False),
    #  The P4's wifi-connect application carries the same CLS_PRC2 liveness
    #  task as its minimal one, and includes none of the native profile's
    #  shim cfg files (the hosted layers bring their own).
    ("esp32p4", "wifi-connect"): ("phase9_wifi_connect_app", "wifi_connect_p4", False),
}
#  Only m5-unified has a self-test application; the others build the same thing
#  either way. The self-test adds a monitor task that prints PASS or FAILED, and
#  belongs to the test suite rather than the product - stages that go into the
#  Boards Manager package are built WITHOUT it.
SELF_TEST_APPLICATIONS = {"m5-unified": "phase5_m5_selftest"}

NEEDS_SDK_HEADERS = {"m5-unified", "wifi-connect", "all-in-one", "bt-classic",
                     "stock-runtime"}
#  Profiles whose configure step runs Python (stock-runtime generates its
#  linker script with scripts/gen_stockrt_ld.py); they get this interpreter.
NEEDS_PYTHON = {"stock-runtime"}
NEEDS_M5_SOURCES = {"m5-unified", "all-in-one"}


class Chip(NamedTuple):
    """How one chip's stages are built.

    Everything that used to be spelled per chip inside main() - which tool
    directory holds the compiler, what the compiler is called, which port
    directory holds the runtime and the applications, which toolchain file
    CMake is given - is a row here, so that adding a chip is adding a row.
    The Xtensa rows carry exactly the strings main() used to build.
    """

    #  Tool directory under <arduino data>/packages/m5stack/tools/.
    tool: str
    #  The compiler driver's name. One multi-target Xtensa driver serves both
    #  Xtensa chips, but the per-chip alias is what target.cmake matches on:
    #  -dumpmachine says "xtensa-esp-elf" for either, so the driver name is
    #  the only thing that can catch building one chip with the other's
    #  settings.
    gcc: str
    #  ports/<port>/{runtime,app}.
    port: str
    #  ports/<port>/runtime/cmake/<toolchain file>.
    toolchain: str
    #  Whether every profile needs the SDK include/lib roots, not only the
    #  ones in NEEDS_SDK_HEADERS. The RISC-V target's own sources include
    #  hal/soc/esp_rom headers, so minimal cannot be configured without them.
    sdk_headers_always: bool
    #  The profiles this chip can stage at all. CHIP_ONLY_PROFILES says which
    #  chip owns a profile; this says which profiles a chip has a port for.
    profiles: frozenset


CHIPS = {
    "esp32s3": Chip(tool="esp-x32", gcc="xtensa-esp32s3-elf-gcc",
                    port="m5stack_xtensa",
                    toolchain="toolchain-xtensa-esp32s3.cmake",
                    sdk_headers_always=False,
                    profiles=frozenset(ALL_PROFILES)),
    #  Every profile but stock-runtime, which is ESP32-S3 only.
    "esp32": Chip(tool="esp-x32", gcc="xtensa-esp32-elf-gcc",
                  port="m5stack_xtensa",
                  toolchain="toolchain-xtensa-esp32.cmake",
                  sdk_headers_always=False,
                  profiles=frozenset(ALL_PROFILES) - {"stock-runtime"}),
    #  ESP32-C6 (RISC-V, single core). The tool and SDK names are the M5Stack
    #  core's (esp-rv32 2601, esp32c6-libs 3.3.9); the port directory and the
    #  toolchain file are what the C6 port adds under ports/m5stack_riscv.
    #  No M5Unified profile: the M5NanoC6 has no display. minimal and
    #  wifi-connect, the two the port's CMakeLists stages (D11); a row that
    #  promised more than the port can stage would turn "no such profile"
    #  into a CMake error further down.
    "esp32c6": Chip(tool="esp-rv32", gcc="riscv32-esp-elf-gcc",
                    port="m5stack_riscv",
                    toolchain="toolchain-riscv-esp32c6.cmake",
                    sdk_headers_always=True,
                    profiles=frozenset({"minimal", "wifi-connect"})),
    #  ESP32-C5 (RISC-V, single core, CLIC). Same tool directory and
    #  compiler as the C6 (the M5Stack core's esp-rv32 2601 serves every
    #  RISC-V chip; the SDK is esp32c5-libs 3.3.9), same port directory
    #  (ports/m5stack_riscv is a chip branch: C5 plan A2), its own
    #  toolchain file. minimal and wifi-connect, the same pair as the C6
    #  (the M5Stamp-C5 has no display either; wifi-connect is C5 plan
    #  stage 3); the drift test holds this set against install_platform.py,
    #  xcheck_compare.py and the release allowlist, so the four move together.
    "esp32c5": Chip(tool="esp-rv32", gcc="riscv32-esp-elf-gcc",
                    port="m5stack_riscv",
                    toolchain="toolchain-riscv-esp32c5.cmake",
                    sdk_headers_always=True,
                    profiles=frozenset({"minimal", "wifi-connect"})),
    #  ESP32-P4 (RISC-V, dual core, CLIC). Same tool directory and compiler
    #  as the C6 / C5; the SDK is esp32p4_es-libs 3.3.9 (arduino_sdk
    #  SDK_TOOL_NAMES: the pre-v3-silicon variant the M5Stamp-P4's default
    #  ChipVariant selects), the port directory is the same chip branch
    #  (StampP4 plan stage A1), its own toolchain file. minimal (stage A)
    #  and wifi-connect (stage B); that wifi-connect is HOSTED - the P4 has
    #  no radio of its own and the stage drives a companion ESP32-C6 over
    #  SDIO, so it is the one wifi-connect that needs a second board. The
    #  chip layer reads no SDK header, but the runtime's configure still
    #  requires the SDK roots (the existence proofs), so the flag is ON.
    "esp32p4": Chip(tool="esp-rv32", gcc="riscv32-esp-elf-gcc",
                    port="m5stack_riscv",
                    toolchain="toolchain-riscv-esp32p4.cmake",
                    sdk_headers_always=True,
                    profiles=frozenset({"minimal", "wifi-connect"})),
}


def sketchbook_libraries() -> Path:
    """arduino-cli's default user directory, per OS.

    Windows and macOS put it under Documents; Linux does not. Assuming
    Documents everywhere is the kind of thing that made these scripts
    Windows-only in the first place.
    """
    if sys.platform.startswith("linux"):
        return Path.home() / "Arduino" / "libraries"
    return Path.home() / "Documents" / "Arduino" / "libraries"


def resolve_program(name: str, explicit: str) -> str:
    if explicit:
        if not Path(explicit).exists():
            raise SystemExit(f"{name} was not found: {explicit}")
        return str(Path(explicit).resolve())
    found = shutil.which(name)
    if found:
        return found
    raise SystemExit(f"{name} was not found. Install it or pass its path.")


def run(program: str, arguments: list[str], what: str, env: dict) -> None:
    completed = subprocess.run([program, *arguments], env=env)
    if completed.returncode != 0:
        raise SystemExit(f"{what} failed (exit={completed.returncode}).")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    #  Defaulted below, once the chip is known: the shipped profiles the chip
    #  has a port for.
    parser.add_argument("--profiles", nargs="+", choices=ALL_PROFILES,
                        default=None)
    parser.add_argument("--library-root", default="")
    parser.add_argument("--output-directory", default="")
    parser.add_argument("--work-directory", default="")
    parser.add_argument("--cmake", default="")
    parser.add_argument("--ninja", default="")
    parser.add_argument("--arduino-data", default="")
    parser.add_argument("--core-version", default="3.3.9")
    parser.add_argument("--m5gfx-source", default="")
    parser.add_argument("--m5unified-source", default="")
    #  Stages are laid out per chip, because a second board (plain M5Core, LX6)
    #  will need its own set.
    parser.add_argument("--chip", choices=list(CHIPS),
                        default="esp32s3")
    parser.add_argument("--self-test", action="store_true",
                        help="build the self-test flavour; use a separate "
                             "--output-directory so the two sets do not "
                             "overwrite each other")
    #  Extra CMake cache entries for the port's runtime, passed through as
    #  -DKEY=VALUE after the ones this script sets. Chip-agnostic; the
    #  configure line is unchanged when it is not given. The first use is
    #  the C6 port's A1_C6_CPU_FREQ_MHZ=80 fallback (docs/c6-port.md), which
    #  could not be reached from here before without calling CMake by hand.
    parser.add_argument("--cmake-define", action="append", default=[],
                        metavar="KEY=VALUE",
                        help="additional CMake cache entry for the runtime "
                             "configure step; repeatable")
    parser.add_argument("--clean", action="store_true")
    args = parser.parse_args(argv)
    for entry in args.cmake_define:
        key, separator, _ = entry.partition("=")
        if not separator or not key:
            raise SystemExit(
                f"--cmake-define needs KEY=VALUE, got: {entry}")
    chip = CHIPS[args.chip]
    if args.profiles is None:
        args.profiles = [name for name in SHIPPED_PROFILES
                         if name in chip.profiles]
    unsupported = sorted(name for name in args.profiles
                         if name not in chip.profiles)
    if unsupported:
        raise SystemExit(
            f"the {args.chip} port has no {', '.join(unsupported)} profile")

    library_root = Path(args.library_root).resolve() if args.library_root \
        else Path(__file__).resolve().parent.parent
    output_directory = Path(args.output_directory).resolve() \
        if args.output_directory \
        else library_root / "build" / "prebuilt" / args.chip
    work_directory = Path(args.work_directory).resolve() \
        if args.work_directory \
        else library_root / "build" / "prebuilt-work" / args.chip

    cmake = resolve_program("cmake", args.cmake)
    ninja = resolve_program("ninja", args.ninja)

    try:
        sdk = resolve(Path(args.arduino_data) if args.arduino_data else None,
                      args.core_version, args.chip)
        package_root = Path(sdk["packageRoot"])
        compiler = tool_executable(package_root, chip.tool, chip.gcc)
        esptool = tool_executable(package_root, "esptool_py", "esptool")
    except SdkError as error:
        raise SystemExit(str(error))

    m5gfx = Path(args.m5gfx_source) if args.m5gfx_source else None
    m5unified = Path(args.m5unified_source) if args.m5unified_source else None
    if NEEDS_M5_SOURCES.intersection(args.profiles):
        #  m5-unified compiles M5GFX and M5Unified on the CMake side, so the
        #  stage has to be built against the same sources the sketch build uses.
        libraries = sketchbook_libraries()
        if m5gfx is None:
            m5gfx = libraries / "M5GFX" / "src"
        if m5unified is None:
            m5unified = libraries / "M5Unified" / "src"
        for required in (m5gfx, m5unified):
            if not required.exists():
                raise SystemExit(
                    f"m5-unified needs the library sources: {required}")

    port = library_root / "ports" / chip.port
    runtime = port / "runtime"
    if not (runtime / "CMakeLists.txt").is_file():
        raise SystemExit(
            f"the {args.chip} port has no runtime to stage: {runtime}")
    fmp3_core = library_root / "third_party" / "fmp3_core"
    if not (fmp3_core / "CMakeLists.txt").is_file():
        raise SystemExit(
            f"fmp3_core submodule is not checked out: {fmp3_core}")

    if args.clean:
        #  Only the profiles being built. Cleaning the whole output directory
        #  would delete the stages of profiles not named, which is how an
        #  install once ended up with one stage instead of the full set.
        for name in args.profiles:
            for stale in (output_directory / name, work_directory / name):
                if stale.exists():
                    shutil.rmtree(stale)
    output_directory.mkdir(parents=True, exist_ok=True)

    #  The toolchain has to be first on PATH for CMake's compiler probe.
    env = dict(os.environ)
    env["PATH"] = str(Path(compiler).parent) + os.pathsep + env.get("PATH", "")

    wrong_chip = sorted(name for name in args.profiles
                        if CHIP_ONLY_PROFILES.get(name, args.chip) != args.chip)
    if wrong_chip:
        raise SystemExit(
            "; ".join(f"the {name} profile is {CHIP_ONLY_PROFILES[name]} only, "
                      f"not {args.chip}" for name in wrong_chip))

    results = []
    for name in args.profiles:
        application_name, directory_name, outside_ports = CHIP_APPLICATIONS.get(
            (args.chip, name), APPLICATIONS[name])
        if args.self_test and name in SELF_TEST_APPLICATIONS:
            application_name = SELF_TEST_APPLICATIONS[name]
        #  The m5-unified application lives outside ports/ in the development
        #  tree, the same split Build-SeamS3M5.ps1 uses.
        application = (library_root / "fmp_app" / directory_name
                       if outside_ports else
                       port / "app" / directory_name)

        build = work_directory / name
        stage = output_directory / name

        configure = [
            "-S", str(runtime),
            "-B", str(build),
            "-G", "Ninja",
            f"-DCMAKE_MAKE_PROGRAM={ninja}",
            f"-DCMAKE_TOOLCHAIN_FILE={runtime / 'cmake' / chip.toolchain}",
            f"-DFMP3_CORE_ROOT={fmp3_core}",
            f"-DFMP3_APPLICATION_DIR={application}",
            f"-DFMP3_APPLICATION_NAME={application_name}",
            f"-DFMP3_RUNTIME_PROFILE={name}",
            f"-DA1_CHIP={args.chip}",
            f"-DARDUINO_SDK_LD_ROOT={sdk['linkerScriptRoot']}",
            f"-DA1_ESPTOOL_EXECUTABLE={esptool}",
        ]
        if name in NEEDS_SDK_HEADERS or chip.sdk_headers_always:
            configure += [
                f"-DARDUINO_SDK_INCLUDE_ROOT={sdk['includeRoot']}",
                f"-DARDUINO_SDK_LIBRARY_ROOT={sdk['libraryRoot']}",
            ]
        if name in NEEDS_PYTHON:
            configure += [f"-DA1_PYTHON_EXECUTABLE={sys.executable}"]
        if name in NEEDS_M5_SOURCES:
            configure += [
                f"-DM5GFX_SOURCE_ROOT={m5gfx}",
                f"-DM5UNIFIED_SOURCE_ROOT={m5unified}",
                f"-DTOPPERS_LIBRARY_SOURCE_ROOT={library_root / 'src'}",
            ]
        configure += [f"-D{entry}" for entry in args.cmake_define]

        print(f"\n=== staging {name} ===", flush=True)
        run(cmake, configure, f"Configuring {name}", env)
        run(cmake, ["--build", str(build), "--target", "fmp3_prebuilt",
                    "--parallel"], f"Staging {name}", env)

        produced = build / "prebuilt"
        if not (produced / "link-manifest.json").is_file():
            raise SystemExit(f"Stage was not produced for {name}.")
        if stage.exists():
            shutil.rmtree(stage)
        shutil.copytree(produced, stage)
        #  "This stage matched its sources as of now": the build above either
        #  re-staged or found nothing to do, and either way the stage is
        #  current. The manifest's own mtime cannot say so - copytree keeps
        #  the time it was staged, and a no-op build leaves that old even
        #  after a source it does not use (a shared CMakeLists.txt) moved on.
        #  install_platform.py reads this beside the stage; it is not inside
        #  it, so nothing distributed changes.
        (output_directory / f"{name}.built").write_text(
            "built by build_prebuilt_stages.py\n", encoding="utf-8")

        manifest = json.loads(
            (stage / "link-manifest.json").read_text(encoding="utf-8"))
        total = sum(p.stat().st_size for p in stage.rglob("*") if p.is_file())
        results.append((name, manifest.get("objectCount", "?"),
                        round(total / (1024 * 1024), 1), stage))

    print("\nPrebuilt FMP3 stages\n")
    print(f"  {'Profile':<14}{'Objects':>8}{'SizeMB':>9}  Stage")
    for name, objects, size, stage in results:
        print(f"  {name:<14}{objects:>8}{size:>9.1f}  {stage}")
    print(f"\nOutput: {output_directory}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
