#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""wirelink-bench orchestrator: fetch / build / run / report.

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
import statistics
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD = ROOT / "build" / "host"
IMPLS = ["raw_udp", "nanopb", "wirelink"]  # raw_udp first: it is the floor
FLOOR = "raw_udp"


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
    for p in manifest_projects():
        path = p.get("path", "")
        if not path.startswith("deps/") or p.get("remote") != "github":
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
    if (wlc / "Cargo.toml").exists():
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
    if not (args.build / "CMakeCache.txt").exists() or args.wirelink:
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


def pinned(cpu: int | None):
    if cpu is None:
        return None
    return lambda: os.sched_setaffinity(0, {cpu})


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


def run_case(bindir: Path, impl: str, case: dict, port: int, cpus: tuple) -> dict:
    srv = [str(bindir / f"{impl}_server")] + wlb_args(case, port, port + 1)
    cli = [str(bindir / f"{impl}_client")] + wlb_args(case, port + 1, port)
    budget = 60 + case["count"] / 1000
    popen = dict(stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if case["kind"] == "telemetry":
        # Subscriber (host) first, then the publisher (device) runs to completion.
        sub = subprocess.Popen(cli, preexec_fn=pinned(cpus[1]), **popen)
        wait_ready(sub, 5)
        pub = subprocess.run(srv, preexec_fn=pinned(cpus[0]), timeout=budget, **popen)
        sub_out, sub_err = sub.communicate(timeout=budget)
        return {"server": last_json(pub.stdout), "client": last_json(sub_out),
                "exit": [pub.returncode, sub.returncode],
                "stderr": (pub.stderr + sub_err)[-2000:]}
    server = subprocess.Popen(srv, preexec_fn=pinned(cpus[0]), **popen)
    try:
        wait_ready(server, 5)
        client = subprocess.run(cli, preexec_fn=pinned(cpus[1]), timeout=budget, **popen)
    finally:
        server.send_signal(signal.SIGINT)
    srv_out, srv_err = server.communicate(timeout=10)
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


def environment(args: argparse.Namespace, scenario_file: Path) -> dict:
    cache = cmake_cache(args.build)
    cpu_model = next((l.split(":", 1)[1].strip() for l in
                      Path("/proc/cpuinfo").read_text().splitlines()
                      if l.startswith("model name")), platform.processor())
    gov = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    deps = {}
    for name, key in (("wirelink", "WLB_WIRELINK_DIR"), ("nanopb", "WLB_NANOPB_DIR")):
        if key in cache:
            deps[name] = {"path": cache[key], "rev": git_rev(Path(cache[key])),
                          "dirty": git_dirty(Path(cache[key]))}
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
        "cpus": {"server": args.server_cpu, "client": args.client_cpu},
        "max_cstate_latency_us": args.max_cstate_latency_us,
        "epp": read_text("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference"),
    }


def cmd_run(args: argparse.Namespace) -> int:
    scenario_file = Path(args.scenarios_file).resolve()
    specs = tomllib.loads(scenario_file.read_text())
    selected = [s for s in specs if not args.scenarios or
                any(s == k or s.startswith(k + "_") for k in args.scenarios.split(","))]
    impls = args.impls.split(",") if args.impls else IMPLS
    bindir = args.build / "bin"
    missing = [i for i in impls for r in ("server", "client") if not (bindir / f"{i}_{r}").exists()]
    if missing:
        print(f"missing executables in {bindir}: {missing}; run `tools/wlb.py build`")
        return 2
    run_id = dt.datetime.now().strftime("%Y%m%d-%H%M%S") + ("-quick" if args.quick else "")
    out = Path(args.out) if args.out else ROOT / "results" / run_id
    out.mkdir(parents=True, exist_ok=False)
    manifest = environment(args, scenario_file)
    manifest.update(run_id=run_id, impls=impls, repeat=args.repeat, quick=args.quick,
                    selected=selected)
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n")
    cpus = (args.server_cpu, args.client_cpu)
    port, failures = args.base_port, 0
    qos = hold_cpu_latency(args.max_cstate_latency_us)
    with (out / "raw.jsonl").open("w") as raw:
        for name in selected:
            for case in expand(name, specs[name], args.quick):
                for rep in range(args.repeat):
                    # Rotate implementation order per repeat to spread drift.
                    order = impls[rep % len(impls):] + impls[:rep % len(impls)]
                    for impl in order:
                        port = args.base_port + (port - args.base_port + 2) % 2000
                        label = (f"{name} {impl:<9} size={case['size']:<5} "
                                 f"win={case['window']:<3} rate={case['rate']:<6} rep={rep}")
                        try:
                            result = run_case(bindir, impl, case, port, cpus)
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
    write_summary(out)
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


def write_summary(out: Path) -> None:
    manifest = json.loads((out / "manifest.json").read_text())
    records = [json.loads(l) for l in (out / "raw.jsonl").read_text().splitlines() if l.strip()]
    specs = tomllib.loads((ROOT / manifest["scenarios"]["file"]).read_text())
    lines = [f"# wirelink-bench {manifest['run_id']}", "",
             f"- 主机：{manifest['host']['cpu']}，内核 {manifest['host']['kernel']}，"
             f"governor `{manifest['host']['governor']}`，EPP `{manifest.get('epp')}`，"
             f"C-state 延迟上限 {manifest.get('max_cstate_latency_us', '未限制')} µs",
             f"- 编译器：{manifest['compiler']}（{manifest['build_type']}）",
             f"- 绑核：server/publisher → CPU {manifest['cpus']['server']}，"
             f"client/subscriber → CPU {manifest['cpus']['client']}",
             f"- 每个 case 重复 {manifest['repeat']} 次，表中为各次的**中位数**；"
             f"传输：本机 UDP loopback（各库惯用传输）",
             "- 版本：" + "，".join(
                 f"{k} `{(v.get('rev') or '?')[:10]}`{'(dirty)' if v.get('dirty') else ''}"
                 for k, v in manifest["deps"].items()),
             ""]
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
            lines += ["| size B | rate Hz | impl | 丢失 % | 接收速率 /s | 单向 p50 µs | p99 µs | "
                      "p99.9 µs | 发端背压次数 | 发端 CPU µs/条 | 收端 CPU µs/条 |",
                      "|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
        else:
            lines += ["| size B | window | impl | RTT p50 µs | p99 µs | p99.9 µs | ops/s | "
                      "实际在途 | client CPU µs/op | server CPU µs/op | p50 / floor |",
                      "|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for key in sorted(keys, key=lambda k: (k[1], k[2], k[3] or 10**9)):
            per_impl = groups[key]
            floor = med([r["client"]["lat_us"]["p50"] for r in per_impl.get(FLOOR, [])
                         if "error" not in r])
            for impl in impls:
                runs = [r for r in per_impl.get(impl, []) if "error" not in r]
                bad = len(per_impl.get(impl, [])) - len(runs) + sum(
                    1 for r in runs if not (r["client"].get("ok") and r["server"].get("ok")))
                mark = f" ⚠{bad}" if bad else ""
                if not runs:
                    lines.append(f"| {key[1]} | {key[3] if telemetry else key[2]} | {impl}{mark} |"
                                 + " — |" * 8)
                    continue
                cl = [r["client"] for r in runs]
                lat = lambda q: med([c["lat_us"][q] for c in cl])
                if telemetry:
                    lost = med([100.0 * c["lost"] / c["expected"] for c in cl])
                    lines.append(
                        f"| {key[1]} | {key[3] or 'max'} | {impl}{mark} | {fmt(lost, 2)} | "
                        f"{fmt(med([c['recv_rate'] for c in cl]), 0)} | {fmt(lat('p50'))} | "
                        f"{fmt(lat('p99'))} | {fmt(lat('p999'))} | "
                        f"{fmt(med([r['server']['would_block'] for r in runs]), 0)} | "
                        f"{fmt(med([r['server']['cpu_us_per_op'] for r in runs]), 2)} | "
                        f"{fmt(med([c['cpu_us_per_op'] for c in cl]), 2)} |")
                else:
                    p50 = lat("p50")
                    lines.append(
                        f"| {key[1]} | {key[2]} | {impl}{mark} | {fmt(p50)} | {fmt(lat('p99'))} | "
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
    write_summary(Path(args.dir))
    print(Path(args.dir) / "summary.md")
    return 0


# ----------------------------------------------------------------- main -----
def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    f = sub.add_parser("fetch", help="clone host deps (deps/*) at manifest revisions, build WLC")
    f.set_defaults(fn=cmd_fetch)
    b = sub.add_parser("build", help="configure + build host executables")
    b.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    b.add_argument("--wirelink", help="Wirelink source tree (default deps/wirelink or ../wirelink)")
    b.set_defaults(fn=cmd_build)
    r = sub.add_parser("run", help="run scenarios and write results/<run-id>/")
    r.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    r.add_argument("--scenarios-file", default=str(ROOT / "scenarios" / "x86.toml"))
    r.add_argument("--scenarios", help="comma list, e.g. s1,s3 (prefix match)")
    r.add_argument("--impls", help=f"comma list (default {','.join(IMPLS)})")
    r.add_argument("--repeat", type=int, default=3)
    r.add_argument("--quick", action="store_true", help="10x smaller counts (smoke)")
    ncpu = os.cpu_count() or 1
    r.add_argument("--server-cpu", type=int, default=2 if ncpu >= 6 else None)
    r.add_argument("--client-cpu", type=int, default=4 if ncpu >= 6 else None)
    r.add_argument("--base-port", type=int, default=47000)
    r.add_argument("--max-cstate-latency-us", type=int, metavar="US",
                   help="hold /dev/cpu_dma_latency during the run (0 = no deep C-states)")
    r.add_argument("--out", help="output directory (default results/<run-id>)")
    r.set_defaults(fn=cmd_run)
    p = sub.add_parser("report", help="rebuild summary.md from raw.jsonl")
    p.add_argument("dir")
    p.set_defaults(fn=cmd_report)
    args = ap.parse_args()
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
