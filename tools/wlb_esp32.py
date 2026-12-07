#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""wirelink-bench ESP32-S3 dual-board UART orchestrator.

Commands:
  build      Build the empty baseline and all nine UART implementations
  footprint  Measure static Flash/RAM (S10) from built ELFs and check heap usage
  codeloc    Measure handwritten integration SLOC (S12)
  flash      Flash one implementation onto --server-port and --client-port
  run        Flash, execute the S1–S4, S6 and S8 UART matrix across dual boards, and write report
  report     Rebuild summary.md from an existing results/esp32-* run directory
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import itertools
import json
import os
import re
import statistics
import subprocess
import sys
import time
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from wlb_code_metrics import add_codeloc_parser, collect_code_metrics, format_code_metrics_md
from wlb_groups import UART_GROUP as IMPL_GROUP, comparison_lines

ROOT = Path(__file__).resolve().parent.parent
FW_DIR = ROOT / "firmware"
DEFAULT_BUILD = ROOT / "build" / "esp32s3"
WEST_VENV_PY = Path("/home/ww/zephyrproject/.venv/bin/python")
WEST_BIN = Path("/home/ww/zephyrproject/.venv/bin/west")
SDK_DIR = Path("/home/ww/zephyr-sdk-1.0.1")
TOOL_PREFIX = SDK_DIR / "gnu" / "xtensa-espressif_esp32s3_zephyr-elf" / "bin" / "xtensa-espressif_esp32s3_zephyr-elf-"
BOARD = "esp32s3_devkitc/esp32s3/procpu"

BENCH_IMPLS = list(IMPL_GROUP)
ALL_IMPLS = ["empty", *BENCH_IMPLS]
NO_FAULT_IMPLS = {"libcsp_rdp"}
FAULTS = {"flip", "drop", "insert"}
FLOOR = "raw_uart"
IMPL_META = {
    "empty": ("none", "空固件基线（仅作 S10 增量对照）"),
    "raw_uart": ("UART IRQ", "无协议 / 4 B帧头 + 8 B信封 / 物理下限"),
    "nanopb_cobs": ("UART IRQ", "protobuf(nanopb) / COBS+CRC16 + 8 B信封 / UART IRQ"),
    "libcsp": ("UART IRQ", "libcsp v2.1 / KISS+CRC32(无IDL) / UART IRQ"),
    "erpc": ("UART IRQ", "eRPC 1.14 IDL / FramedTransport+CRC16 / UART IRQ"),
    "wirelink_irq": ("UART IRQ", "schema节点 / COBS+CRC16 / uart_irq"),
    "wirelink_dma": ("UART DMA", "schema节点 / COBS+CRC16 / uart_dma"),
    "wirelink_irq_session": ("UART IRQ", "schema 节点 / 500 ms 租约 / COBS+CRC16"),
    "wirelink_dma_session": ("UART DMA", "schema 节点 / 500 ms 租约 / COBS+CRC16"),
    "libcsp_rdp": ("UART IRQ", "KISS+CRC32 / 持久 RDP 连接，窗口 8，关闭延迟 ACK"),
}


def zephyr_env() -> dict[str, str]:
    env = os.environ.copy()
    env["ZEPHYR_BASE"] = str(ROOT / "zephyr")
    env["ZEPHYR_TOOLCHAIN_VARIANT"] = "zephyr"
    env["ZEPHYR_SDK_INSTALL_DIR"] = str(SDK_DIR)
    env["PATH"] = f"{WEST_BIN.parent}:{env.get('PATH', '')}"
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
    for cand in [ROOT / "deps" / "wlc" / "target" / "release" / "wlc",
                 wirelink_dir / "wlc" / "target" / "release" / "wlc"]:
        if cand.exists():
            return cand.resolve()
    raise SystemExit("wlc executable not found; pass --wlc PATH")


def resolve_erpcgen() -> Path:
    cand = ROOT / "build" / "host" / "impls" / "erpc" / "wlb_erpcgen"
    if cand.exists():
        return cand.resolve()
    raise SystemExit("wlb_erpcgen not found; run `python3 tools/wlb.py build --impls erpc` first")


def resolve_nanopb_python() -> str:
    for cand in ["/usr/bin/python3", sys.executable, str(WEST_VENV_PY)]:
        if not cand:
            continue
        r = subprocess.run([cand, "-c", "import google.protobuf"], capture_output=True)
        if r.returncode == 0:
            return cand
    raise SystemExit("no python interpreter with google.protobuf found for nanopb_generator.py")


def elf_path(build_root: Path, impl: str, role: str) -> Path:
    return build_root / f"{impl}_{role}" / "zephyr" / "zephyr.elf"


# ---------------------------------------------------------------- build -----
def targets_for(impls: list[str], roles: list[str] | None = None) -> list[tuple[str, str]]:
    out = []
    for impl in impls:
        rlist = ["server"] if impl == "empty" and roles is None else (roles or ["server", "client"])
        for role in rlist:
            out.append((impl, role))
    return out


def cmd_build(args: argparse.Namespace) -> int:
    wirelink_dir = resolve_wirelink(args.wirelink)
    wlc_bin = resolve_wlc(args.wlc, wirelink_dir)
    impls = args.impls.split(",") if args.impls else ALL_IMPLS
    roles = args.roles.split(",") if args.roles else None
    env = zephyr_env()
    extra = args.extra_conf.resolve() if args.extra_conf else None
    if extra and not extra.is_file():
        raise SystemExit(f"missing common Kconfig fragment: {extra}")
    for impl, role in targets_for(impls, roles):
        if impl not in IMPL_META or role not in {"server", "client"}:
            raise SystemExit(f"invalid target: {impl}_{role}")
        bdir = args.build / f"{impl}_{role}"
        dtc_files = ["boards/esp32s3_devkitc_esp32s3_procpu.overlay"]
        if impl in ("wirelink_irq", "wirelink_irq_session"):
            dtc_files.append("overlays/uart_irq.overlay")
        elif impl in ("wirelink_dma", "wirelink_dma_session"):
            dtc_files.append("overlays/uart_dma.overlay")
        cmd = [
            str(WEST_BIN), "build",
            "-b", BOARD,
            "-d", str(bdir),
            "-s", str(FW_DIR),
        ]
        if args.pristine:
            cmd += ["-p", "always"]
        cmd += [
            "--",
            f"-DWLB_WIRELINK_DIR={wirelink_dir}",
            f"-DWIRELINK_WLC_EXECUTABLE={wlc_bin}",
            f"-DOVERLAY_CONFIG=conf/{impl}.conf" + (f";{extra}" if extra else ""),
            f"-DCONFIG_WLB_FW_ROLE_{role.upper()}=y",
            f"-DDTC_OVERLAY_FILE={';'.join(dtc_files)}",
        ]
        if impl == "erpc":
            cmd.append(f"-DWLB_ERPCGEN_EXECUTABLE={resolve_erpcgen()}")
        elif impl == "nanopb_cobs":
            cmd.append(f"-DWLB_NANOPB_PYTHON={resolve_nanopb_python()}")
        print(f"=== building {impl}_{role} ===")
        subprocess.run(cmd, env=env, cwd=ROOT, check=True)
    return 0


# ------------------------------------------------------------ footprint -----
def measure_elf(elf: Path) -> dict:
    size_bin = Path(f"{TOOL_PREFIX}size")
    nm_bin = Path(f"{TOOL_PREFIX}nm")
    out = subprocess.check_output([str(size_bin), "-A", str(elf)], text=True)
    sections: dict[str, int] = {}
    for line in out.splitlines():
        m = re.match(r"^(\.\S+|total)\s+(\d+)", line.strip())
        if m:
            sections[m.group(1)] = int(m.group(2))
    rom_keys = [".text", ".flash.rodata", ".flash.rodata_end", "initlevel", "device_area",
                "device_api_area", ".iram0.vectors", ".iram0.text", ".loader.text",
                ".dram0.data", ".loader.data", "sw_isr_table"]
    ram_keys = [".dram0.data", ".loader.data", "sw_isr_table", "device_states",
                "k_heap_area", ".dram0.bss", ".dram0.noinit"]
    rom_bytes = sum(sections.get(k, 0) for k in rom_keys)
    ram_bytes = sum(sections.get(k, 0) for k in ram_keys)
    iram_bytes = sections.get(".iram0.text", 0) + sections.get(".iram0.vectors", 0) + sections.get(".loader.text", 0)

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
        "flash_text": sections.get(".text", 0),
        "flash_rodata": sections.get(".flash.rodata", 0),
        "iram_text": iram_bytes,
        "dram_data": sections.get(".dram0.data", 0),
        "dram_bss": sections.get(".dram0.bss", 0),
        "noinit": sections.get(".dram0.noinit", 0),
        "heap_symbols": sorted(heap_syms),
    }


def collect_footprint(build_root: Path, impls: list[str] | None = None) -> dict:
    selected = impls or ALL_IMPLS
    entries: dict[str, dict] = {}
    for impl, role in targets_for(selected):
        elf = elf_path(build_root, impl, role)
        if elf.exists():
            info = measure_elf(elf)
            config = elf.parent / ".config"
            if config.exists():
                size = re.search(r"^CONFIG_SOC_ESP32S3_INSTRUCTION_CACHE_SIZE=(0x[0-9a-fA-F]+|[0-9]+)$",
                                 config.read_text(), re.MULTILINE)
                if size:
                    info["icache_bytes"] = int(size[1], 0)
            entries[f"{impl}_{role}"] = info
    base = entries.get("empty_server")
    for name, info in entries.items():
        if base is not None:
            info["rom_delta"] = info["rom_bytes"] - base["rom_bytes"]
            info["ram_delta"] = info["ram_bytes"] - base["ram_bytes"]
    return entries


def format_footprint_md(entries: dict[str, dict]) -> str:
    lines = [
        "| 目标 | 分组 | Flash/ROM (B) | Δ ROM (B) | 静态 RAM (B) | Δ RAM (B) | `.text` | `.iram0.text` | `.dram0.bss` | 堆符号 |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---|",
    ]
    for name, e in entries.items():
        impl = name.rsplit("_", 1)[0]
        d_rom = f"{e['rom_delta']:+d}" if "rom_delta" in e else "—"
        d_ram = f"{e['ram_delta']:+d}" if "ram_delta" in e else "—"
        heap = ",".join(e["heap_symbols"]) if e["heap_symbols"] else "0（零堆）"
        lines.append(
            f"| `{name}` | {IMPL_GROUP.get(impl, '基线')} | {e['rom_bytes']:,} | {d_rom} | {e['ram_bytes']:,} | {d_ram} | "
            f"{e['flash_text']:,} | {e['iram_text']:,} | {e['dram_bss']:,} | {heap} |"
        )
    if entries and all("icache_bytes" in e for e in entries.values()):
        groups = {}
        for name, info in entries.items():
            groups.setdefault(info["icache_bytes"] // 1024, []).append(name)
        if len(groups) == 1:
            lines.append(f"\n所有列出镜像的指令缓存：{next(iter(groups))} KiB（不计入静态 RAM）。")
        else:
            detail = "；".join(f"{size} KiB: {', '.join(names)}" for size, names in groups.items())
            lines.append(f"\n混合指令缓存配置，比较时须区分：{detail}。")
    return "\n".join(lines)


def cmd_footprint(args: argparse.Namespace) -> int:
    entries = collect_footprint(args.build)
    if not entries:
        raise SystemExit(f"no built ELFs under {args.build}; run build first")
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


def flash_one(build_root: Path, impl: str, role: str, port: str, *, rebuild: bool = True) -> None:
    bdir = build_root / f"{impl}_{role}"
    if not bdir.exists():
        raise SystemExit(f"missing build directory {bdir}; run build first")
    print(f"=== flashing {impl}_{role} -> {port} ===")
    subprocess.run(
        [str(WEST_BIN), "flash", *([] if rebuild else ["--no-rebuild"]), "-d", str(bdir), "--esp-device", port],
        env=zephyr_env(),
        cwd=ROOT,
        check=True,
    )


def cmd_flash(args: argparse.Namespace) -> int:
    flash_one(args.build, args.impl, "server", args.server_port)
    flash_one(args.build, args.impl, "client", args.client_port)
    return 0


# ------------------------------------------------------------------ run -----
def open_console(port: str, baud: int = 115200):
    import serial
    ser = serial.Serial(port, baud, timeout=0.2)
    return ser


def reset_board(port: str, expect_role: str, expect_impl: str, timeout_s: float = 8.0):
    import serial
    deadline = time.monotonic() + timeout_s
    # Hold the handle open across the RTS(EN) pulse so UART0 bridges capture boot output
    # immediately, while still reopening gracefully if USB Serial/JTAG re-enumerates.
    ser = serial.Serial(port, 115200, timeout=0.2)
    try:
        ser.reset_input_buffer()
        ser.dtr = False
        ser.rts = True
        time.sleep(0.1)
        ser.rts = False
    except (serial.SerialException, OSError):
        ser.close()
        ser = None

    while time.monotonic() < deadline:
        if ser is None:
            try:
                ser = serial.Serial(port, 115200, timeout=0.2)
            except (serial.SerialException, OSError):
                time.sleep(0.15)
                continue
        try:
            chunk = ser.readline()
        except (serial.SerialException, OSError):
            ser.close()
            ser = None
            time.sleep(0.15)
            continue
        if chunk:
            line = chunk.decode("utf-8", errors="replace").strip()
            if line.startswith("WLB_READY "):
                if f"role={expect_role}" not in line or f"impl={expect_impl}" not in line:
                    ser.close()
                    raise RuntimeError(f"{port} mismatch: got {line!r}, expected {expect_impl}_{expect_role}")
                ser.write(b"PING\n")
                read_until_prefix(ser, "WLB_PONG", 3.0)
                return ser
    if ser is not None:
        ser.close()
    raise RuntimeError(f"{port} timed out waiting for WLB_READY ({expect_impl}_{expect_role})")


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


def expand_cases(cfg: dict, bauds_override: list[int] | None, only: set[str] | None, quick: bool) -> list[dict]:
    bauds = bauds_override or cfg.get("bauds", [921600, 3000000])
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
                    if sc["kind"] in FAULTS: count = max(count, 64)
                cases.append({
                    "scenario_id": sid,
                    "title": sc["title"],
                    **({"fault_stride": int(sc["fault_stride"])} if sc["kind"] in FAULTS else {}),
                    "baud": int(baud),
                    "kind": sc["kind"],
                    "size": int(sz),
                    "window": int(win),
                    "count": count,
                    "warmup": warmup,
                    "rate_hz": int(rate),
                })
    return cases


def cases_for_impl(impl: str, cases: list[dict]) -> list[dict]:
    if impl in NO_FAULT_IMPLS:
        return [c for c in cases if c["kind"] not in FAULTS]
    return cases


def set_baud(server_ser, client_ser, baud: int) -> None:
    cmd = f"BAUD {baud}\n".encode()
    server_ser.reset_input_buffer()
    client_ser.reset_input_buffer()
    server_ser.write(cmd)
    client_ser.write(cmd)
    read_until_prefix(server_ser, f"WLB_BAUD_OK {baud}", 3.0)
    read_until_prefix(client_ser, f"WLB_BAUD_OK {baud}", 3.0)
    time.sleep(0.02)


def run_pair(server_ser, client_ser, impl: str, case: dict, timeout_ms: int) -> tuple[dict, dict]:
    extension = f' {case["fault_stride"]}' if case["kind"] in FAULTS else ""
    cmd = (
        f"RUN {case['baud']} {case['kind']} {case['size']} {case['window']} "
        f"{case['count']} {case['warmup']} {case['rate_hz']} {timeout_ms}{extension}\n"
    ).encode()
    case_timeout_s = max(15.0, (case["count"] + case["warmup"]) * 0.08 + 10.0)
    if case["kind"] == "telemetry" or case["kind"] in FAULTS:
        client_ser.reset_input_buffer()
        server_ser.reset_input_buffer()
        client_ser.write(cmd)
        read_until_prefix(client_ser, "READY", 5.0)
        server_ser.write(cmd)
        server_rep = read_json_and_idle(server_ser, case_timeout_s)
        client_rep = read_json_and_idle(client_ser, case_timeout_s)
        return server_rep, client_rep

    server_ser.reset_input_buffer()
    client_ser.reset_input_buffer()
    server_ser.write(cmd)
    read_until_prefix(server_ser, "READY", 5.0)
    client_ser.write(cmd)
    client_rep = read_json_and_idle(client_ser, case_timeout_s)
    server_ser.write(b"STOP\n")
    server_rep = read_json_and_idle(server_ser, 5.0)
    return server_rep, client_rep


# --------------------------------------------------------------- report -----
def med(xs: list[float]) -> float:
    return statistics.median(xs) if xs else 0.0


def fmt_lat(r: dict) -> str:
    l = r.get("lat_us", {})
    return f"{med([l.get('p50', 0)]):.1f} / {med([l.get('p99', 0)]):.1f} / {med([l.get('max', 0)]):.1f}"


def fault_metrics(server: dict, client: dict) -> dict:
    """Durations are always differences on one board's clock, never UART0 wall time."""
    tx, rx = server["tx_us"], client["valid_rx_us"]
    damaged = set(server["damaged_seq"])
    if len(tx) != len(rx) or not all(tx) or not damaged:
        raise ValueError("incomplete fault trace")
    recovered, outages = [], []
    censored = 0
    for seq in sorted(damaged):
        following = next((j for j in range(seq + 1, len(rx)) if rx[j] and j not in damaged), None)
        if following is None:
            censored += 1
            continue
        # TX spacing to the next clean frame known to be accepted. RX outage
        # includes the interval from the preceding intact sample to recovery.
        recovered.append(tx[following] - tx[seq])
        prior = next((j for j in range(seq - 1, -1, -1) if rx[j] and j not in damaged), None)
        if prior is not None:
            outages.append(rx[following] - rx[prior])
    return {"valid": sum(bool(x) for x in rx), "censored": censored,
            "tx_recovery_us": recovered, "rx_outage_us": outages}


def case_passed(case: dict, server: dict, client: dict) -> bool:
    if not (server["ok"] and client["ok"]) or any(
        role.get(key, 0) for role in (server, client)
        for key in ("io_errors", "corrupt", "failed", "timeouts")
    ):
        return False
    kind = case["kind"]
    total = case["count"] + case["warmup"]
    if kind in FAULTS:
        # Loss and acquisition deadlines are S8 measurements; accepting a wrong
        # application message or failing to apply the requested faults is a failure.
        return (server["sent"] == client["expected"] == total
                and 0 < server["injected"] == server["exposed_bytes"] // case["fault_stride"]
                and len(server["tx_us"]) == len(client["valid_rx_us"]) == total
                and all(server["tx_us"])
                and all(client["valid_rx_us"][:case["warmup"]])
                and not (client["dup"] or client["ooo"]))
    if kind == "telemetry":
        return server["sent"] == client["received"] == total and not (client["lost"] or client["dup"])
    if kind == "mixed" and client["samples_received"] != server["samples_sent"]:
        return False
    return client["lat_us"]["n"] == case["count"]


def write_summary(run_dir: Path, manifest: dict, records: list[dict], footprint: dict,
                  code_metrics: dict | None = None) -> None:
    by_key: dict[tuple, list[tuple[dict, dict]]] = {}
    for rec in records:
        c = rec["case"]
        key = (c["scenario_id"], c["baud"], c["size"], c["window"], c["rate_hz"], rec["impl"])
        by_key.setdefault(key, []).append((rec["server"], rec["client"]))

    lines = [
        f"# wirelink-bench ESP32-S3 UART 结果（`{run_dir.name}`）\n",
        f"- 时间：{manifest['timestamp']}",
        f"- 板卡：`{manifest['board']}`，硬件接线：`UART1 TX(GPIO17) <-> RX(GPIO18)`，Console：`UART0 (115200)`",
        f"- Zephyr：`{manifest['zephyr_rev'][:12]}`（dirty={manifest['zephyr_dirty']}），Wirelink：`{manifest['wirelink_rev'][:12]}`（dirty={manifest['wirelink_dirty']}）",
        f"- 重复次数：{manifest['repeat']}（下表为各次中位数），场景文件：[{manifest['scenario_file']}]({manifest['scenario_file']})\n",
    ]
    passed = sum(case_passed(r["case"], r["server"], r["client"]) for r in records)
    lines.append(f"- 完成 {len(records)} 组，满足各场景完整性条件 {passed} 组。S8 的丢帧单列，错误交付判为失败。\n")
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
    if "libcsp_rdp" in impls and any(r["case"]["kind"] in FAULTS for r in records):
        lines += ["S8 以 200 Hz 发送不重传的帧，在固定的 `total/rate + 750 ms` 窗口内观察帧重同步与租约存活。"
                  "KISS+CRC32 的恢复由 `libcsp` 测量；在 $10^{-3}$ BER 下，`libcsp_rdp` 的阻塞式 ARQ "
                  "窗口会停顿至超出观测期，因此不参加 S8。", ""]

    bauds = sorted({rec["case"]["baud"] for rec in records})
    sids = []
    for rec in records:
        if rec["case"]["scenario_id"] not in sids:
            sids.append(rec["case"]["scenario_id"])

    for baud in bauds:
        lines.append(f"## 波特率 `{baud}` bps\n")
        for sid in sids:
            sub = [r for r in records if r["case"]["baud"] == baud and r["case"]["scenario_id"] == sid]
            if not sub:
                continue
            title = sub[0]["case"]["title"]
            kind = sub[0]["case"]["kind"]
            lines.append(f"### {title}（`{baud}` bps）\n")
            combos = sorted({(r["case"]["size"], r["case"]["window"], r["case"]["rate_hz"]) for r in sub})
            if kind in FAULTS:
                lines += [
                    "| 实现 | 分组 | 注入事件 / 暴露字节 | 有效交付 / 发送 | 错误交付 / 重复 / 乱序 | 恢复间距 p50 (ms) | RX 中断最长 (ms) | 未恢复事件 / 观测截止 / 读超时 |",
                    "|---|---|---:|---:|---:|---:|---:|---:|",
                ]
                for im in impls:
                    group = [r for r in sub if r["impl"] == im]
                    if not group: continue
                    metrics = [fault_metrics(r["server"], r["client"]) for r in group]
                    recover = [x for m in metrics for x in m["tx_recovery_us"]]
                    outages = [x for m in metrics for x in m["rx_outage_us"]]
                    median = f"{med(recover) / 1000:.2f}" if recover else "—"
                    longest = f"{max(outages) / 1000:.2f}" if outages else "—"
                    injected = sum(r["server"]["injected"] for r in group)
                    exposed = sum(r["server"]["exposed_bytes"] for r in group)
                    sent = sum(r["server"]["sent"] for r in group)
                    false_accept = sum(r["client"]["corrupt"] for r in group)
                    dup = sum(r["client"]["dup"] for r in group)
                    ooo = sum(r["client"]["ooo"] for r in group)
                    deadlines = sum(r["client"]["receive_deadline"] for r in group)
                    read_timeouts = (str(sum(r["client"]["read_timeouts"] for r in group))
                                     if all("read_timeouts" in r["client"] for r in group) else "—")
                    lines.append(f"| `{im}` | {IMPL_GROUP[im]} | {injected} / {exposed} | {sum(m['valid'] for m in metrics)} / {sent} | "
                                 f"{false_accept} / {dup} / {ooo} | {median} | {longest} | {sum(m['censored'] for m in metrics)} / {deadlines} / {read_timeouts} |")
                lines.append("")
                continue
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
                            paired = [r["client"]["lat_us"][q] / controls[r["rep"]][q] for r in rows
                                      if controls.get(r["rep"], {}).get(q, 0)]
                            ratios.append(f"{med(paired):.2f}" if len(paired) == len(rows) else "—")
                        actual = med([r["server"]["sample_rate"] for r in rows])
                        sent = sum(r["server"]["samples_sent"] for r in rows)
                        lost = sent - sum(r["client"]["samples_received"] for r in rows)
                        missed = sum(r["server"]["missed_slots"] for r in rows)
                        failures = sum(r["client"]["failed"] for r in rows)
                        timeouts = sum(r["client"]["timeouts"] for r in rows)
                        loss = f"{lost}/{sent} ({lost / sent:.2%})" if sent else "—"
                        lines.append(f"| `{im}` | {IMPL_GROUP[im]} | {rate} / {actual:.1f} | {lat} | {' / '.join(ratios)} | "
                                     f"{missed} / {loss} | {failures} / {timeouts} |")
                lines.append("")
                continue
            if kind in ("rpc", "echo"):
                lines += [
                    "| 条件 | 实现 | 分组 | 吞吐 (ops/s) | RTT p50/p99/max (µs) | Client CPU (µs/op) | Server CPU (µs/op) | 错误/阻塞 |",
                    "|---|---|---|---:|---:|---:|---:|---|",
                ]
                for sz, win, rate in combos:
                    cond = f"size={sz} B, win={win}"
                    for im in impls:
                        pairs = by_key.get((sid, baud, sz, win, rate, im), [])
                        if not pairs:
                            continue
                        srvs = [p[0] for p in pairs]
                        clis = [p[1] for p in pairs]
                        ops = med([c["ops_per_s"] for c in clis])
                        p50 = med([c["lat_us"]["p50"] for c in clis])
                        p99 = med([c["lat_us"]["p99"] for c in clis])
                        mx = med([c["lat_us"]["max"] for c in clis])
                        ccpu = med([c["cpu_us_per_op"] for c in clis])
                        scpu = med([s["cpu_us_per_op"] for s in srvs])
                        ok = all(case_passed(sub[0]["case"], s, c) for s, c in pairs)
                        errs = sum(c.get("failed", 0) + c.get("timeouts", 0) + c.get("io_errors", 0) + s.get("io_errors", 0) for s, c in pairs)
                        wb = int(med([c.get("would_block", 0) for c in clis]))
                        flag = "" if ok else " **FAIL**"
                        lines.append(
                            f"| {cond} | `{im}` | {IMPL_GROUP[im]} | {ops:,.1f} | {p50:.1f} / {p99:.1f} / {mx:.1f} | "
                            f"{ccpu:.1f} | {scpu:.1f} | err={errs}, wb={wb}{flag} |"
                        )
            else:
                lines += [
                    "| 条件 | 实现 | 分组 | 接收速率 (msg/s) | 丢包率 | 间隔 p50/p99/max (µs) | Pub CPU (µs/op) | Sub CPU (µs/op) | 状态 |",
                    "|---|---|---|---:|---:|---:|---:|---:|---|",
                ]
                for sz, win, rate in combos:
                    cond = f"size={sz} B, {'满速' if rate == 0 else f'{rate} Hz'}"
                    for im in impls:
                        pairs = by_key.get((sid, baud, sz, win, rate, im), [])
                        if not pairs:
                            continue
                        srvs = [p[0] for p in pairs]
                        clis = [p[1] for p in pairs]
                        rrate = med([c["recv_rate"] for c in clis])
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
                            f"| {cond} | `{im}` | {IMPL_GROUP[im]} | {rrate:,.1f} | {loss:.2f}% | {p50:.1f} / {p99:.1f} / {mx:.1f} | "
                            f"{pcpu:.1f} | {scpu:.1f} | {'OK' if ok else '**FAIL**'} (corrupt={corrupt}, io_err={io_err}) |"
                        )
            lines.append("")

    (run_dir / "summary.md").write_text("\n".join(lines) + "\n")


def cmd_run(args: argparse.Namespace) -> int:
    ensure_serial_python()
    wirelink_dir = resolve_wirelink(args.wirelink)
    impls = args.impls.split(",") if args.impls else BENCH_IMPLS
    bauds = [int(x) for x in args.bauds.split(",")] if args.bauds else None
    only = set(args.scenarios.split(",")) if args.scenarios else None
    sc_path = ROOT / "scenarios" / "esp32_uart.toml"
    cases = expand_cases(tomllib.loads(sc_path.read_text()), bauds, only, args.quick)
    matrix = [(im, cases_for_impl(im, cases)) for im in impls]
    total = sum(len(selected) for _, selected in matrix) * args.repeat
    if not total:
        raise SystemExit("no applicable cases selected")

    run_id = dt.datetime.now().strftime("esp32-%Y%m%d-%H%M%S")
    run_dir = ROOT / "results" / run_id
    run_dir.mkdir(parents=True, exist_ok=False)
    footprint = collect_footprint(args.build)
    (run_dir / "footprint.json").write_text(json.dumps(footprint, indent=2) + "\n")
    code_metrics = collect_code_metrics("uart", BENCH_IMPLS)
    (run_dir / "code_metrics.json").write_text(json.dumps(code_metrics, indent=2, ensure_ascii=False) + "\n")

    manifest = {
        "timestamp": dt.datetime.now().isoformat(),
        "board": BOARD,
        "impls": impls,
        "repeat": args.repeat,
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
    idx = 0
    all_ok = True
    try:
        for im, selected in matrix:
            if not selected:
                continue
            if not args.no_flash:
                flash_one(args.build, im, "server", args.server_port, rebuild=False)
                flash_one(args.build, im, "client", args.client_port, rebuild=False)
            srv = reset_board(args.server_port, "server", im)
            cli = reset_board(args.client_port, "client", im)
            try:
                active_baud = None
                for rep in range(args.repeat):
                    for case in selected:
                        idx += 1
                        if case["baud"] != active_baud:
                            set_baud(srv, cli, case["baud"])
                            active_baud = case["baud"]
                        srep, crep = run_pair(srv, cli, im, case, args.timeout_ms)
                        ok = case_passed(case, srep, crep)
                        if not ok:
                            all_ok = False
                        rec = {"impl": im, "rep": rep, "case": case, "server": srep, "client": crep}
                        records.append(rec)
                        raw_file.write(json.dumps(rec) + "\n")
                        raw_file.flush()
                        tag = "ok" if ok else "FAIL"
                        print(f"[{idx:3d}/{total}] {im:<13} {case['baud']:>7} {case['scenario_id']:<18} rep={rep} {tag}")
            finally:
                srv.close()
                cli.close()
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
                    collect_code_metrics("uart", BENCH_IMPLS))
    write_summary(run_dir, manifest, records, footprint, code_metrics)
    print(f"wrote {run_dir / 'summary.md'}")
    return 0


def main() -> int:
    p = argparse.ArgumentParser(description="wirelink-bench ESP32-S3 UART tool")
    sub = p.add_subparsers(dest="cmd", required=True)
    add_codeloc_parser(sub, "uart")

    pb = sub.add_parser("build")
    pb.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    pb.add_argument("--wirelink", default=None)
    pb.add_argument("--wlc", default=None)
    pb.add_argument("--impls", default=None)
    pb.add_argument("--roles", default=None)
    pb.add_argument("--pristine", action="store_true")
    pb.add_argument("--extra-conf", type=Path, help="apply the same Kconfig fragment to every selected firmware image")

    pf = sub.add_parser("footprint")
    pf.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    pf.add_argument("--out", type=Path, default=None)

    pfl = sub.add_parser("flash")
    pfl.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    pfl.add_argument("--impl", default="wirelink_irq")
    pfl.add_argument("--server-port", required=True)
    pfl.add_argument("--client-port", required=True)

    pr = sub.add_parser("run")
    pr.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    pr.add_argument("--wirelink", default=None)
    pr.add_argument("--server-port", required=True)
    pr.add_argument("--client-port", required=True)
    pr.add_argument("--impls", default=None)
    pr.add_argument("--bauds", default=None)
    pr.add_argument("--scenarios", default=None)
    pr.add_argument("--repeat", type=int, default=3)
    pr.add_argument("--timeout-ms", type=int, default=2000)
    pr.add_argument("--quick", action="store_true")
    pr.add_argument("--no-flash", action="store_true")

    prep = sub.add_parser("report")
    prep.add_argument("run_dir", type=Path)

    args = p.parse_args()
    if args.cmd == "codeloc":
        return args.fn(args)
    return {"build": cmd_build, "footprint": cmd_footprint, "flash": cmd_flash,
            "run": cmd_run, "report": cmd_report}[args.cmd](args)


if __name__ == "__main__":
    raise SystemExit(main())
