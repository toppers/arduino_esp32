#!/usr/bin/env python3
"""Derive the stock-runtime XIP linker script from the M5 one.

The stock-runtime profile (EXPERIMENTAL) links the stock M5Stack core and the
ESP-IDF archives on FMP3. Its linker script is esp32s3_xip_m5.ld with the
changes below, and part of them is taken from the SDK's own sections.ld (the
ldgen output that says which IDF code and constants must stay reachable with
the flash cache disabled). Generating it at stage time, instead of keeping a
hand-edited copy, keeps those rules in step with the SDK the stage is built
against.

Every edit asserts that its anchor occurs exactly once, so a changed source
script fails here instead of producing a silently different layout.

    python gen_stockrt_ld.py --source-ld <esp32s3_xip_m5.ld>
        --sections-ld <sdk>/<memory type>/sections.ld --output <out.ld>

The output names no path of the build machine: the patterns it adds are
archive and object file names only.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

#  The ESP_SYSTEM_INIT_FN entries this runtime runs, in the stock priority
#  order (archive, object, priority). stockrt_startup.c runs whatever is
#  kept, by stage (CORE, SECONDARY); everything else is discarded below.
#  Left out on purpose: brownout, efuse/security, coredump, the task
#  watchdog, the IDF FreeRTOS start-up.
INIT_FNS = [
    ("core.a", "esp32-hal-misc.c.o", 99),
    ("libheap.a", "heap_caps_init.c.obj", 100),
    ("libesp_timer.a", "esp_timer.c.obj", 100),
    ("libesp_timer.a", "esp_timer_init.c.obj", 101),
    ("libnewlib.a", "init.c.obj", 102),
    ("libesp_psram.a", "esp_psram.c.obj", 103),
    ("libesp_system.a", "startup_funcs.c.obj", 105),
    ("libesp_driver_uart.a", "uart_vfs.c.obj", 110),
    ("libesp_driver_usb_serial_jtag.a", "usb_serial_jtag_vfs.c.obj", 112),
    ("libvfs.a", "nullfs.c.obj", 113),
    ("libesp_vfs_console.a", "vfs_console.c.obj", 114),
    ("libnewlib.a", "init.c.obj", 115),
    ("libesp_system.a", "startup_funcs.c.obj", 130),
    ("libesp_system.a", "startup_funcs.c.obj", 203),
    ("libesp_system.a", "startup_funcs.c.obj", 204),
    #  HWCDC's operator bool reads the connection state this keeps; the
    #  runtime drives its tick hook from an esp_timer.
    ("libesp_driver_usb_serial_jtag.a",
     "usb_serial_jtag_connection_monitor.c.obj", 230),
    ("libesp_system.a", "startup_funcs.c.obj", 999),
]

#  The runtime objects spi_flash reaches with the cache disabled (the lock,
#  the IPC, the FreeRTOS API). IDF keeps libfreertos in IRAM for the same
#  reason. Stage object names, as prebuilt_stage.cmake renames them.
IRAM_RUNTIME_OBJECTS = ["stockrt_freertos.o", "stockrt_fmp_glue.o"]

#  IROM entries 0..47 (3MB of code, the size of the largest app partition
#  the CoreS3 offers), DROM from entry 48. flash_cache_init.c is built with
#  the same count (TOPPERS_XIP_IROM_ENTRIES) for this profile.
IROM_ENTRIES = 48


def replace_once(text: str, old: str, new: str) -> str:
    if text.count(old) != 1:
        raise SystemExit(f"gen_stockrt_ld: anchor not found exactly once:\n{old}")
    return text.replace(old, new)


def replace_line(text: str, prefix: str, new: str) -> str:
    """Replace the one line that starts with prefix, its comment included."""
    lines = text.split("\n")
    hits = [i for i, line in enumerate(lines) if line.startswith(prefix)]
    if len(hits) != 1:
        raise SystemExit(f"gen_stockrt_ld: line not found exactly once:\n{prefix}")
    lines[hits[0]] = new
    return "\n".join(lines)


def insert_before_line(text: str, line: str, new: str) -> str:
    if text.count("\n" + line + "\n") != 1:
        raise SystemExit(f"gen_stockrt_ld: line not found exactly once:\n{line}")
    return text.replace("\n" + line + "\n", "\n" + new + line + "\n")


def insert_after(text: str, anchor: str, new: str) -> str:
    return replace_once(text, anchor, anchor + new)


def lib_rules(sections: str, name: str, segment: str) -> list[str]:
    """The *lib<...>.a rules of one output section of sections.ld."""
    match = re.search(r"\n  " + re.escape(name) + r" :.*?\n  \} > " + segment,
                      sections, re.S)
    if not match:
        raise SystemExit(f"gen_stockrt_ld: {name} not found in sections.ld")
    rules = [line.strip() for line in match.group(0).split("\n")]
    rules = [rule for rule in rules
             if rule.startswith("*lib") and not rule.startswith("*libfreertos.a")]
    if not rules:
        raise SystemExit(f"gen_stockrt_ld: no library rules in {name}")
    return rules


def generate(source: str, sections: str) -> str:
    ld = source
    irom_kb = IROM_ENTRIES * 64

    ld = replace_line(
        ld, "  IROM (rx) : ORIGIN = 0x42000000, LENGTH = 4096k",
        f"  IROM (rx) : ORIGIN = 0x42000000, LENGTH = {irom_kb}k"
        f"   /* stock-runtime: entries 0..{IROM_ENTRIES - 1} */")
    ld = replace_line(
        ld, "  DROM (r)  : ORIGIN = 0x3C100000, LENGTH = 4096k",
        f"  DROM (r)  : ORIGIN = 0x{0x3C000000 + (IROM_ENTRIES << 16):08X},"
        f" LENGTH = 4096k   /* stock-runtime: from entry {IROM_ENTRIES} */")

    #  IRAM from 0x40374000, as in the stock layout: with a 16KB instruction
    #  cache the first 16KB are SRAM0, which has no data-bus alias, so using
    #  them costs no heap. The rest is SRAM1 (0x40378000 is 0x3FC88000 on the
    #  data bus). The two regions overlap here; .dram_dummy below moves the
    #  data past the end of the code.
    ld = replace_line(
        ld, "  IRAM (rwx): ORIGIN = 0x40378000, LENGTH = 64k",
        "  IRAM (rwx): ORIGIN = 0x40374000, LENGTH = 112k"
        "    /* stock-runtime: SRAM0 16k, then phys 0x3FC88000-0x3FCA0000 */")
    ld = replace_line(
        ld, "  DRAM (rw) : ORIGIN = 0x3FC98000, LENGTH = 0x43700",
        "  DRAM (rw) : ORIGIN = 0x3FC88000, LENGTH = 0x53700"
        " /* stock-runtime: phys 0x3FC88000-0x3FCDB700, see .dram_dummy */")
    #  16 bytes of padding for the CPU's instruction prefetch, as in the
    #  stock sections.ld.
    ld = insert_before_line(
        ld, "  .data : ALIGN(4)",
        "  /* stock-runtime: skip the SRAM1 the code above occupies */\n"
        "  _iram_end = ALIGN(ADDR(.iram_boot) + SIZEOF(.iram_boot) + 16, 16);\n"
        "  .dram_dummy (NOLOAD) :\n"
        "  {\n"
        "    . += MAX(_iram_end, 0x40378000) - 0x40378000;\n"
        "  } > DRAM\n")

    #  Code that must run with the cache off: the stock rules, then the
    #  runtime objects. Earlier rules win, so these go ahead of the flash
    #  catch-alls.
    iram = "".join(f"    {rule}\n"
                   for rule in lib_rules(sections, ".iram0.text", "iram0_0_seg"))
    iram += "".join(f"    *{name}(.literal .literal.* .text .text.*)\n"
                    for name in IRAM_RUNTIME_OBJECTS)
    ld = insert_after(
        ld,
        "    *libpsram.a:ps_mspi_delay.o(.literal .literal.* .text .text.*)\n",
        "    /* stock-runtime: stock IDF noflash code, and the runtime that\n"
        "       stands in for libfreertos (IDF keeps that in IRAM) */\n" + iram)

    #  Constants read with the cache off. In this script .flash_rodata comes
    #  before .data, so its catch-all would win over the stock per-file DRAM
    #  rules (the spi_flash chip driver tables were read from flash with the
    #  cache off and the CPU stalled). Take those files out of the catch-all
    #  and put their whole rodata in DRAM.
    dram_rules = "\n".join(lib_rules(sections, ".dram0.data", "dram0_0_seg"))
    dram_files = sorted(set(re.findall(r"(\*lib[a-z0-9_]+\.a:[A-Za-z0-9_]+\.\*)",
                                       dram_rules)))
    if not dram_files:
        raise SystemExit("gen_stockrt_ld: no DRAM-rodata files in sections.ld")
    exclude = "EXCLUDE_FILE(" + " ".join(dram_files) + ")"
    ld = replace_once(
        ld, "    *(.rodata .rodata.* .constdata .constdata.*)\n",
        f"    *({exclude} .rodata {exclude} .rodata.* .constdata .constdata.*)\n")
    ld = insert_after(
        ld, "    *(.sdata .sdata.*)\n",
        "    /* stock-runtime: stock IDF noflash constants (whole files) */\n"
        + "".join(f"    {name}(.rodata .rodata.* .sdata2 .sdata2.*"
                  " .srodata .srodata.*)\n" for name in dram_files))

    #  IDF tables (sections.ld.in of ESP-IDF v5.5).
    init_lines = "".join(f"    KEEP(*{archive}:{obj}(.esp_system_init_fn.{prio}))\n"
                         for archive, obj, prio in INIT_FNS)
    ld = insert_after(
        ld, "    __ctors_end = ABSOLUTE(.);\n",
        "\n"
        "    /* stock-runtime: IDF tables (sections.ld.in of ESP-IDF v5.5) */\n"
        "    . = ALIGN(4);\n"
        "    soc_reserved_memory_region_start = ABSOLUTE(.);\n"
        "    KEEP(*(.reserved_memory_address))\n"
        "    soc_reserved_memory_region_end = ABSOLUTE(.);\n"
        "    . = ALIGN(4);\n"
        "    _esp_system_init_fn_array_start = ABSOLUTE(.);\n"
        + init_lines +
        "    _esp_system_init_fn_array_end = ABSOLUTE(.);\n"
        "    . = ALIGN(4);\n"
        "    _thread_local_start = ABSOLUTE(.);\n"
        "    *(.tdata .tdata.* .tbss .tbss.*)\n"
        "    _thread_local_end = ABSOLUTE(.);\n")

    #  RTC sections go to DRAM: the image has no RTC segment.
    ld = insert_after(
        ld, "    *(.sdata .sdata.*)\n",
        "    *(.rtc.data .rtc.data.* .rtc.rodata .rtc.rodata.*)\n"
        "    *(.rtc_timer_data_in_rtc_mem .rtc.force_slow .rtc.force_slow.*)\n"
        "    *(.rtc.force_fast .rtc.force_fast.*)\n")
    ld = insert_after(
        ld,
        "    _bt_controller_data_start = ABSOLUTE(.); "
        "_bt_controller_data_end = ABSOLUTE(.);\n",
        "    _rtc_bss_start = ABSOLUTE(.);\n"
        "    *(.rtc.bss .rtc.bss.*)\n"
        "    _rtc_bss_end = ABSOLUTE(.);\n"
        "    *(.ext_ram.bss .ext_ram.bss.*)\n")
    ld = insert_after(
        ld, "  .noinit (NOLOAD) : ALIGN(4) { *(.noinit*) } > DRAM\n",
        "  .noinit_rtc (NOLOAD) : ALIGN(4) { *(.rtc_noinit .rtc_noinit.*) } > DRAM\n"
        "\n"
        "  /* stock-runtime: symbols ESP-IDF's heap layout and startup read */\n"
        "  _heap_start = ALIGN(ADDR(.noinit_rtc) + SIZEOF(.noinit_rtc), 16);\n"
        "  _data_start = __data_start;\n"
        "  _data_end = __idata_end;\n"
        "  _bss_end = __bss_end;\n"
        "  _iram_start = 0x40374000;\n"
        "  _rtc_text_start = 0x600FE000;\n"
        "  _rtc_text_end = 0x600FE000;\n"
        "  _rtc_fast_start = 0x600FE000;\n"
        "  _rtc_force_fast_end = 0x600FE000;\n"
        "  _rtc_reserved_start = 0x600FFFD8;\n"
        "  _rtc_reserved_end = 0x60100000;\n"
        "  _coredump_dram_start = 0; _coredump_dram_end = 0;\n"
        "  _coredump_iram_start = 0; _coredump_iram_end = 0;\n"
        "  _coredump_rtc_start = 0; _coredump_rtc_end = 0;\n"
        "  _coredump_rtc_fast_start = 0; _coredump_rtc_fast_end = 0;\n")

    #  esp_mmu_map_init reserves IROM pages from the start of the unified MMU
    #  table and DROM pages right after them, then hands out the rest (PSRAM,
    #  spi_flash_mmap). Here DROM does not follow the text directly (it
    #  starts at entry IROM_ENTRIES), so the stock reading would map PSRAM
    #  over the rodata entries. Reserve everything up to the end of DROM as
    #  "instruction" and leave the rodata range empty.
    ld = replace_once(
        ld,
        "  _instruction_reserved_end   = _flash_text_end;\n"
        "  _rodata_reserved_start      = _flash_rodata_start;\n",
        "  _instruction_reserved_end   = 0x42000000 + (_flash_rodata_end - 0x3C000000);\n"
        "  _rodata_reserved_start      = _flash_rodata_end;\n")

    ld = replace_once(
        ld, "  /DISCARD/ : { *(.comment) *(.note.*) }",
        "  /DISCARD/ : { *(.comment) *(.note.*) *(.esp_system_init_fn.*) }")
    if ld.count("/DISCARD/") != 1:
        raise SystemExit("gen_stockrt_ld: expected exactly one /DISCARD/")
    return ld


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source-ld", required=True)
    parser.add_argument("--sections-ld", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args(argv)
    source = Path(args.source_ld).read_text(encoding="utf-8")
    sections = Path(args.sections_ld).read_text(encoding="utf-8")
    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    text = generate(source, sections)
    #  Only rewrite on change, so the stage is not re-linked for nothing.
    if not output.is_file() or output.read_text(encoding="utf-8") != text:
        output.write_text(text, encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
