# SPDX-License-Identifier: Apache-2.0
"""Application/session semantics, independent of the underlying transport."""
import statistics

STATELESS, SESSION = "无状态", "有会话"
X86_GROUP = {
    "raw_udp": STATELESS, "nanopb": STATELESS, "wirelink": STATELESS,
    "libcsp": STATELESS, "erpc": STATELESS, "wirelink_session": SESSION,
    "libcsp_rdp": SESSION, "zenoh_pico": SESSION, "zmq": SESSION,
}
USB_GROUP = {
    "raw_usb_bulk": STATELESS, "wirelink_usb_bulk": STATELESS, "nanopb_usb_bulk": STATELESS,
    "raw_cdc": STATELESS, "nanopb_cdc": STATELESS, "libcsp_cdc": STATELESS, "erpc_cdc": STATELESS,
    "wirelink_usb_bulk_session": SESSION, "libcsp_rdp_cdc": SESSION,
}


def comparison_lines(groups, impls, records):
    members = {g: [im for im in impls if groups.get(im) == g] for g in (STATELESS, SESSION)}
    if not all(members.values()):
        return []
    lines = ["## 无状态 vs 有会话组对照摘要", ""]
    for g, names in members.items():
        lines.append(f"- {g}：" + "、".join(f"`{im}`" for im in names))
    lines.append("")
    # S1 isolates one outstanding Add after setup. Match repetitions rather
    # than averaging unrelated workloads or treating a failed run as zero.
    s1 = {}
    for r in records:
        c = r["case"]
        if (c.get("scenario", c.get("scenario_id")) != "s1_rpc_latency" or c["window"] != 1
                or not r.get("client", {}).get("ok") or not r.get("server", {}).get("ok")):
            continue
        key = (c.get("baud"), c["size"], c["count"], c["warmup"], r.get("rep", r.get("repeat")))
        s1.setdefault(r["impl"], {})[key] = r["client"]["lat_us"]["p50"]
    for base, session in (("wirelink", "wirelink_session"), ("libcsp", "libcsp_rdp"),
                          ("libcsp", "zenoh_pico"), ("wirelink_usb_bulk", "wirelink_usb_bulk_session"),
                          ("libcsp_cdc", "libcsp_rdp_cdc")):
        a, b = s1.get(base, {}), s1.get(session, {})
        keys = a.keys() & b.keys()
        if keys:
            before, after = (statistics.median(v[k] for k in keys) for v in (a, b))
            note = "；UDP 与 TCP 跨栈对照" if session == "zenoh_pico" else ""
            lines.append(f"- S1 Add RTT p50：`{base}` {before:.1f} µs → `{session}` {after:.1f} µs"
                         f"（{len(keys)} 轮配对{note}）。")
    return lines + [""]
