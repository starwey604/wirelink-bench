#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""wirelink-bench USB (ESP32-S3 FS & FRDM-MCXN947 FS/HS) orchestrator.

Commands:
  build      Build baseline + all USB Bulk and USB CDC-ACM firmwares
  footprint  Measure static Flash/RAM (S10) from built ELFs and check heap usage
  codeloc    Measure handwritten integration SLOC (S12)
  flash      Flash one implementation onto target board
  run        Flash, execute S1–S4 & S6 USB matrix against host clients, and write report
  report     Rebuild summary.md from an existing results/*-usb-* run directory
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import itertools
import json
import os
import re
import selectors
import statistics
import subprocess
import sys
import time
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from wlb_groups import USB_GROUP as IMPL_GROUP, comparison_lines
from wlb_code_metrics import add_codeloc_parser, collect_code_metrics, format_code_metrics_md

ROOT = Path(__file__).resolve().parent.parent
FW_DIR = ROOT / "firmware"
DEFAULT_HOST_BUILD = ROOT / "build" / "host"
WEST_VENV_PY = Path("/home/ww/zephyrproject/.venv/bin/python")
WEST_BIN = Path("/home/ww/zephyrproject/.venv/bin/west")
SDK_DIR = Path("/home/ww/zephyr-sdk-1.0.1")
LINKSERVER_BIN = Path("/opt/linkserver/LinkServer")

BOARD_PROFILES = {
    "esp32s3": {
        "zephyr_board": "esp32s3_devkitc/esp32s3/procpu",
        "default_build": ROOT / "build" / "esp32s3-usb",
        "tool_prefix": SDK_DIR / "gnu" / "xtensa-espressif_esp32s3_zephyr-elf" / "bin" / "xtensa-espressif_esp32s3_zephyr-elf-",
        "ctrl_glob": "usb-1a86_*",
        "ctrl_desc": "CH34x UART0",
        "empty_dtc": "boards/esp32s3_devkitc_esp32s3_procpu.overlay",
        "bulk_dtc": "overlays/esp32s3_usb_bulk.overlay",
        "cdc_dtc": "overlays/esp32s3_usb_cdc.overlay",
        "extra_usb_confs": [FW_DIR / "conf" / "esp32_usb_dwc2_pio.conf"],
        "default_scenario": ROOT / "scenarios" / "esp32_usb.toml",
        "title_prefix": "ESP32-S3 USB Full-Speed",
        "run_prefix": "esp32-usb",
        "link_desc": "ESP32-S3 原生 USB OTG FS ↔ Linux 主机，控制口：`UART0 (115200)`",
    },
    "mcxn947": {
        "zephyr_board": "frdm_mcxn947/mcxn947/cpu0",
        "default_build": ROOT / "build" / "mcxn947-usb-hs",
        "tool_prefix": SDK_DIR / "gnu" / "arm-zephyr-eabi" / "bin" / "arm-zephyr-eabi-",
        "ctrl_glob": "usb-NXP_Semiconductors_MCU-LINK_FRDM-MCXN947_*",
        "ctrl_desc": "MCU-LINK VCOM",
        "empty_dtc": None,
        "bulk_dtc": "overlays/mcxn947_usb_bulk.overlay",
        "cdc_dtc": "overlays/mcxn947_usb_cdc.overlay",
        "extra_usb_confs": [],
        "default_scenario": ROOT / "scenarios" / "mcxn947_usb_hs.toml",
        "title_prefix": "FRDM-MCXN947 USB",
        "run_prefix": "mcxn947-usb",
        "link_desc": "FRDM-MCXN947 原生 USB1 EHCI ↔ Linux 主机，控制口：`MCU-LINK VCOM (115200)`",
    },
}

BENCH_IMPLS = list(IMPL_GROUP)
ALL_IMPLS = ["empty", "empty_usb", *BENCH_IMPLS]
BULK_IMPLS = {"empty_usb", *(im for im in BENCH_IMPLS if "_usb_bulk" in im)}
CDC_IMPLS = {im for im in BENCH_IMPLS if im.endswith("_cdc")}
HOST_CLIENT_BIN = {im: "usb_" + im.replace("_usb_bulk", "_bulk") + "_client" for im in BENCH_IMPLS}

IMPL_META = {
    "empty": ("none", "空固件基线（S10 全局参照）"),
    "empty_usb": ("USBD 空壳", "Zephyr Next USBD 空壳基线（S10 USB 增量参照）"),
    "raw_usb_bulk": ("USB Bulk", "无协议 / 8 B 信封 + Vendor Bulk(ZLP) / Bulk 物理下限"),
    "wirelink_usb_bulk": ("USB Bulk", "schema 节点 / Native 无 COBS+CRC + wl_zephyr_usb_bulk <-> astrial_usb"),
    "wirelink_usb_bulk_session": ("USB Bulk", "原生 USB Bulk / Wirelink 会话租约 500 ms"),
    "libcsp_rdp_cdc": ("USB CDC-ACM", "持久 RDP 连接 / KISS+CRC32 / 窗口 8，关闭延迟 ACK"),
    "nanopb_usb_bulk": ("USB Bulk", "protobuf(nanopb) / 8 B 信封 + Vendor Bulk(ZLP) / 同管道公平对照"),
    "raw_cdc": ("USB CDC-ACM", "无协议 / 4 B 帧头 + 8 B 信封 / CDC 物理下限"),
    "nanopb_cdc": ("USB CDC-ACM", "protobuf(nanopb) / COBS+CRC16 + 8 B 信封 / CDC-ACM"),
    "libcsp_cdc": ("USB CDC-ACM", "libcsp v2.1 / KISS+CRC32(无 IDL) / CDC-ACM"),
    "erpc_cdc": ("USB CDC-ACM", "eRPC 1.14 IDL / FramedTransport+CRC16 / CDC-ACM"),
}


def zephyr_env() -> dict[str, str]:
    env = os.environ.copy()
    env["ZEPHYR_BASE"] = str(ROOT / "zephyr")
    env["ZEPHYR_TOOLCHAIN_VARIANT"] = "zephyr"
    env["ZEPHYR_SDK_INSTALL_DIR"] = str(SDK_DIR)
    extra_paths = [str(WEST_BIN.parent)]
    if LINKSERVER_BIN.parent.exists():
        extra_paths.append(str(LINKSERVER_BIN.parent))
    env["PATH"] = f"{':'.join(extra_paths)}:{env.get('PATH', '')}"
    return env


def git_rev(repo: Path) -> str:
    r = subprocess.run(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True, capture_output=True)
    return r.stdout.strip() if r.returncode == 0 else "unknown"


def git_dirty(repo: Path) -> bool:
    r = subprocess.run(["git", "-C", str(repo), "status", "--porcelain"], text=True, capture_output=True)
    return r.returncode == 0 and bool(r.stdout.strip())


def resolve_wirelink(explicit: str | None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    sibling = ROOT.parent / "wirelink"
    if (sibling / "zephyr" / "module.yml").exists():
        return sibling.resolve()
    return (ROOT / "deps" / "wirelink").resolve()


def resolve_wlc(explicit: str | None, wirelink_dir: Path) -> Path:
    if explicit:
        return Path(explicit).resolve()
    for cand in [
        ROOT / "deps" / "wlc" / "target" / "release" / "wlc",
        wirelink_dir / "wlc" / "target" / "release" / "wlc",
    ]:
        if cand.exists():
            return cand.resolve()
    raise SystemExit("wlc executable not found; pass --wlc PATH")


def resolve_erpcgen(host_build: Path) -> Path:
    cand = host_build / "impls" / "erpc" / "wlb_erpcgen"
    if cand.exists():
        return cand.resolve()
    raise SystemExit("wlb_erpcgen not found; run `python3 tools/wlb.py build` first")


def resolve_nanopb_python() -> str:
    for cand in ["/usr/bin/python3", sys.executable, str(WEST_VENV_PY)]:
        if not cand:
            continue
        r = subprocess.run([cand, "-c", "import google.protobuf"], capture_output=True)
        if r.returncode == 0:
            return cand
    raise SystemExit("no python interpreter with google.protobuf found for nanopb_generator.py")


def resolve_build_root(args: argparse.Namespace) -> Path:
    return args.build if args.build is not None else BOARD_PROFILES[args.board]["default_build"]


def elf_path(build_root: Path, impl: str) -> Path:
    return build_root / f"{impl}_server" / "zephyr" / "zephyr.elf"


def detect_control_port(board: str, explicit: str | None) -> str:
    if explicit:
        return explicit
    prof = BOARD_PROFILES[board]
    by_id = Path("/dev/serial/by-id")
    if by_id.exists():
        cands = sorted(by_id.glob(prof["ctrl_glob"]))
        if len(cands) == 1:
            return os.path.realpath(cands[0])
        if cands:
            raise SystemExit(
                f"multiple {prof['ctrl_desc']} ports found ({', '.join(c.name for c in cands)}); pass --control-port"
            )
    raise SystemExit(f"{prof['ctrl_desc']} control port not found; pass --control-port")


def read_usb_speed(dev_dir: Path) -> int:
    sp = dev_dir / "speed"
    if not sp.exists():
        return 0
    return int(float(sp.read_text().strip()))


def wait_usb_bulk(vid: str = "2fe3", pid: str = "574c", timeout_s: float = 8.0, expect_speed: int | None = None) -> tuple[str, int]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        for p in Path("/sys/bus/usb/devices").iterdir():
            v, d = p / "idVendor", p / "idProduct"
            if v.exists() and d.exists():
                if v.read_text().strip().lower() == vid and d.read_text().strip().lower() == pid:
                    spd = read_usb_speed(p)
                    if expect_speed is not None and spd != expect_speed:
                        raise RuntimeError(f"USB Bulk {vid}:{pid} enumerated at {spd} Mbps, expected {expect_speed} Mbps")
                    return str(p), spd
        time.sleep(0.1)
    raise RuntimeError(f"USB Bulk device {vid}:{pid} did not enumerate within {timeout_s:.1f}s")


def wait_usb_cdc(vid: str = "2fe3", pid: str = "574d", timeout_s: float = 8.0, expect_speed: int | None = None) -> tuple[str, int]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        for p in Path("/sys/bus/usb/devices").iterdir():
            v, d = p / "idVendor", p / "idProduct"
            if v.exists() and d.exists():
                if v.read_text().strip().lower() == vid and d.read_text().strip().lower() == pid:
                    spd = read_usb_speed(p)
                    for tty in p.glob(f"{p.name}:*/tty/ttyACM*"):
                        dev_path = Path("/dev") / tty.name
                        if dev_path.exists() and os.access(dev_path, os.R_OK | os.W_OK):
                            if expect_speed is not None and spd != expect_speed:
                                raise RuntimeError(f"USB CDC {vid}:{pid} enumerated at {spd} Mbps, expected {expect_speed} Mbps")
                            return str(dev_path), spd
        time.sleep(0.1)
    raise RuntimeError(f"USB CDC device {vid}:{pid} (/dev/ttyACM*) did not appear within {timeout_s:.1f}s")


def pick_host_cpu() -> int | None:
    try:
        cpus = sorted(os.sched_getaffinity(0))
    except AttributeError:
        return None
    non_zero = [c for c in cpus if c != 0]
    return non_zero[-1] if non_zero else (cpus[-1] if cpus else None)


# ---------------------------------------------------------------- build -----
def cmd_build(args: argparse.Namespace) -> int:
    prof = BOARD_PROFILES[args.board]
    build_root = resolve_build_root(args)
    wirelink_dir = resolve_wirelink(args.wirelink)
    wlc_bin = resolve_wlc(args.wlc, wirelink_dir)
    impls = args.impls.split(",") if args.impls else ALL_IMPLS
    env = zephyr_env()
    extra = args.extra_conf.resolve() if args.extra_conf else None
    if extra and not extra.is_file():
        raise SystemExit(f"missing common Kconfig fragment: {extra}")

    for impl in impls:
        if impl not in IMPL_META:
            raise SystemExit(f"invalid impl: {impl}")
        bdir = build_root / f"{impl}_server"
        confs = [f"conf/{impl}.conf"]
        if impl != "empty":
            for c in prof["extra_usb_confs"]:
                confs.append(str(c))
        if extra:
            confs.append(str(extra))

        if impl == "empty":
            dtc_files = [prof["empty_dtc"]] if prof["empty_dtc"] else []
        elif impl in BULK_IMPLS:
            dtc_files = [prof["bulk_dtc"]]
            if impl in ("wirelink_usb_bulk", "wirelink_usb_bulk_session"):
                dtc_files.append("overlays/wirelink_usb_bulk.overlay")
        else:
            dtc_files = [prof["cdc_dtc"]]

        cmd = [str(WEST_BIN), "build", "-b", prof["zephyr_board"], "-d", str(bdir), "-s", str(FW_DIR)]
        if args.pristine:
            cmd += ["-p", "always"]
        cmd += [
            "--",
            f"-DWLB_WIRELINK_DIR={wirelink_dir}",
            f"-DWIRELINK_WLC_EXECUTABLE={wlc_bin}",
            f"-DOVERLAY_CONFIG={';'.join(confs)}",
            "-DCONFIG_WLB_FW_ROLE_SERVER=y",
        ]
        if dtc_files:
            cmd.append(f"-DDTC_OVERLAY_FILE={';'.join(dtc_files)}")
        if impl == "erpc_cdc":
            cmd.append(f"-DWLB_ERPCGEN_EXECUTABLE={resolve_erpcgen(args.host_build)}")
        elif impl in {"nanopb_usb_bulk", "nanopb_cdc"}:
            cmd.append(f"-DWLB_NANOPB_PYTHON={resolve_nanopb_python()}")
        print(f"=== building {args.board}/{impl}_server ===")
        subprocess.run(cmd, env=env, cwd=ROOT, check=True)
    return 0


# ------------------------------------------------------------ footprint -----
def measure_elf(elf: Path, tool_prefix: Path) -> dict:
    size_bin = Path(f"{tool_prefix}size")
    nm_bin = Path(f"{tool_prefix}nm")
    out = subprocess.check_output([str(size_bin), "-A", str(elf)], text=True)
    sections: dict[str, int] = {}
    section_rows: list[tuple[str, int, int]] = []
    for line in out.splitlines():
        m = re.match(r"^(\S+)\s+(\d+)\s+(\d+)", line.strip())
        if m:
            name, sz, addr = m.group(1), int(m.group(2)), int(m.group(3))
            sections[name] = sz
            section_rows.append((name, sz, addr))
            continue
        m2 = re.match(r"^(\.\S+|total)\s+(\d+)", line.strip())
        if m2:
            sections[m2.group(1)] = int(m2.group(2))

    if ".dram0.data" in sections or ".flash.rodata" in sections:
        rom_keys = [
            ".text", ".flash.rodata", ".flash.rodata_end", "initlevel", "device_area",
            "device_api_area", ".iram0.vectors", ".iram0.text", ".loader.text",
            ".dram0.data", ".loader.data", "sw_isr_table",
        ]
        ram_keys = [
            ".dram0.data", ".loader.data", "sw_isr_table", "device_states",
            "k_heap_area", ".dram0.bss", ".dram0.noinit",
        ]
        rom_bytes = sum(sections.get(k, 0) for k in rom_keys)
        ram_bytes = sum(sections.get(k, 0) for k in ram_keys)
        iram_bytes = sections.get(".iram0.text", 0) + sections.get(".iram0.vectors", 0) + sections.get(".loader.text", 0)
        flash_text = sections.get(".text", 0)
        flash_rodata = sections.get(".flash.rodata", 0)
        dram_data = sections.get(".dram0.data", 0)
        dram_bss = sections.get(".dram0.bss", 0)
        noinit_bytes = sections.get(".dram0.noinit", 0)
    else:
        flash_sections = sum(
            sz for name, sz, addr in section_rows
            if 0x10000000 <= addr < 0x20000000 and name != "tbss"
        )
        ram_init = sections.get("datas", 0) + sections.get(".ramfunc", 0)
        rom_bytes = flash_sections + ram_init
        ram_bytes = sum(
            sz for _name, sz, addr in section_rows
            if 0x20000000 <= addr < 0x40000000 and sz > 0
        )
        iram_bytes = sections.get(".ramfunc", 0)
        flash_text = sections.get("text", 0)
        flash_rodata = sections.get("rodata", 0)
        dram_data = sections.get("datas", 0)
        dram_bss = sections.get("bss", 0)
        noinit_bytes = sections.get("noinit", 0)

    build_dir = elf.parent.parent
    archives: list[Path] = []
    app_lib = build_dir / "app" / "libapp.a"
    if app_lib.exists():
        archives.append(app_lib)
    archives.extend(sorted(build_dir.glob("libwlb_*.a")))
    mods_dir = build_dir / "modules"
    if mods_dir.exists():
        for mod_name in ("wirelink", "nanopb", "libcsp", "erpc"):
            mdir = mods_dir / mod_name
            if mdir.exists():
                archives.extend(sorted(mdir.rglob("*.a")))
    heap_re = re.compile(r"\b(malloc|calloc|realloc|free|k_malloc|k_calloc|k_free|k_heap_alloc|k_aligned_alloc)\b")
    heap_syms = set()
    if archives:
        nm_out = subprocess.check_output([str(nm_bin), "-u", *[str(a) for a in archives]], text=True)
        for line in nm_out.splitlines():
            parts = line.split()
            if parts and heap_re.fullmatch(parts[-1]):
                heap_syms.add(parts[-1])
        if heap_syms:
            elf_syms = set()
            elf_nm = subprocess.check_output([str(nm_bin), str(elf)], text=True)
            for line in elf_nm.splitlines():
                parts = line.split()
                if parts and heap_re.fullmatch(parts[-1]):
                    elf_syms.add(parts[-1])
            heap_syms &= elf_syms
    return {
        "elf": str(elf),
        "sha256": hashlib.sha256(elf.read_bytes()).hexdigest()[:12],
        "rom_bytes": rom_bytes,
        "ram_bytes": ram_bytes,
        "flash_text": flash_text,
        "flash_rodata": flash_rodata,
        "iram_text": iram_bytes,
        "dram_data": dram_data,
        "dram_bss": dram_bss,
        "noinit": noinit_bytes,
        "heap_symbols": sorted(heap_syms),
    }


def collect_footprint(board: str, build_root: Path, impls: list[str] | None = None) -> dict:
    prof = BOARD_PROFILES[board]
    selected = impls or ALL_IMPLS
    entries: dict[str, dict] = {}
    for impl in selected:
        elf = elf_path(build_root, impl)
        if elf.exists():
            info = measure_elf(elf, prof["tool_prefix"])
            config = elf.parent / ".config"
            if config.exists():
                text = config.read_text()
                size = re.search(r"^CONFIG_SOC_ESP32S3_INSTRUCTION_CACHE_SIZE=(0x[0-9a-fA-F]+|[0-9]+)$",
                                 text, re.MULTILINE)
                if size:
                    info["icache_bytes"] = int(size[1], 0)
                if "CONFIG_UDC_DWC2_DMA=" in text:
                    info["dwc2_dma"] = bool(re.search(r"^CONFIG_UDC_DWC2_DMA=y$", text, re.MULTILINE))
                if "CONFIG_UDC_NXP_EHCI=" in text:
                    info["usb_hs"] = bool(re.search(r"^CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED=y$", text, re.MULTILINE))
            entries[f"{impl}_server"] = info
    base = entries.get("empty_server")
    usb_base = entries.get("empty_usb_server")
    for info in entries.values():
        if base is not None:
            info["rom_delta"] = info["rom_bytes"] - base["rom_bytes"]
            info["ram_delta"] = info["ram_bytes"] - base["ram_bytes"]
        if usb_base is not None:
            info["rom_delta_usb"] = info["rom_bytes"] - usb_base["rom_bytes"]
            info["ram_delta_usb"] = info["ram_bytes"] - usb_base["ram_bytes"]
    return entries


def format_footprint_md(entries: dict[str, dict]) -> str:
    has_dram0 = any("esp32" in e.get("elf", "") for e in entries.values())
    bss_hdr = "`.dram0.bss`" if has_dram0 else "`.bss`"
    lines = [
        f"| 目标 | 分组 | Flash/ROM (B) | Δ vs `empty` | Δ vs `empty_usb` | 静态 RAM (B) | Δ vs `empty` | Δ vs `empty_usb` | {bss_hdr} | 堆符号 |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---|",
    ]
    for name, e in entries.items():
        dr0 = f"{e['rom_delta']:+d}" if "rom_delta" in e else "—"
        dru = f"{e['rom_delta_usb']:+d}" if "rom_delta_usb" in e else "—"
        dm0 = f"{e['ram_delta']:+d}" if "ram_delta" in e else "—"
        dmu = f"{e['ram_delta_usb']:+d}" if "ram_delta_usb" in e else "—"
        heap = ",".join(e["heap_symbols"]) if e["heap_symbols"] else "0（零堆）"
        lines.append(
            f"| `{name}` | {IMPL_GROUP.get(name.removesuffix('_server'), '基线')} | {e['rom_bytes']:,} | {dr0} | {dru} | {e['ram_bytes']:,} | {dm0} | {dmu} | "
            f"{e['dram_bss']:,} | {heap} |"
        )
    dma_flags = {e.get("dwc2_dma") for e in entries.values() if "dwc2_dma" in e}
    if len(dma_flags) == 1:
        lines.append(f"\nESP32-S3 DWC2 Buffer DMA (`CONFIG_UDC_DWC2_DMA`)：{'开启 (y)' if next(iter(dma_flags)) else '关闭 (n)'}。")
    hs_flags = {e.get("usb_hs") for e in entries.values() if "usb_hs" in e}
    if len(hs_flags) == 1:
        lines.append(f"\nFRDM-MCXN947 USB EHCI High-Speed (`CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED`)：{'开启 (480 Mbps HS)' if next(iter(hs_flags)) else '关闭 (12 Mbps FS)'}。")
    return "\n".join(lines)


def cmd_footprint(args: argparse.Namespace) -> int:
    build_root = resolve_build_root(args)
    entries = collect_footprint(args.board, build_root)
    if not entries:
        raise SystemExit(f"no built ELFs under {build_root}; run build first")
    print(format_footprint_md(entries))
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(entries, indent=2) + "\n")
    return 0


# ---------------------------------------------------------------- flash -----
def ensure_serial_python() -> None:
    try:
        import serial  # noqa: F401
        return
    except ImportError:
        if WEST_VENV_PY.exists() and Path(sys.executable).absolute() != WEST_VENV_PY.absolute():
            os.execv(str(WEST_VENV_PY), [str(WEST_VENV_PY), __file__, *sys.argv[1:]])
        raise SystemExit("pyserial required; use /home/ww/zephyrproject/.venv/bin/python")


def flash_one(board: str, build_root: Path, impl: str, port: str, *, rebuild: bool = True) -> None:
    bdir = build_root / f"{impl}_server"
    if not bdir.exists():
        raise SystemExit(f"missing build directory {bdir}; run build first")
    print(f"=== flashing {board}/{impl}_server -> {port} ===")
    cmd = [str(WEST_BIN), "flash"]
    if not rebuild:
        cmd.append("--no-rebuild")
    cmd += ["-d", str(bdir)]
    if board == "esp32s3":
        cmd += ["--esp-device", port]
    elif board == "mcxn947":
        cmd += ["-r", "linkserver"]
    subprocess.run(cmd, env=zephyr_env(), cwd=ROOT, check=True)


def cmd_flash(args: argparse.Namespace) -> int:
    flash_one(args.board, resolve_build_root(args), args.impl, detect_control_port(args.board, args.control_port))
    return 0


# ------------------------------------------------------------------ run -----
def read_until_prefix(ser, prefix: str, timeout_s: float) -> str:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        line = raw.decode("utf-8", errors="replace").strip()
        if line.startswith(prefix):
            return line
        if line.startswith("WLB_ERR ") or line.startswith("WLB_FATAL "):
            raise RuntimeError(f"board error: {line}")
    raise RuntimeError(f"timeout waiting for {prefix!r}")


def read_json_and_idle(ser, timeout_s: float) -> dict:
    deadline = time.monotonic() + timeout_s
    report = None
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        line = raw.decode("utf-8", errors="replace").strip()
        if line.startswith("{"):
            report = json.loads(line)
        elif line == "WLB_IDLE":
            if report is None:
                raise RuntimeError("received WLB_IDLE without JSON report")
            return report
        elif line.startswith("WLB_ERR ") or line.startswith("WLB_FATAL "):
            raise RuntimeError(f"board error: {line}")
    raise RuntimeError("timeout waiting for JSON + WLB_IDLE")


def reset_board_and_usb(
    board: str,
    port: str,
    expect_impl: str,
    timeout_s: float = 8.0,
    expect_speed: int | None = None,
):
    import serial
    deadline = time.monotonic() + timeout_s
    ser = serial.Serial(port, 115200, timeout=0.2)
    if board == "esp32s3":
        try:
            ser.reset_input_buffer()
            ser.dtr = False
            ser.rts = True
            time.sleep(0.1)
            ser.rts = False
        except (serial.SerialException, OSError):
            ser.close()
            ser = None
    elif board == "mcxn947":
        ser.reset_input_buffer()
        subprocess.run([str(LINKSERVER_BIN), "reset", "MCXN947:FRDM-MCXN947"], check=True, stdout=subprocess.DEVNULL)

    while time.monotonic() < deadline:
        if ser is None:
            try:
                ser = serial.Serial(port, 115200, timeout=0.2)
            except (serial.SerialException, OSError):
                time.sleep(0.15)
                continue
        raw = ser.readline()
        if raw:
            line = raw.decode("utf-8", errors="replace").strip()
            if line.startswith("WLB_READY "):
                if "role=server" not in line or f"impl={expect_impl}" not in line.split():
                    ser.close()
                    raise RuntimeError(f"{port} mismatch: got {line!r}, expected {expect_impl}_server")
                ser.write(b"\nPING\n")
                read_until_prefix(ser, "WLB_PONG", 3.0)
                if expect_impl in BULK_IMPLS:
                    _, usb_speed = wait_usb_bulk(timeout_s=timeout_s, expect_speed=expect_speed)
                    cdc_dev = None
                else:
                    cdc_dev, usb_speed = wait_usb_cdc(timeout_s=timeout_s, expect_speed=expect_speed)
                time.sleep(0.2)
                return ser, cdc_dev, usb_speed
    if ser is not None:
        ser.close()
    raise RuntimeError(f"{port} timed out waiting for WLB_READY ({expect_impl}_server)")


def expand_cases(cfg: dict, only: set[str] | None, quick: bool) -> list[dict]:
    bauds = cfg.get("bauds", [12000000])
    cases = []
    for baud in bauds:
        for sid, sc in cfg.items():
            if not isinstance(sc, dict):
                continue
            if only and sid not in only and sid.split("_", 1)[0] not in only:
                continue
            sizes = sc.get("size", [16])
            windows = sc.get("window", [1])
            rates = sc.get("rate", [0])
            for sz, win, rate in itertools.product(sizes, windows, rates):
                count = int(sc["count"])
                warmup = int(sc["warmup"])
                if quick:
                    count = max(20, count // 5)
                    warmup = max(5, warmup // 5)
                cases.append({
                    "scenario_id": sid,
                    "title": sc["title"],
                    "baud": int(baud),
                    "kind": sc["kind"],
                    "size": int(sz),
                    "window": int(win),
                    "count": count,
                    "warmup": warmup,
                    "rate_hz": int(rate),
                })
    return cases


def last_json(text: str) -> dict:
    for line in reversed(text.splitlines()):
        line = line.strip()
        if line.startswith("{"):
            return json.loads(line)
    raise RuntimeError(f"no JSON report in output:\n{text[-2000:]}")


def host_preexec(cpu: int | None):
    if cpu is None:
        return None
    def _pin() -> None:
        os.sched_setaffinity(0, {cpu})
    return _pin


def wait_proc_ready(proc: subprocess.Popen, timeout: float) -> None:
    sel = selectors.DefaultSelector()
    sel.register(proc.stdout, selectors.EVENT_READ)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not sel.select(timeout=0.1):
            if proc.poll() is not None:
                break
            continue
        line = proc.stdout.readline()
        if line.strip() == "READY":
            return
        if not line:
            break
    proc.kill()
    _, err = proc.communicate()
    raise RuntimeError(f"{proc.args[0]} did not become READY: {err}")


def run_usb_pair(
    srv_ser,
    impl: str,
    cdc_dev: str | None,
    host_bin: Path,
    case: dict,
    timeout_ms: int,
    host_cpu: int | None,
) -> tuple[dict, dict]:
    mcu_cmd = (
        f"RUN {case['baud']} {case['kind']} {case['size']} {case['window']} "
        f"{case['count']} {case['warmup']} {case['rate_hz']} {timeout_ms}\n"
    ).encode()
    per_op_budget = 0.35 if impl in ("libcsp_cdc", "libcsp_rdp_cdc") else 0.05
    case_timeout_s = max(30.0, (case["count"] + case["warmup"]) * per_op_budget + 20.0)
    cli_args = [
        str(host_bin),
        "--scenario", case["kind"],
        "--size", str(case["size"]),
        "--window", str(case["window"]),
        "--count", str(case["count"]),
        "--warmup", str(case["warmup"]),
        "--rate", str(case["rate_hz"]),
        "--timeout-ms", str(timeout_ms),
    ]
    if impl in BULK_IMPLS:
        cli_args += ["--usb-vid", "0x2fe3", "--usb-pid", "0x574c"]
    else:
        assert cdc_dev is not None
        cli_args += ["--device", cdc_dev]

    if case["kind"] == "telemetry":
        cli_args.append("--inter-arrival")
        proc = subprocess.Popen(
            cli_args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            preexec_fn=host_preexec(host_cpu),
        )
        try:
            wait_proc_ready(proc, 5.0)
            srv_ser.reset_input_buffer()
            srv_ser.write(mcu_cmd)
            server_rep = read_json_and_idle(srv_ser, case_timeout_s)
            out, err = proc.communicate(timeout=case_timeout_s)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()
        if proc.returncode != 0:
            raise RuntimeError(f"{host_bin.name} failed ({proc.returncode}): {err}\n{out}")
        return server_rep, last_json(out)

    srv_ser.reset_input_buffer()
    srv_ser.write(mcu_cmd)
    read_until_prefix(srv_ser, "READY", 5.0)
    res = subprocess.run(
        cli_args,
        capture_output=True,
        text=True,
        timeout=case_timeout_s,
        preexec_fn=host_preexec(host_cpu),
    )
    srv_ser.write(b"STOP\n")
    server_rep = read_json_and_idle(srv_ser, 5.0)
    if res.returncode != 0 and not res.stdout.strip().startswith("{"):
        raise RuntimeError(f"{host_bin.name} failed ({res.returncode}): {res.stderr}")
    return server_rep, last_json(res.stdout)


# --------------------------------------------------------------- report -----
def med(xs: list[float]) -> float:
    return statistics.median(xs) if xs else 0.0


def case_passed(case: dict, server: dict, client: dict) -> bool:
    if not (server.get("ok") and client.get("ok")) or any(
        role.get(key, 0) for role in (server, client)
        for key in ("io_errors", "corrupt", "failed", "timeouts")
    ):
        return False
    kind = case["kind"]
    total = case["count"] + case["warmup"]
    if kind == "telemetry":
        return server["sent"] == client["received"] == total and not (client["lost"] or client["dup"])
    if kind == "mixed" and client.get("samples_received") != server.get("samples_sent"):
        return False
    return client["lat_us"]["n"] == case["count"]


def write_summary(run_dir: Path, manifest: dict, records: list[dict], footprint: dict,
                  code_metrics: dict | None = None) -> None:
    by_key: dict[tuple, list[tuple[dict, dict]]] = {}
    for rec in records:
        c = rec["case"]
        key = (c["scenario_id"], c["size"], c["window"], c["rate_hz"], rec["impl"])
        by_key.setdefault(key, []).append((rec["server"], rec["client"]))

    board_key = manifest.get("board_profile", "esp32s3")
    prof = BOARD_PROFILES.get(board_key, BOARD_PROFILES["esp32s3"])
    speeds = sorted({v for v in manifest.get("usb_speed_mbps", {}).values() if v})
    speed_tag = f" ({'/'.join(str(s) for s in speeds)} Mbps)" if speeds else ""
    lines = [
        f"# wirelink-bench {prof['title_prefix']}{speed_tag} 结果（`{run_dir.name}`）\n",
        f"- 时间：{manifest['timestamp']}",
        f"- 板卡：`{manifest['board']}`，测试链路：{prof['link_desc']}{speed_tag}",
        f"- Zephyr：`{manifest['zephyr_rev'][:12]}`（dirty={manifest['zephyr_dirty']}），Wirelink：`{manifest['wirelink_rev'][:12]}`（dirty={manifest['wirelink_dirty']}）",
        f"- 重复次数：{manifest['repeat']}（下表为各次中位数），场景文件：[{manifest['scenario_file']}]({manifest['scenario_file']})\n",
    ]
    passed = sum(case_passed(r["case"], r["server"], r["client"]) for r in records)
    lines.append(f"- 完成 {len(records)} 组，全部通过：{passed}/{len(records)}。\n")
    if footprint:
        lines += ["## S10 静态内存与堆使用\n", format_footprint_md(footprint), ""]
    if code_metrics is not None:
        lines += ["## S12 接入代码量（SLOC）\n", format_code_metrics_md(code_metrics), ""]

    impls = manifest["impls"]
    lines += [
        "## 实现口径说明\n",
        "| 实现 | 分组 | 传输层 | 说明 |",
        "|---|---|---|---|",
        *[f"| `{im}` | {IMPL_GROUP[im]} | {IMPL_META[im][0]} | {IMPL_META[im][1]} |" for im in impls],
        "",
    ]

    lines += comparison_lines(IMPL_GROUP, impls,
                              (r for r in records if case_passed(r["case"], r["server"], r["client"])))
    sids = []
    for rec in records:
        if rec["case"]["scenario_id"] not in sids:
            sids.append(rec["case"]["scenario_id"])

    for sid in sids:
        sub = [r for r in records if r["case"]["scenario_id"] == sid]
        if not sub:
            continue
        title = sub[0]["case"]["title"]
        kind = sub[0]["case"]["kind"]
        lines.append(f"## {title}\n")
        combos = sorted({(r["case"]["size"], r["case"]["window"], r["case"]["rate_hz"]) for r in sub})
        if kind == "mixed":
            lines += [
                "| 实现 | 分组 | 背景目标 / 实发 (Hz) | Add RTT p50 / p99 / max (µs) | 相对空载 (×) | 未发时隙 / 在途丢失 | RPC 失败 / 超时 |",
                "|---|---|---:|---:|---:|---:|---:|",
            ]
            for im in impls:
                group = [r for r in sub if r["impl"] == im]
                controls = {r["rep"]: r["client"]["lat_us"] for r in group if not r["case"]["rate_hz"]}
                for rate in sorted({r["case"]["rate_hz"] for r in group}):
                    rows = [r for r in group if r["case"]["rate_hz"] == rate]
                    quantiles = ("p50", "p99", "max")
                    lat = " / ".join(f'{med([r["client"]["lat_us"][q] for r in rows]):.1f}' for q in quantiles)
                    ratios = []
                    for q in quantiles:
                        paired = [
                            r["client"]["lat_us"][q] / controls[r["rep"]][q]
                            for r in rows
                            if controls.get(r["rep"], {}).get(q, 0)
                        ]
                        ratios.append(f"{med(paired):.2f}" if len(paired) == len(rows) else "—")
                    actual = med([r["server"]["sample_rate"] for r in rows])
                    sent = sum(r["server"]["samples_sent"] for r in rows)
                    lost = sent - sum(r["client"]["samples_received"] for r in rows)
                    missed = sum(r["server"]["missed_slots"] for r in rows)
                    failures = sum(r["client"]["failed"] for r in rows)
                    timeouts = sum(r["client"]["timeouts"] for r in rows)
                    loss = f"{lost}/{sent} ({lost / sent:.2%})" if sent else "—"
                    lines.append(
                        f"| `{im}` | {IMPL_GROUP[im]} | {rate} / {actual:.1f} | {lat} | {' / '.join(ratios)} | "
                        f"{missed} / {loss} | {failures} / {timeouts} |"
                    )
            lines.append("")
            continue
        if kind in ("rpc", "echo"):
            hdr_tput = "吞吐 (ops/s)" if kind == "rpc" else "往返吞吐 (ops/s, 双向 KB/s)"
            lines += [
                f"| 条件 | 实现 | 分组 | {hdr_tput} | RTT p50/p99/max (µs) | Host CPU (µs/op) | MCU CPU (µs/op) | 错误/阻塞 |",
                "|---|---|---|---:|---:|---:|---:|---|",
            ]
            for sz, win, rate in combos:
                cond = f"size={sz} B, win={win}"
                for im in impls:
                    pairs = by_key.get((sid, sz, win, rate, im), [])
                    if not pairs:
                        continue
                    srvs = [p[0] for p in pairs]
                    clis = [p[1] for p in pairs]
                    ops = med([c["ops_per_s"] for c in clis])
                    p50 = med([c["lat_us"]["p50"] for c in clis])
                    p99 = med([c["lat_us"]["p99"] for c in clis])
                    mx = med([c["lat_us"]["max"] for c in clis])
                    hcpu = med([c["cpu_us_per_op"] for c in clis])
                    mcpu = med([s["cpu_us_per_op"] for s in srvs])
                    ok = all(case_passed(sub[0]["case"], s, c) for s, c in pairs)
                    errs = sum(c.get("failed", 0) + c.get("timeouts", 0) + c.get("io_errors", 0) + s.get("io_errors", 0) for s, c in pairs)
                    wb = int(med([c.get("would_block", 0) for c in clis]))
                    tput_s = f"{ops:,.1f}" if kind == "rpc" else f"{ops:,.1f} ({2.0 * ops * sz / 1024.0:,.1f} KB/s)"
                    flag = "" if ok else " **FAIL**"
                    lines.append(
                        f"| {cond} | `{im}` | {IMPL_GROUP[im]} | {tput_s} | {p50:.1f} / {p99:.1f} / {mx:.1f} | "
                        f"{hcpu:.1f} | {mcpu:.1f} | err={errs}, wb={wb}{flag} |"
                    )
        else:
            lines += [
                "| 条件 | 实现 | 分组 | 接收速率 (msg/s, KB/s) | 丢包率 | 间隔 p50/p99/max (µs) | MCU Pub CPU (µs/op) | Host Sub CPU (µs/op) | 状态 |",
                "|---|---|---|---:|---:|---:|---:|---:|---|",
            ]
            for sz, win, rate in combos:
                cond = f"size={sz} B, {'满速' if rate == 0 else f'{rate} Hz'}"
                for im in impls:
                    pairs = by_key.get((sid, sz, win, rate, im), [])
                    if not pairs:
                        continue
                    srvs = [p[0] for p in pairs]
                    clis = [p[1] for p in pairs]
                    rrate = med([c["recv_rate"] for c in clis])
                    kbps = rrate * sz / 1024.0
                    loss = med([100.0 * c["lost"] / c["expected"] for c in clis])
                    p50 = med([c["lat_us"]["p50"] for c in clis])
                    p99 = med([c["lat_us"]["p99"] for c in clis])
                    mx = med([c["lat_us"]["max"] for c in clis])
                    pcpu = med([s["cpu_us_per_op"] for s in srvs])
                    scpu = med([c["cpu_us_per_op"] for c in clis])
                    ok = all(case_passed(sub[0]["case"], s, c) for s, c in pairs)
                    corrupt = sum(c.get("corrupt", 0) for c in clis)
                    io_err = sum(c.get("io_errors", 0) + s.get("io_errors", 0) for s, c in pairs)
                    lines.append(
                        f"| {cond} | `{im}` | {IMPL_GROUP[im]} | {rrate:,.1f} ({kbps:,.1f} KB/s) | {loss:.2f}% | "
                        f"{p50:.1f} / {p99:.1f} / {mx:.1f} | {pcpu:.1f} | {scpu:.1f} | "
                        f"{'OK' if ok else '**FAIL**'} (corrupt={corrupt}, io_err={io_err}) |"
                    )
        lines.append("")

    (run_dir / "summary.md").write_text("\n".join(lines) + "\n")


def cmd_run(args: argparse.Namespace) -> int:
    ensure_serial_python()
    prof = BOARD_PROFILES[args.board]
    build_root = resolve_build_root(args)
    wirelink_dir = resolve_wirelink(args.wirelink)
    ctrl_port = detect_control_port(args.board, args.control_port)
    impls = args.impls.split(",") if args.impls else BENCH_IMPLS
    for im in impls:
        if im not in HOST_CLIENT_BIN:
            raise SystemExit(f"impl {im} is not runnable (only active bench stacks supported)")
        if not (args.host_build / "bin" / HOST_CLIENT_BIN[im]).exists():
            raise SystemExit(f"missing host binary {args.host_build / 'bin' / HOST_CLIENT_BIN[im]}")
    only = set(args.scenarios.split(",")) if args.scenarios else None
    sc_path = args.scenario.resolve() if args.scenario else prof["default_scenario"]
    cases = expand_cases(tomllib.loads(sc_path.read_text()), only, args.quick)
    if not cases:
        raise SystemExit("no cases selected")

    host_cpu = args.host_cpu if args.host_cpu is not None else pick_host_cpu()
    if args.board == "mcxn947" and args.expect_speed:
        speed_suffix = "-hs" if args.expect_speed == 480 else ("-fs" if args.expect_speed == 12 else "")
    else:
        speed_suffix = ""
    run_id = dt.datetime.now().strftime(f"{prof['run_prefix']}{speed_suffix}-%Y%m%d-%H%M%S")
    run_dir = ROOT / "results" / run_id
    run_dir.mkdir(parents=True, exist_ok=False)
    footprint = collect_footprint(args.board, build_root)
    (run_dir / "footprint.json").write_text(json.dumps(footprint, indent=2) + "\n")
    code_metrics = collect_code_metrics("usb", BENCH_IMPLS, board=args.board)
    (run_dir / "code_metrics.json").write_text(json.dumps(code_metrics, indent=2, ensure_ascii=False) + "\n")

    usb_speeds: dict[str, int] = {}
    manifest = {
        "timestamp": dt.datetime.now().isoformat(),
        "board_profile": args.board,
        "board": prof["zephyr_board"],
        "impls": impls,
        "repeat": args.repeat,
        "host_cpu": host_cpu,
        "expect_speed_mbps": args.expect_speed,
        "usb_speed_mbps": usb_speeds,
        "scenario_file": str(sc_path.relative_to(ROOT)),
        "zephyr_rev": git_rev(ROOT / "zephyr"),
        "zephyr_dirty": git_dirty(ROOT / "zephyr"),
        "wirelink_rev": git_rev(wirelink_dir),
        "wirelink_dirty": git_dirty(wirelink_dir),
        "nanopb_rev": git_rev(ROOT / "modules" / "lib" / "nanopb"),
        "libcsp_rev": git_rev(ROOT / "deps" / "libcsp"),
        "erpc_rev": git_rev(ROOT / "deps" / "erpc"),
        "bench_rev": git_rev(ROOT),
        "bench_dirty": git_dirty(ROOT),
    }
    (run_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    records: list[dict] = []
    raw_file = (run_dir / "raw.jsonl").open("w")
    total = len(impls) * len(cases) * args.repeat
    idx = 0
    all_ok = True
    try:
        for im in impls:
            if not args.no_flash:
                flash_one(args.board, build_root, im, ctrl_port, rebuild=False)
            srv, cdc_dev, usb_speed = reset_board_and_usb(
                args.board, ctrl_port, im, expect_speed=args.expect_speed
            )
            usb_speeds[im] = usb_speed
            (run_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
            host_bin = args.host_build / "bin" / HOST_CLIENT_BIN[im]
            try:
                for rep in range(args.repeat):
                    for case in cases:
                        idx += 1
                        srep, crep = run_usb_pair(
                            srv, im, cdc_dev, host_bin, case, args.timeout_ms, host_cpu
                        )
                        ok = case_passed(case, srep, crep)
                        if not ok:
                            all_ok = False
                        rec = {"impl": im, "rep": rep, "case": case, "server": srep, "client": crep}
                        records.append(rec)
                        raw_file.write(json.dumps(rec) + "\n")
                        raw_file.flush()
                        tag = "ok" if ok else "FAIL"
                        print(f"[{idx:3d}/{total}] {im:<18} {case['scenario_id']:<18} rep={rep} {tag}")
            finally:
                srv.close()
    finally:
        raw_file.close()

    write_summary(run_dir, manifest, records, footprint, code_metrics)
    print(f"\nwrote {run_dir / 'summary.md'}")
    return 0 if all_ok else 1


def cmd_report(args: argparse.Namespace) -> int:
    run_dir = args.run_dir.resolve()
    manifest = json.loads((run_dir / "manifest.json").read_text())
    footprint = json.loads((run_dir / "footprint.json").read_text()) if (run_dir / "footprint.json").exists() else {}
    records = [json.loads(l) for l in (run_dir / "raw.jsonl").read_text().splitlines() if l.strip()]
    path = run_dir / "code_metrics.json"
    code_metrics = (json.loads(path.read_text()) if path.exists() else
                    collect_code_metrics("usb", BENCH_IMPLS, board=manifest.get("board_profile", "esp32s3")))
    write_summary(run_dir, manifest, records, footprint, code_metrics)
    print(f"wrote {run_dir / 'summary.md'}")
    return 0


def main() -> int:
    p = argparse.ArgumentParser(description="wirelink-bench USB (ESP32-S3 / FRDM-MCXN947) tool")
    sub = p.add_subparsers(dest="cmd", required=True)
    add_codeloc_parser(sub, "usb")

    pb = sub.add_parser("build")
    pb.add_argument("--board", choices=sorted(BOARD_PROFILES), default="esp32s3")
    pb.add_argument("--build", type=Path, default=None)
    pb.add_argument("--host-build", type=Path, default=DEFAULT_HOST_BUILD)
    pb.add_argument("--wirelink", default=None)
    pb.add_argument("--wlc", default=None)
    pb.add_argument("--impls", default=None)
    pb.add_argument("--pristine", action="store_true")
    pb.add_argument("--extra-conf", type=Path, help="apply common Kconfig fragment")

    pf = sub.add_parser("footprint")
    pf.add_argument("--board", choices=sorted(BOARD_PROFILES), default="esp32s3")
    pf.add_argument("--build", type=Path, default=None)
    pf.add_argument("--out", type=Path, default=None)

    pfl = sub.add_parser("flash")
    pfl.add_argument("--board", choices=sorted(BOARD_PROFILES), default="esp32s3")
    pfl.add_argument("--build", type=Path, default=None)
    pfl.add_argument("--impl", default="wirelink_usb_bulk")
    pfl.add_argument("--control-port", default=None)

    pr = sub.add_parser("run")
    pr.add_argument("--board", choices=sorted(BOARD_PROFILES), default="esp32s3")
    pr.add_argument("--build", type=Path, default=None)
    pr.add_argument("--host-build", type=Path, default=DEFAULT_HOST_BUILD)
    pr.add_argument("--wirelink", default=None)
    pr.add_argument("--control-port", default=None)
    pr.add_argument("--impls", default=None)
    pr.add_argument("--scenarios", default=None)
    pr.add_argument("--scenario", type=Path, default=None)
    pr.add_argument("--expect-speed", type=int, default=None, help="verify negotiated USB speed in Mbps (e.g. 480 or 12)")
    pr.add_argument("--repeat", type=int, default=3)
    pr.add_argument("--timeout-ms", type=int, default=2000)
    pr.add_argument("--host-cpu", type=int, default=None)
    pr.add_argument("--quick", action="store_true")
    pr.add_argument("--no-flash", action="store_true")

    prep = sub.add_parser("report")
    prep.add_argument("run_dir", type=Path)

    args = p.parse_args()
    if args.cmd == "codeloc":
        return args.fn(args)
    return {
        "build": cmd_build,
        "footprint": cmd_footprint,
        "flash": cmd_flash,
        "run": cmd_run,
        "report": cmd_report,
    }[args.cmd](args)


if __name__ == "__main__":
    raise SystemExit(main())
