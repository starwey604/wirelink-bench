#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""wirelink-bench orchestrator: fetch / build / run / report / codeloc.

Every implementation ships two executables, <impl>_server (device role:
RPC server or telemetry publisher) and <impl>_client (host role: RPC load
generator or telemetry subscriber), sharing one CLI defined in
harness/include/wlb/wlb.h. This script only spawns, pins and collects them.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import itertools
import json
import os
import platform
import re
import selectors
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from wlb_groups import X86_GROUP as IMPL_GROUP, comparison_lines
from wlb_code_metrics import add_codeloc_parser, collect_code_metrics, format_code_metrics_md

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD = ROOT / "build" / "host"
IMPLS = list(IMPL_GROUP)  # raw_udp first: floor
BENCH_IMPLS = IMPLS
FLOOR = "raw_udp"
IMPL_META = {
    "raw_udp": ("UDP", "无协议 / +8 B信封 / 物理下限"),
    "nanopb": ("UDP", "protobuf + 8 B信封 / 尽力而为"),
    "wirelink": ("UDP", "schema节点 / CRC32 / 显式重试 / 4槽异步"),
    "libcsp": ("UDP", "CSP v2无连接 + CRC32"),
    "wirelink_session": ("UDP", "Wirelink 会话租约 500 ms"),
    "libcsp_rdp": ("UDP", "CSP v2 持久 RDP 连接 + CRC32 / 窗口 24，关闭延迟 ACK"),
    "zenoh_pico": ("TCP", "Zenoh 会话 / Queryable + PubSub"),
    "erpc": ("TCP", "eRPC IDL + CRC16 / 同步RPC + oneway"),
    "zmq": ("TCP", "ZeroMQ DEALER-ROUTER / XPUB-SUB + nanopb"),
}


# ---------------------------------------------------------------- fetch -----
def manifest_projects() -> list[dict[str, str]]:
    """Minimal reader for manifest/west.yml project entries (no PyYAML)."""
    projects, current = [], None
    for raw in (ROOT / "manifest" / "west.yml").read_text().splitlines():
        line = raw.split("#", 1)[0].rstrip()
        m = re.match(r"^\s*-\s+name:\s*(\S+)", line)
        if m:
            current = {"name": m.group(1)}
            projects.append(current)
            continue
        m = re.match(r"^\s+(repo-path|revision|path|remote):\s*(\S+)", line)
        if m and current is not None:
            current[m.group(1)] = m.group(2)
    return projects


def cmd_fetch(args: argparse.Namespace) -> int:
    only = set(args.only.split(",")) if args.only else None
    for p in manifest_projects():
        path = p.get("path", "")
        if not path.startswith("deps/") or p.get("remote") != "github":
            continue
        if only is not None and p["name"] not in only:
            continue
        dest = ROOT / path
        url = f"https://github.com/{p['repo-path']}"
        if not (dest / ".git").exists():
            print(f"fetch {p['name']} -> {path} @ {p['revision'][:12]}")
            dest.mkdir(parents=True, exist_ok=True)
            subprocess.run(["git", "init", "-q"], cwd=dest, check=True)
            subprocess.run(["git", "remote", "add", "origin", url], cwd=dest, check=True)
        have = git_rev(dest)
        if have != p["revision"]:
            subprocess.run(["git", "fetch", "-q", "--depth", "1", "origin", p["revision"]],
                           cwd=dest, check=True)
            subprocess.run(["git", "checkout", "-q", "--detach", p["revision"]], cwd=dest,
                           check=True)
        print(f"ok    {p['name']:<12} {path:<16} {p['revision'][:12]}")
    wlc = ROOT / "deps" / "wlc"
    if (only is None or "wlc" in only) and (wlc / "Cargo.toml").exists():
        subprocess.run(["cargo", "build", "--release", "--locked", "--manifest-path",
                        str(wlc / "Cargo.toml")], check=True)
    return 0


# ---------------------------------------------------------------- build -----
def cmd_build(args: argparse.Namespace) -> int:
    configure = ["cmake", "-S", str(ROOT), "-B", str(args.build), "-DCMAKE_BUILD_TYPE=Release"]
    if shutil.which("ninja"):
        configure += ["-G", "Ninja"]
    if args.wirelink:
        configure.append(f"-DWLB_WIRELINK_DIR={Path(args.wirelink).resolve()}")
    if args.wlc:
        configure.append(f"-DWLB_WLC={Path(args.wlc).resolve()}")
    if not (args.build / "CMakeCache.txt").exists() or args.wirelink or args.wlc:
        subprocess.run(configure, check=True)
    subprocess.run(["cmake", "--build", str(args.build), "--parallel"], check=True)
    return 0


# ------------------------------------------------------------------ run -----
def expand(name: str, spec: dict, quick: bool) -> list[dict]:
    lists = {k: (v if isinstance(v, list) else [v])
             for k, v in spec.items() if k in ("size", "window", "rate")}
    keys = list(lists)
    cases = []
    for combo in itertools.product(*(lists[k] for k in keys)) if keys else [()]:
        case = {"scenario": name, "kind": spec["kind"], "size": 16, "window": 1, "rate": 0}
        case.update(dict(zip(keys, combo)))
        if spec["kind"] == "telemetry":
            count = (case["rate"] * spec["duration_s"]) if case["rate"] else spec["max_count"]
        else:
            count = spec["count"]
        warmup = spec.get("warmup", 0)
        if quick:
            count, warmup = max(count // 10, 100), warmup // 10
        case.update(count=int(count), warmup=int(warmup))
        cases.append(case)
    return cases


def wlb_args(case: dict, local: int, peer: int) -> list[str]:
    return ["--scenario", case["kind"], "--size", str(case["size"]), "--window",
            str(case["window"]), "--count", str(case["count"]), "--warmup", str(case["warmup"]),
            "--rate", str(case["rate"]), "--local", str(local), "--peer", str(peer)]


def read_int(path: Path) -> int | None:
    try:
        return int(path.read_text().strip())
    except (OSError, ValueError):
        return None


def cpu_topology() -> list[dict]:
    """Read Linux sysfs CPU topology (physical core, L3 domain, max MHz, siblings)."""
    base = Path("/sys/devices/system/cpu")
    infos = []
    for entry in sorted(base.glob("cpu[0-9]*"), key=lambda p: int(p.name[3:])):
        cid = int(entry.name[3:])
        online = read_int(entry / "online")
        if online == 0:
            continue
        core_id = read_int(entry / "topology" / "core_id")
        pkg_id = read_int(entry / "topology" / "physical_package_id") or 0
        max_khz = read_int(entry / "cpufreq" / "cpuinfo_max_freq") or 0
        l3 = None
        for idx in sorted((entry / "cache").glob("index*")):
            if read_int(idx / "level") == 3:
                l3 = read_text(str(idx / "shared_cpu_list"))
                break
        siblings = read_text(str(entry / "topology" / "thread_siblings_list")) or str(cid)
        infos.append({
            "cpu": cid, "pkg": pkg_id, "core": core_id if core_id is not None else cid,
            "l3": l3 or f"pkg{pkg_id}", "max_mhz": round(max_khz / 1000.0, 1) if max_khz else None,
            "siblings": siblings,
        })
    return infos


def pick_default_cpus(topo: list[dict]) -> tuple[int | None, int | None]:
    """Pick two distinct physical cores sharing the same L3 domain & max frequency,
    avoiding CPU 0 (timer/legacy IRQs). Prefer highest-frequency domain."""
    if len(topo) < 2:
        return None, None
    # One logical CPU (the lowest id) per physical (pkg, core).
    by_core: dict[tuple[int, int], dict] = {}
    for info in topo:
        by_core.setdefault((info["pkg"], info["core"]), info)
    groups: dict[tuple[int, str, float], list[dict]] = {}
    for info in by_core.values():
        key = (info["pkg"], info["l3"], info["max_mhz"] or 0.0)
        groups.setdefault(key, []).append(info)
    candidates = []
    for key, members in groups.items():
        non_zero = [m for m in members if m["cpu"] != 0]
        pool = non_zero if len(non_zero) >= 2 else members
        if len(pool) >= 2:
            # Prefer highest max_mhz, then larger pool; take highest-numbered pair
            # (keeps away from low-numbered IRQ-heavy cores).
            candidates.append((key[2], len(pool), pool[-2]["cpu"], pool[-1]["cpu"]))
    if candidates:
        candidates.sort()
        _, _, c0, c1 = candidates[-1]
        return c0, c1
    cores = sorted(by_core.values(), key=lambda m: m["cpu"])
    return (cores[-2]["cpu"], cores[-1]["cpu"]) if len(cores) >= 2 else (None, None)


def child_setup(cpu: int | None, rt_prio: int | None):
    if cpu is None and rt_prio is None:
        return None
    def _apply() -> None:
        if cpu is not None:
            os.sched_setaffinity(0, {cpu})
        if rt_prio is not None:
            os.sched_setscheduler(0, os.SCHED_FIFO, os.sched_param(rt_prio))
    return _apply


def last_json(text: str) -> dict:
    for line in reversed(text.splitlines()):
        line = line.strip()
        if line.startswith("{"):
            return json.loads(line)
    raise RuntimeError(f"no JSON report in output:\n{text[-2000:]}")


def wait_ready(proc: subprocess.Popen, timeout: float) -> None:
    sel = selectors.DefaultSelector()
    sel.register(proc.stdout, selectors.EVENT_READ)
    deadline = dt.datetime.now().timestamp() + timeout
    while dt.datetime.now().timestamp() < deadline:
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
    raise RuntimeError(f"{proc.args[0]} did not become READY: {proc.stderr.read()}")


def port_free(port: int) -> bool:
    """Return True if port can be bound on loopback for both TCP and UDP."""
    for kind, reuse in ((socket.SOCK_STREAM, True), (socket.SOCK_DGRAM, False)):
        try:
            with socket.socket(socket.AF_INET, kind) as s:
                if reuse:
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s.bind(("127.0.0.1", port))
        except OSError:
            return False
    return True


def pick_port_pair(cur: int, base: int) -> int:
    for step in range(1, 2001):
        p = base + (cur - base + step * 2) % 4000
        if port_free(p) and port_free(p + 1):
            return p
    return base + (cur - base + 2) % 4000


def run_case(bindir: Path, impl: str, case: dict, port: int, cpus: tuple,
             rt_prio: int | None = None) -> dict:
    srv = [str(bindir / f"{impl}_server")] + wlb_args(case, port, port + 1)
    cli = [str(bindir / f"{impl}_client")] + wlb_args(case, port + 1, port)
    budget = 60 + case["count"] / 1000
    popen = dict(stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    srv_pre = child_setup(cpus[0], rt_prio)
    cli_pre = child_setup(cpus[1], rt_prio)
    if case["kind"] == "telemetry":
        # Subscriber (host) first, then the publisher (device) runs to completion.
        sub = subprocess.Popen(cli, preexec_fn=cli_pre, **popen)
        wait_ready(sub, 5)
        pub = subprocess.run(srv, preexec_fn=srv_pre, timeout=budget, **popen)
        sub_out, sub_err = sub.communicate(timeout=budget)
        return {"server": last_json(pub.stdout), "client": last_json(sub_out),
                "exit": [pub.returncode, sub.returncode],
                "stderr": (pub.stderr + sub_err)[-2000:]}
    server = subprocess.Popen(srv, preexec_fn=srv_pre, **popen)
    try:
        wait_ready(server, 5)
        client = subprocess.run(cli, preexec_fn=cli_pre, timeout=budget, **popen)
    finally:
        server.send_signal(signal.SIGINT)
    try:
        srv_out, srv_err = server.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        server.kill()
        srv_out, srv_err = server.communicate()
        raise
    return {"server": last_json(srv_out), "client": last_json(client.stdout),
            "exit": [server.returncode, client.returncode],
            "stderr": (srv_err + client.stderr)[-2000:]}


def git_rev(path: Path) -> str | None:
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=path, capture_output=True,
                              text=True, check=True).stdout.strip()
    except (subprocess.CalledProcessError, FileNotFoundError, NotADirectoryError):
        return None


def git_dirty(path: Path) -> bool | None:
    try:
        out = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"], cwd=path,
                             capture_output=True, text=True, check=True).stdout
        return bool(out.strip())
    except (subprocess.CalledProcessError, FileNotFoundError):
        return None


def cmake_cache(build: Path) -> dict[str, str]:
    cache = {}
    path = build / "CMakeCache.txt"
    if path.exists():
        for line in path.read_text().splitlines():
            m = re.match(r"^([A-Za-z0-9_]+):[A-Z]+=(.*)$", line)
            if m:
                cache[m.group(1)] = m.group(2)
    return cache


def first_line(cmd: list[str]) -> str | None:
    try:
        return subprocess.run(cmd, capture_output=True, text=True).stdout.splitlines()[0]
    except (OSError, IndexError):
        return None


def read_text(path: str) -> str | None:
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def environment(args: argparse.Namespace, scenario_file: Path,
                cpus: tuple[int | None, int | None], topo_map: dict[int, dict]) -> dict:
    cache = cmake_cache(args.build)
    cpu_model = next((l.split(":", 1)[1].strip() for l in
                      Path("/proc/cpuinfo").read_text().splitlines()
                      if l.startswith("model name")), platform.processor())
    gov = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    deps = {}
    for name, key in (("wirelink", "WLB_WIRELINK_DIR"), ("nanopb", "WLB_NANOPB_DIR"),
                      ("libcsp", "WLB_LIBCSP_DIR"), ("zenoh_pico", "WLB_ZENOH_PICO_DIR"),
                      ("erpc", "WLB_ERPC_DIR")):
        if key in cache:
            deps[name] = {"path": cache[key], "rev": git_rev(Path(cache[key])),
                          "dirty": git_dirty(Path(cache[key]))}
    zmq_ver = first_line(["pkg-config", "--modversion", "libzmq"])
    if zmq_ver:
        deps["libzmq"] = {"rev": zmq_ver}
    if "WLB_WLC" in cache:
        wlc = Path(cache["WLB_WLC"])
        deps["wlc"] = {"path": str(wlc), "version": first_line([str(wlc), "--version"]),
                       "rev": git_rev(wlc.parent.parent.parent)}
    return {
        "created": dt.datetime.now().astimezone().isoformat(timespec="seconds"),
        "host": {"kernel": platform.release(), "cpu": cpu_model, "nproc": os.cpu_count(),
                 "governor": gov.read_text().strip() if gov.exists() else None},
        "compiler": first_line([cache.get("CMAKE_C_COMPILER", "cc"), "--version"]),
        "build_type": cache.get("CMAKE_BUILD_TYPE"),
        "bench": {"rev": git_rev(ROOT), "dirty": git_dirty(ROOT)},
        "deps": deps,
        "scenarios": {"file": str(scenario_file.relative_to(ROOT)),
                      "sha256": hashlib.sha256(scenario_file.read_bytes()).hexdigest()},
        "argv": sys.argv[1:],
        "cpus": {"server": cpus[0], "client": cpus[1],
                 "server_info": topo_map.get(cpus[0]) if cpus[0] is not None else None,
                 "client_info": topo_map.get(cpus[1]) if cpus[1] is not None else None},
        "rt_prio": args.rt_prio,
        "max_cstate_latency_us": args.max_cstate_latency_us,
        "epp": read_text("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference"),
    }


def warn_cpu_pair(cpus: tuple[int | None, int | None], topo_map: dict[int, dict]) -> None:
    s, c = topo_map.get(cpus[0]), topo_map.get(cpus[1])
    if not (s and c):
        return
    if s["cpu"] == c["cpu"]:
        print(f"warning: server and client pinned to the same CPU ({s['cpu']})", file=sys.stderr)
    elif s["pkg"] == c["pkg"] and s["core"] == c["core"]:
        print(f"warning: server CPU {s['cpu']} and client CPU {c['cpu']} are SMT siblings "
              f"of the same physical core {s['core']}", file=sys.stderr)
    if s["l3"] != c["l3"]:
        print(f"warning: server CPU {s['cpu']} (L3 {s['l3']}) and client CPU {c['cpu']} "
              f"(L3 {c['l3']}) are on different L3/CCX domains", file=sys.stderr)
    if s["max_mhz"] and c["max_mhz"] and abs(s["max_mhz"] - c["max_mhz"]) > 50:
        print(f"warning: asymmetric cores: server CPU {s['cpu']} ({s['max_mhz']} MHz) vs "
              f"client CPU {c['cpu']} ({c['max_mhz']} MHz)", file=sys.stderr)


def cmd_run(args: argparse.Namespace) -> int:
    scenario_file = Path(args.scenarios_file).resolve()
    specs = tomllib.loads(scenario_file.read_text())
    selected = [s for s in specs if not args.scenarios or
                any(s == k or s.startswith(k + "_") for k in args.scenarios.split(","))]
    bindir = args.build / "bin"
    if args.impls:
        impls = args.impls.split(",")
        missing = [i for i in impls for r in ("server", "client") if not (bindir / f"{i}_{r}").exists()]
        if missing:
            print(f"missing executables in {bindir}: {missing}; run `tools/wlb.py build`")
            return 2
    else:
        impls = [i for i in IMPLS if (bindir / f"{i}_server").exists() and (bindir / f"{i}_client").exists()]
        if not impls:
            print(f"no executables in {bindir}; run `tools/wlb.py build`")
            return 2
    topo = cpu_topology()
    topo_map = {t["cpu"]: t for t in topo}
    auto_s, auto_c = pick_default_cpus(topo)
    cpus = (auto_s if args.server_cpu is None else (None if args.server_cpu < 0 else args.server_cpu),
            auto_c if args.client_cpu is None else (None if args.client_cpu < 0 else args.client_cpu))
    warn_cpu_pair(cpus, topo_map)
    if args.rt_prio is not None:
        if not (1 <= args.rt_prio <= 99):
            raise SystemExit("--rt-prio must be in 1..99")
        # Fail fast before creating results/ if SCHED_FIFO is not permitted.
        p = subprocess.run([sys.executable, "-c",
                            f"import os; os.sched_setscheduler(0, os.SCHED_FIFO, os.sched_param({args.rt_prio}))"],
                           capture_output=True, text=True)
        if p.returncode != 0:
            raise SystemExit(f"--rt-prio {args.rt_prio} needs RLIMIT_RTPRIO or CAP_SYS_NICE: "
                             f"{p.stderr.strip().splitlines()[-1]}")
    run_id = dt.datetime.now().strftime("%Y%m%d-%H%M%S") + ("-quick" if args.quick else "")
    out = Path(args.out) if args.out else ROOT / "results" / run_id
    out.mkdir(parents=True, exist_ok=False)
    manifest = environment(args, scenario_file, cpus, topo_map)
    manifest.update(run_id=run_id, impls=impls, repeat=args.repeat, quick=args.quick,
                    selected=selected)
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n")
    code_metrics = collect_code_metrics("x86", BENCH_IMPLS)
    (out / "code_metrics.json").write_text(json.dumps(code_metrics, indent=2, ensure_ascii=False) + "\n")
    port, failures = args.base_port, 0
    qos = hold_cpu_latency(args.max_cstate_latency_us)
    with (out / "raw.jsonl").open("w") as raw:
        for name in selected:
            for case in expand(name, specs[name], args.quick):
                for rep in range(args.repeat):
                    # Rotate implementation order per repeat to spread drift.
                    order = impls[rep % len(impls):] + impls[:rep % len(impls)]
                    for impl in order:
                        port = pick_port_pair(port, args.base_port)
                        label = (f"{name} {impl:<9} size={case['size']:<5} "
                                 f"win={case['window']:<3} rate={case['rate']:<6} rep={rep}")
                        try:
                            result = run_case(bindir, impl, case, port, cpus, args.rt_prio)
                        except (RuntimeError, subprocess.TimeoutExpired, json.JSONDecodeError) as e:
                            result = {"error": str(e)[-2000:]}
                        record = {"case": case, "impl": impl, "repeat": rep, **result}
                        raw.write(json.dumps(record) + "\n")
                        raw.flush()
                        ok = "error" not in result and result["client"].get("ok") and \
                            result["server"].get("ok")
                        failures += not ok
                        print(f"{'ok ' if ok else 'ERR'} {label} {headline(record)}", flush=True)
    if qos is not None:
        os.close(qos)
    write_summary(out, code_metrics)
    print(f"\nresults: {out}\nsummary: {out / 'summary.md'}")
    return 1 if failures else 0


def hold_cpu_latency(us: int | None) -> int | None:
    """Kernel PM QoS: while the fd stays open, idle states slower than `us`
    microseconds are not entered. Closing the fd restores the default."""
    if us is None:
        return None
    try:
        fd = os.open("/dev/cpu_dma_latency", os.O_WRONLY)
    except OSError as error:
        raise SystemExit(f"--max-cstate-latency-us needs write access to /dev/cpu_dma_latency: {error}")
    os.write(fd, int(us).to_bytes(4, sys.byteorder, signed=True))
    return fd


def headline(rec: dict) -> str:
    if "error" in rec:
        return rec["error"].splitlines()[0][:120] if rec["error"] else "error"
    c = rec["client"]
    if rec["case"]["kind"] == "telemetry":
        return (f"recv={c['received']}/{c['expected']} p50={c['lat_us']['p50']:.1f}us "
                f"p99={c['lat_us']['p99']:.1f}us")
    return f"p50={c['lat_us']['p50']:.1f}us p99={c['lat_us']['p99']:.1f}us {c['ops_per_s']:.0f} op/s"


# --------------------------------------------------------------- report -----
def med(values: list[float]) -> float:
    return statistics.median(values) if values else float("nan")


def fmt(v: float, digits: int = 1) -> str:
    return "—" if v != v else f"{v:,.{digits}f}"


def server_cpu_per_op(rec: dict) -> float:
    s, case = rec["server"], rec["case"]
    ops = case["count"] + case["warmup"]
    return (s["cpu_user_s"] + s["cpu_sys_s"]) * 1e6 / ops if ops else float("nan")


def write_summary(out: Path, code_metrics: dict | None = None) -> None:
    manifest = json.loads((out / "manifest.json").read_text())
    records = [json.loads(l) for l in (out / "raw.jsonl").read_text().splitlines() if l.strip()]
    specs = tomllib.loads((ROOT / manifest["scenarios"]["file"]).read_text())
    cinfo = manifest["cpus"]
    def fmt_cpu(role: str) -> str:
        cid = cinfo.get(role)
        info = cinfo.get(f"{role}_info")
        if cid is None:
            return "未绑定"
        if info and info.get("max_mhz"):
            return f"CPU {cid}（core {info['core']}，L3 `{info['l3']}`，{info['max_mhz']:.0f} MHz）"
        return f"CPU {cid}"
    sched = f"SCHED_FIFO prio={manifest['rt_prio']}" if manifest.get("rt_prio") else "SCHED_OTHER"
    cstate = manifest.get("max_cstate_latency_us")
    cstate_str = f"{cstate} µs" if cstate is not None else "未限制"
    lines = [f"# wirelink-bench {manifest['run_id']}", "",
             f"- 主机：{manifest['host']['cpu']}，内核 {manifest['host']['kernel']}，"
             f"governor `{manifest['host']['governor']}`，EPP `{manifest.get('epp')}`，"
             f"C-state 延迟上限 {cstate_str}，调度 `{sched}`",
             f"- 编译器：{manifest['compiler']}（{manifest['build_type']}）",
             f"- 绑核：server/publisher → {fmt_cpu('server')}，"
             f"client/subscriber → {fmt_cpu('client')}",
             f"- 每个 case 重复 {manifest['repeat']} 次，表中为各次的**中位数**；"
             f"各库均使用各自推荐/惯用传输（本机 loopback）",
             "- 版本：" + "，".join(
                 f"{k} `{(v.get('rev') or '?')[:10]}`{'(dirty)' if v.get('dirty') else ''}"
                 for k, v in manifest["deps"].items()),
             ""]
    lines += ["| 实现 | 分组 | 传输 | 协议与语义口径 |", "|---|---|---|---|"]
    for impl in manifest["impls"]:
        tr, note = IMPL_META.get(impl, ("—", "—"))
        lines.append(f"| `{impl}` | {IMPL_GROUP.get(impl, '—')} | {tr} | {note} |")
    lines.append("")
    lines += comparison_lines(IMPL_GROUP, manifest["impls"], records)
    if code_metrics is not None:
        lines += ["## S12 接入代码量（SLOC）", "", format_code_metrics_md(code_metrics), ""]
    groups: dict[tuple, dict[str, list[dict]]] = {}
    for rec in records:
        c = rec["case"]
        key = (c["scenario"], c["size"], c["window"], c["rate"])
        groups.setdefault(key, {}).setdefault(rec["impl"], []).append(rec)
    impls = manifest["impls"]
    for name in manifest["selected"]:
        spec = specs[name]
        keys = [k for k in groups if k[0] == name]
        if not keys:
            continue
        lines += [f"## {spec.get('title', name)}", ""]
        telemetry = spec["kind"] == "telemetry"
        if telemetry:
            lines += ["| size B | rate Hz | impl | 分组 | 丢失 % | 接收速率 /s | 单向 p50 µs | p99 µs | "
                      "p99.9 µs | 发端背压次数 | 发端 CPU µs/条 | 收端 CPU µs/条 |",
                      "|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
        else:
            lines += ["| size B | window | impl | 分组 | RTT p50 µs | p99 µs | p99.9 µs | ops/s | "
                      "实际在途 | client CPU µs/op | server CPU µs/op | p50 / floor |",
                      "|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for key in sorted(keys, key=lambda k: (k[1], k[2], k[3] or 10**9)):
            per_impl = groups[key]
            floor = med([r["client"]["lat_us"]["p50"] for r in per_impl.get(FLOOR, [])
                         if "error" not in r])
            for impl in impls:
                runs = [r for r in per_impl.get(impl, []) if "error" not in r]
                bad = len(per_impl.get(impl, [])) - len(runs) + sum(
                    1 for r in runs if not (r["client"].get("ok") and r["server"].get("ok")))
                mark = f" ⚠{bad}" if bad else ""
                label = f"{impl}{mark} | {IMPL_GROUP.get(impl, '—')}"
                if not runs:
                    lines.append(f"| {key[1]} | {key[3] if telemetry else key[2]} | {label} |"
                                 + " — |" * 8)
                    continue
                cl = [r["client"] for r in runs]
                lat = lambda q: med([c["lat_us"][q] for c in cl])
                if telemetry:
                    lost = med([100.0 * c["lost"] / c["expected"] for c in cl])
                    lines.append(
                        f"| {key[1]} | {key[3] or 'max'} | {label} | {fmt(lost, 2)} | "
                        f"{fmt(med([c['recv_rate'] for c in cl]), 0)} | {fmt(lat('p50'))} | "
                        f"{fmt(lat('p99'))} | {fmt(lat('p999'))} | "
                        f"{fmt(med([r['server']['would_block'] for r in runs]), 0)} | "
                        f"{fmt(med([r['server']['cpu_us_per_op'] for r in runs]), 2)} | "
                        f"{fmt(med([c['cpu_us_per_op'] for c in cl]), 2)} |")
                else:
                    p50 = lat("p50")
                    lines.append(
                        f"| {key[1]} | {key[2]} | {label} | {fmt(p50)} | {fmt(lat('p99'))} | "
                        f"{fmt(lat('p999'))} | {fmt(med([c['ops_per_s'] for c in cl]), 0)} | "
                        f"{fmt(med([c['max_inflight'] for c in cl]), 0)} | "
                        f"{fmt(med([c['cpu_us_per_op'] for c in cl]), 2)} | "
                        f"{fmt(med([server_cpu_per_op(r) for r in runs]), 2)} | "
                        f"{fmt(p50 / floor, 2) if floor == floor and floor else '—'}× |")
        lines.append("")
    lines += ["> 单向延迟 = 收端 `CLOCK_MONOTONIC` − 样本内发送时间戳，仅在同一主机上有意义。"
              "⚠N 表示 N 次运行出错或校验失败，详见 raw.jsonl。", ""]
    (out / "summary.md").write_text("\n".join(lines))


def cmd_report(args: argparse.Namespace) -> int:
    run_dir = Path(args.dir)
    path = run_dir / "code_metrics.json"
    code_metrics = (json.loads(path.read_text()) if path.exists() else
                    collect_code_metrics("x86", BENCH_IMPLS))
    write_summary(run_dir, code_metrics)
    print(run_dir / "summary.md")
    return 0


def cmd_cpus(_args: argparse.Namespace) -> int:
    topo = cpu_topology()
    s, c = pick_default_cpus(topo)
    print(f"{'CPU':>3}  {'PKG':>3}  {'CORE':>4}  {'MAX_MHZ':>7}  {'SIBLINGS':<10}  L3_GROUP")
    for info in topo:
        mhz = f"{info['max_mhz']:.0f}" if info["max_mhz"] else "—"
        tag = " <- default server" if info["cpu"] == s else (" <- default client" if info["cpu"] == c else "")
        print(f"{info['cpu']:>3}  {info['pkg']:>3}  {info['core']:>4}  {mhz:>7}  "
              f"{info['siblings']:<10}  {info['l3']}{tag}")
    return 0


# ----------------------------------------------------------------- main -----
def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    add_codeloc_parser(sub, "x86")
    f = sub.add_parser("fetch", help="clone host deps (deps/*) at manifest revisions, build WLC")
    f.add_argument("--only", help="comma-separated project names to fetch (e.g. libcsp,zenoh-pico,erpc)")
    f.set_defaults(fn=cmd_fetch)
    b = sub.add_parser("build", help="configure + build host executables")
    b.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    b.add_argument("--wirelink", help="Wirelink source tree (default deps/wirelink or ../wirelink)")
    b.add_argument("--wlc", help="WLC executable matching the Wirelink source tree")
    b.set_defaults(fn=cmd_build)
    r = sub.add_parser("run", help="run scenarios and write results/<run-id>/")
    r.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    r.add_argument("--scenarios-file", default=str(ROOT / "scenarios" / "x86.toml"))
    r.add_argument("--scenarios", help="comma list, e.g. s1,s3 (prefix match)")
    r.add_argument("--impls", help=f"comma list (default {','.join(IMPLS)})")
    r.add_argument("--repeat", type=int, default=3)
    r.add_argument("--quick", action="store_true", help="10x smaller counts (smoke)")
    r.add_argument("--server-cpu", type=int, default=None,
                   help="CPU id for server/publisher (default: auto same-L3 pair; -1 disables)")
    r.add_argument("--client-cpu", type=int, default=None,
                   help="CPU id for client/subscriber (default: auto same-L3 pair; -1 disables)")
    r.add_argument("--rt-prio", type=int, default=None, metavar="1..99",
                   help="run server/client under Linux SCHED_FIFO at this priority")
    r.add_argument("--base-port", type=int, default=27000)
    r.add_argument("--max-cstate-latency-us", type=int, metavar="US",
                   help="hold /dev/cpu_dma_latency during the run (0 = no deep C-states)")
    r.add_argument("--out", help="output directory (default results/<run-id>)")
    r.set_defaults(fn=cmd_run)
    p = sub.add_parser("report", help="rebuild summary.md from raw.jsonl")
    p.add_argument("dir")
    p.set_defaults(fn=cmd_report)
    t = sub.add_parser("cpus", help="show Linux CPU topology and auto-selected pair")
    t.set_defaults(fn=cmd_cpus)
    args = ap.parse_args()
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
