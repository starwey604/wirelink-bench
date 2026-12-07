#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure handwritten integration SLOC for the UART, USB and x86 benchmarks."""
from __future__ import annotations

import argparse
import ast
import json
import re
from dataclasses import dataclass, field
from pathlib import Path

from wlb_groups import UART_GROUP, USB_GROUP, X86_GROUP

ROOT = Path(__file__).resolve().parent.parent
SUITES = {
    "uart": tuple(UART_GROUP),
    "usb": tuple(USB_GROUP),
    "x86": tuple(X86_GROUP),
}
MCU, BOOT, HOST, TRANSPORT = "MCU 接入 (C/C++)", "MCU 传输/USB 启动", "主机接入 (C/C++)", "主机传输胶水"
IDL, CONF, BUILD, USB_BUILD = "Schema / IDL", "Kconfig / DTS", "CMake 构建", "Schema / 配置 / 构建"
PAIR, HEADERS = "Server + Client (C/C++)", "辅助/信封头"
COLUMNS = {"uart": (MCU, IDL, CONF, BUILD), "usb": (MCU, BOOT, HOST, TRANSPORT, USB_BUILD),
           "x86": (PAIR, HEADERS, IDL, BUILD)}
FW = "CONFIG_WLB_FW_"
SELECTORS = {FW + s for s in ("ROLE_SERVER", "IMPL_WIRELINK_DMA", "IMPL_WIRELINK_USB_BULK",
                              "IMPL_WIRELINK_DMA_SESSION", "IMPL_WIRELINK_IRQ_SESSION", "IMPL_LIBCSP_RDP",
                              "IMPL_WIRELINK_USB_BULK_SESSION", "IMPL_LIBCSP_RDP_CDC", "WIRELINK_USB_DEVICE",
                              "IMPL_EMPTY_USB", "USB_CDC", "TRANSPORT_USB", "IMPL_EMPTY", "USB_BULK")}
SELECTORS.update(("WLB_WIRELINK_SESSION", "WLB_CSP_RDP"))
ENVELOPE = "impls/common/envelope.h"

# Match literals before comments; keep physical newlines so both roles use the same line IDs.
STRING = r'"(?:\\.|[^"\\])*"'
CHAR = r"'(?:\\.|[^'\\])*'"
C_TOKENS = re.compile(STRING + "|" + CHAR + r"|/\*.*?\*/|//(?:\\\n|[^\n])*", re.S)
HASH_TOKENS = re.compile(STRING + r"|\#[^\n]*", re.S)


def source_lines(path: Path) -> list[str]:
    hashed = path.name == "CMakeLists.txt" or path.suffix in {".cmake", ".conf", ".options"}

    def strip(m: re.Match) -> str:
        token = m.group()
        return token if token[0] in "\"'" else " " + "\n" * token.count("\n")

    return (HASH_TOKENS if hashed else C_TOKENS).sub(strip, path.read_text()).splitlines()


@dataclass
class Statement:
    op: str
    arg: str
    lines: tuple[int, ...]


@dataclass
class Conditional:
    branches: list[tuple[Statement, list]] = field(default_factory=list)
    end: Statement | None = None


def nested(statements):
    """Group if/elif/else chains, preserving their directives for opaque conditions."""
    root = []
    body = root
    stack = []
    for stmt in statements:
        if stmt.op == "if":
            block = Conditional()
            body.append(block)
            stack.append((body, block))
        if stmt.op in ("if", "elif", "else"):
            body = []
            stack[-1][1].branches.append((stmt, body))
        elif stmt.op == "endif":
            body, block = stack.pop()
            block.end = stmt
        else:
            body.append(stmt)
    if stack:
        raise ValueError("unterminated conditional")
    return root


def c_statements(lines):
    it = iter(enumerate(lines, 1))
    for n, line in it:
        if not line.strip():
            continue
        match = re.match(r"\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", line)
        if not match:
            yield Statement("code", "", (n,))
            continue
        op, arg = match.groups()
        numbers = [n]
        while arg.rstrip().endswith("\\"):
            n, rest = next(it)
            arg = arg.rstrip()[:-1] + rest
            if rest.strip():
                numbers.append(n)
        if op in ("ifdef", "ifndef"):
            arg = ("!" if op == "ifndef" else "") + f"defined({arg.strip()})"
            op = "if"
        yield Statement(op, arg.strip(), tuple(numbers))


def cmake_statements(lines):
    """Read full commands (including multiline arguments), ignoring parentheses in strings."""
    it = iter(enumerate(lines, 1))
    for n, line in it:
        if not line.strip():
            continue
        numbers, parts = [], []
        depth = 0
        while True:
            if line.strip():
                numbers.append(n)
                parts.append(line.strip())
            unquoted = re.sub(STRING, "", line)
            depth += unquoted.count("(") - unquoted.count(")")
            if depth == 0:
                break
            n, line = next(it)
        command = re.fullmatch(r"(\w+)\s*\((.*)\)", " ".join(parts))
        if not command:
            raise ValueError(f"invalid CMake command at line {numbers[0]}")
        op, arg = command.groups()
        op = op.lower()
        yield Statement("elif" if op == "elseif" else op, arg.strip(), tuple(numbers))


def condition(expr: str, env: dict, selector_chain: bool) -> bool | None:
    """None = opaque. Only interpret benchmark booleans, never run source expressions."""
    names = set(re.findall(r"\b[A-Za-z_]\w*\b", expr)) - {"defined", "AND", "OR", "NOT"}
    if not names.intersection(env) and (names or not selector_chain):
        return None
    expr = re.sub(r"\bdefined\s*\(\s*(\w+)\s*\)", r"\1", expr)
    ops = {"&&": " and ", "AND": " and ", "||": " or ", "OR": " or ", "!": " not ", "NOT": " not "}
    expr = re.sub(r"\b(?:AND|OR|NOT)\b|&&|\|\||!", lambda m: ops[m.group()], expr)

    def truth(node):
        if isinstance(node, ast.Name):
            return bool(env[node.id]) if node.id in env else None
        if isinstance(node, ast.Constant) and type(node.value) is int:
            return bool(node.value)
        if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
            value = truth(node.operand)
            return None if value is None else not value
        if isinstance(node, ast.UnaryOp) and isinstance(node.op, (ast.UAdd, ast.USub)):
            return truth(node.operand)
        if isinstance(node, ast.BoolOp):
            values = [truth(v) for v in node.values]
            decisive = isinstance(node.op, ast.Or)  # true wins OR; false wins AND
            if decisive in values:
                return decisive
            return None if None in values else not decisive
        if isinstance(node, ast.Call):
            return None  # e.g. DT_HAS_ALIAS(...) combined with a role selector
        raise ValueError(f"unsupported selector expression: {expr}")

    return truth(ast.parse(expr.strip(), mode="eval").body)


def active_lines(nodes, env: dict) -> set[int]:
    result = set()
    for node in nodes:
        if isinstance(node, Statement):
            result.update(node.lines)
            continue
        opaque, selector_chain = False, False
        for header, body in node.branches:
            value = True if header.op == "else" else condition(header.arg, env, selector_chain)
            if header.op != "else":
                selector_chain |= value is not None
                opaque |= value is None
            if value is None or (header.op == "else" and opaque):
                result.update(header.lines)
            if value is not False:
                result.update(active_lines(body, env))
            if value is True:
                break
        if opaque:
            result.update(node.end.lines)
    return result


def role_union(nodes, envs):
    return set().union(*(active_lines(nodes, env) for env in envs))


def c_envs(role_envs):
    # Kconfig booleans: n (or absent) means the macro is undefined.
    return [{k: env.get(k, False) for k in SELECTORS} for env in role_envs]


def count_c_sloc(path: Path, role_envs: list[dict]) -> int:
    nodes = nested(c_statements(source_lines(Path(path))))
    return len(role_union(nodes, c_envs(role_envs)))


def usb_bootstrap(path, envs):
    branches = nested(c_statements(source_lines(path)))
    guards = [f"defined({FW}WIRELINK_USB_DEVICE)", f"defined({FW}TRANSPORT_USB)"]
    selected = [b for b in branches if isinstance(b, Conditional) and
                [re.sub(r"\s+", "", h.arg) for h, _ in b.branches] == guards]
    if not selected:
        raise ValueError(f"USB bootstrap blocks not found in {path}")
    return len(role_union(selected, c_envs(envs)))


def firmware_cmake(path, envs):
    blocks = nested(cmake_statements(source_lines(path)))
    lines = set()
    for block in blocks:
        if not isinstance(block, Conditional):
            continue
        first, body = block.branches[0]
        if first.arg.startswith(FW + "IMPL_") and any(h.op == "elif" for h, _ in block.branches):
            # Implementation cascade: evaluate nested role and transport tests too.
            lines.update(role_union([block], envs))
        elif first.arg.split() in ([FW + "IMPL_ERPC", "OR", FW + "IMPL_ERPC_CDC", "OR", "CONFIG_CPP"],
                                   [FW + "TRANSPORT_USB", "AND", "NOT", FW + "WIRELINK_USB_DEVICE"]):
            # Only the opt-in C++ project / sample_usbd include, not the default C project.
            for env in envs:
                if condition(first.arg, env, False):
                    lines.update(active_lines(body, env))
    return len(lines)


def host_cmake(path, target):
    commands = list(cmake_statements(source_lines(path)))

    def owned(name, constructor):
        return [s for s in commands if (s.op in (constructor, "wirelink_target_schema") or s.op.startswith("target_"))
                and s.arg.split()[:1] == [name]]

    selected = owned(target, "wlb_executable")
    if any(s.op == "target_link_libraries" and "wlb_usb_host" in s.arg.split()[1:]
           for s in selected):
        selected += owned("wlb_usb_host", "add_library")
    return sum(len(s.lines) for s in selected)


def config_sloc(path):
    return sum(1 for line in map(str.strip, source_lines(path)) if line and
               not re.match(r"CONFIG_WLB_FW_IMPL_\w+\s*=", line) and
               not re.fullmatch(r"CONFIG_WIRELINK\s*=\s*n", line))


def schema(impl):
    if impl.startswith("wirelink"):
        return ["schema/bench_session.wl" if impl.endswith("_session") else "schema/bench.wl"]
    if impl.startswith("nanopb") or impl == "zmq":
        return ["schema/bench.proto", "schema/bench.options"]
    return ["schema/bench.erpc"] if impl.startswith("erpc") else []


def x86_files(impl, add):
    base = Path("impls") / impl
    ext = "cpp" if impl == "erpc" else "c"
    sources = [base / f"{role}.{ext}" for role in ("server", "client")]
    helpers = [base / h for h in ("common.h", "common.hpp", "wl_poll.h", "config/erpc_config.h")
               if (ROOT / base / h).is_file()]
    if impl in ("wirelink", "wirelink_session"):
        helpers.extend(Path("impls/wirelink") / h for h in ("udp_server.h", "udp_client.h"))
    if impl == "wirelink_session":
        helpers.extend([base / "session_poll.h", Path("impls/wirelink/wl_poll.h")])
    if impl in ("libcsp", "libcsp_rdp"):
        helpers.append(Path("impls/common/csp_bench.h"))
    if impl == "libcsp_rdp":
        helpers.extend([base / "client_loop.h", Path("impls/libcsp/common.h"),
                        Path("impls/common/csp_rdp_server.h")])
    envelope = any(re.match(r'\s*#\s*include\s*[<"](?:[^">]*/)?envelope\.h[">]', line)
                   for p in sources + helpers for line in source_lines(ROOT / p))
    for path in sources:
        add(PAIR, path)
    for path in helpers:
        add(HEADERS, path)
    if envelope:
        add(HEADERS, ENVELOPE)
    for path in schema(impl):
        add(IDL, path)
    add(BUILD, base / "CMakeLists.txt")
    # Session targets consume the same subproject configuration, not the
    # stateless executable definitions that follow it.
    parent = {"libcsp_rdp": "libcsp", "wirelink_session": "wirelink"}.get(impl)
    if parent:
        def setup_sloc(path):
            lines = source_lines(path)
            target_setup = ("set(_schema", "foreach(role", "get_target_property")
            end = next(i for i, line in enumerate(lines) if line.startswith(target_setup))
            return sum(bool(line.strip()) for line in lines[:end])
        add(BUILD, Path("impls") / parent / "CMakeLists.txt", setup_sloc)
    return f"`{base}/`" + (" + `envelope.h`" if envelope else "")


def firmware_files(suite, impl, board, add):
    usb = suite == "usb"
    cdc = impl.endswith("_cdc")
    env = {k: False for k in SELECTORS}
    env.update({FW + "IMPL_" + name.upper(): name == impl for name in SUITES["uart"] + SUITES["usb"]})
    wirelink_bulk = impl in ("wirelink_usb_bulk", "wirelink_usb_bulk_session")
    env.update({FW + "WIRELINK_USB_DEVICE": wirelink_bulk,
                "WLB_WIRELINK_SESSION": impl.endswith("_session"),
                "WLB_CSP_RDP": impl in ("libcsp_rdp", "libcsp_rdp_cdc"),
                "CONFIG_CPP": impl.startswith("erpc"), FW + "USB_CDC": cdc,
                FW + "TRANSPORT_USB": usb, FW + "USB_BULK": usb and not cdc})
    envs = [{**env, FW + "ROLE_SERVER": role} for role in ([True] if usb else [True, False])]

    def firmware_sloc(path):
        return count_c_sloc(path, envs)

    stem = {"raw_cdc": "raw_uart", "nanopb_cdc": "nanopb_cobs", "erpc_cdc": "erpc",
            "wirelink_usb_bulk_session": "wirelink_usb_bulk", "libcsp_rdp_cdc": "libcsp",
            "libcsp_rdp": "libcsp", "wirelink_irq_session": "wirelink", "wirelink_dma_session": "wirelink",
            "libcsp_cdc": "libcsp", "wirelink_irq": "wirelink", "wirelink_dma": "wirelink"}.get(impl, impl)
    filename = f"impl_{stem}." + ("cpp" if stem == "erpc" else "c")
    add(MCU, "firmware/src/" + filename, firmware_sloc)
    if impl.startswith(("raw", "nanopb", "libcsp")):
        add(MCU, ENVELOPE, firmware_sloc)
    if stem == "libcsp":
        add(MCU, "impls/common/csp_bench.h")
    if impl in ("libcsp_rdp", "libcsp_rdp_cdc"):
        add(MCU, "impls/common/csp_rdp_server.h")
    if stem == "erpc":
        add(MCU, "firmware/erpc_config/erpc_config.h", firmware_sloc)
    note = f"`{filename}`"
    if usb:
        if not cdc and not wirelink_bulk:
            for ext in ("h", "c"):
                add(BOOT, f"firmware/src/usb_bulk_raw.{ext}", firmware_sloc)
        add(BOOT, "firmware/src/main.c", lambda p: usb_bootstrap(p, envs))
        client = impl.replace("_usb_bulk", "_bulk") + "_client"
        ext = "cpp" if wirelink_bulk or impl == "erpc_cdc" else "c"
        source = "wirelink_bulk_client" if wirelink_bulk else client
        add(HOST, f"impls/usb/{source}.{ext}", firmware_sloc if wirelink_bulk else None)
        if impl == "wirelink_usb_bulk_session":
            add(HOST, "impls/wirelink_session/session_poll.h")
        if stem == "libcsp":
            for suffix in ("c", "h"):
                add(TRANSPORT, f"impls/usb/csp_cdc_link.{suffix}")
        if impl == "libcsp_rdp_cdc":
            add(HOST, "impls/libcsp_rdp/client_loop.h")
        if impl == "erpc_cdc":
            for h in ("common.hpp", "config/erpc_config.h"):
                add(HOST, "impls/erpc/" + h)
        if wirelink_bulk:
            add(HOST, "impls/wirelink/wl_poll.h")
        else:
            glue = "tty_host" if cdc else "usb_bulk_host"
            for ext in ("h", "c"):
                add(TRANSPORT, f"impls/usb/{glue}.{ext}")
        note = f"`{filename}` + `{source}.{ext}`"

    for path in schema(impl):
        add(USB_BUILD if usb else IDL, path)
    add(USB_BUILD if usb else CONF, f"firmware/conf/{impl}.conf", config_sloc)
    if usb:
        add(USB_BUILD, f"firmware/overlays/{board}_usb_{'cdc' if cdc else 'bulk'}.overlay")
        if wirelink_bulk:
            add(USB_BUILD, "firmware/overlays/wirelink_usb_bulk.overlay")
        add(USB_BUILD, "impls/usb/CMakeLists.txt", lambda p: host_cmake(p, "usb_" + client))
    elif impl in ("wirelink_irq", "wirelink_irq_session"):
        add(CONF, "firmware/overlays/uart_irq.overlay")
    elif impl in ("wirelink_dma", "wirelink_dma_session"):
        add(CONF, "firmware/overlays/uart_dma.overlay")
    add(USB_BUILD if usb else BUILD, "firmware/CMakeLists.txt", lambda p: firmware_cmake(p, envs))
    return note


def metric_row(suite, impl, board):
    counts = dict.fromkeys(COLUMNS[suite], 0)
    files = []

    def add(category, path, counter=None):
        source = ROOT / path
        n = counter(source) if counter else sum(bool(s.strip()) for s in source_lines(source))
        counts[category] += n
        files.append({"path": str(path), "sloc": n, "category": category})

    note = x86_files(impl, add) if suite == "x86" else firmware_files(suite, impl, board, add)
    return {"impl": impl, "counts": counts, "total": sum(counts.values()), "files": files, "note": note}


def collect_code_metrics(suite: str, impls: list[str] | None = None, board: str = "esp32s3") -> dict:
    suites = list(SUITES) if suite == "all" else [suite]
    if any(s not in SUITES for s in suites):
        raise ValueError(f"unknown suite: {suite}")
    if "usb" in suites and board not in ("esp32s3", "mcxn947"):
        raise ValueError(f"unknown USB board: {board}")
    allowed = {im for s in suites for im in SUITES[s]}
    unknown = set(impls or []) - allowed
    if unknown:
        raise ValueError(f"unknown implementation(s) for {suite}: {', '.join(sorted(unknown))}")
    if suite == "all":
        return {"suite": "all", "suites": [
            collect_code_metrics(s, [i for i in SUITES[s] if impls is None or i in impls], board)
            for s in suites if impls is None or set(SUITES[s]).intersection(impls)]}
    return {"suite": suite, **({"board": board} if suite == "usb" else {}),
            "rows": [metric_row(suite, impl, board) for impl in SUITES[suite]
                     if impls is None or impl in impls]}


def format_code_metrics_md(data: dict) -> str:
    suite = data["suite"]
    if suite == "all":
        return "\n\n".join(f"### {s['suite'].upper()}\n\n{format_code_metrics_md(s)}" for s in data["suites"])
    columns = COLUMNS[suite]
    notes = "文件明细 / 备注" if suite == "uart" else "备注"
    groups = {"uart": UART_GROUP, "usb": USB_GROUP, "x86": X86_GROUP}[suite]
    labels = ("实现", "分组")
    lines = ["| " + " | ".join((*labels, *columns, "总计 (SLOC)", notes)) + " |",
             "|" + "---|" * len(labels) + "---:|" * (len(columns) + 1) + "---|"]
    for row in data["rows"]:
        values = " | ".join(str(row["counts"][c]) for c in columns)
        group = groups.get(row["impl"], "—")
        lines.append(f"| `{row['impl']}` | {group} | {values} | {row['total']} | {row['note']} |")
    scope = {"uart": "双板按 server/client 有效行的并集计数。",
             "usb": f"MCU 只计 server，使用 `{data.get('board')}` overlay；"
                    "非 Wirelink 实现只计仓内 USB 启动胶水，不计 Zephyr 外部 `sample_usbd` 样板。",
             "x86": "计入 server、client 及其接入头文件。"}[suite]
    lines += ["", "> SLOC 按非空、非注释物理行计数。" + scope +
              "每个实现的 `envelope.h` 只计一次；不计共享测试循环（`main.c`）、"
              "`fw_harness.h`、`fault.c`、`wlb.h` 或生成代码。"]
    return "\n".join(lines)


def cli_options(parser, suite):
    parser.add_argument("--impls", help="comma-separated implementations (default: all in suite)")
    parser.add_argument("--out", type=Path, help="also write per-file JSON to PATH", metavar="PATH")
    if suite in ("usb", "all"):
        parser.add_argument("--board", choices=("esp32s3", "mcxn947"), default="esp32s3")
    parser.set_defaults(suite=suite, fn=cmd_codeloc)


def cmd_codeloc(args):
    try:
        data = collect_code_metrics(args.suite, args.impls.split(",") if args.impls else None,
                                    getattr(args, "board", "esp32s3"))
    except ValueError as error:
        raise SystemExit(str(error)) from error
    encoded = json.dumps(data, ensure_ascii=False, indent=2)
    if args.out:
        args.out.write_text(encoded + "\n")
    print(encoded if getattr(args, "json", False) else format_code_metrics_md(data))
    return 0


def add_codeloc_parser(sub, suite):
    cli_options(sub.add_parser("codeloc", help="measure handwritten integration SLOC (S12)"), suite)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cli_options(parser, "all")
    parser.add_argument("--suite", choices=(*SUITES, "all"), default="all")
    parser.add_argument("--json", action="store_true", help="print per-file JSON instead of Markdown")
    return cmd_codeloc(parser.parse_args())


if __name__ == "__main__":
    raise SystemExit(main())
