# SPDX-License-Identifier: Apache-2.0
import tempfile
import unittest
from pathlib import Path

import wlb_groups
import wlb_usb


class ReportTest(unittest.TestCase):
    def test_compares_only_matching_successful_repeats(self):
        impls = ["wirelink", "wirelink_session"]
        case = dict(scenario="s1_rpc_latency", window=1, size=16, count=10, warmup=1)
        records = [
            dict(impl=im, repeat=n, case=case, server={"ok": True},
                 client={"ok": ok, "lat_us": {"p50": p50}})
            for im, n, ok, p50 in [(impls[0], 0, True, 4), (impls[1], 0, True, 5),
                                   (impls[0], 1, True, 100), (impls[1], 1, False, 0)]
        ]
        lines = wlb_groups.comparison_lines(wlb_groups.X86_GROUP, impls, records)
        self.assertIn("`wirelink` 4.0 µs → `wirelink_session` 5.0 µs（1 轮配对）", "\n".join(lines))
        self.assertEqual(wlb_groups.comparison_lines(wlb_groups.X86_GROUP, impls[:1], records), [])

    def test_usb_group_labels_for_every_workload(self):
        impls = ["wirelink_usb_bulk", "wirelink_usb_bulk_session"]
        manifest = dict(impls=impls, timestamp="", board="mcxn947", board_profile="mcxn947",
                        zephyr_rev="", wirelink_rev="", zephyr_dirty=False, wirelink_dirty=False,
                        repeat=1, scenario_file="test")
        records = []
        for im in impls:
            for sid, kind in [("s1_rpc_latency", "rpc"), ("s3", "echo"),
                              ("s4", "telemetry"), ("s6", "mixed")]:
                records.append(dict(
                    impl=im, rep=0,
                    case=dict(scenario_id=sid, title=sid, kind=kind, size=16, window=1,
                              rate_hz=0, count=10, warmup=0),
                    server=dict(ok=True, sent=10, cpu_us_per_op=2, samples_sent=0,
                                missed_slots=0, sample_rate=0),
                    client=dict(ok=True, expected=10, received=10, lost=0, dup=0, ops_per_s=10, recv_rate=10,
                                cpu_us_per_op=4, lat_us=dict(n=10, p50=4, p99=5, max=6),
                                samples_received=0, failed=0, timeouts=0)))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            wlb_usb.write_summary(path, manifest, records, {})
            report = (path / "summary.md").read_text()
        self.assertIn("## 无状态 vs 有会话组对照摘要", report)
        for table in (p for p in report.split("\n\n") if p.startswith("|")):
            header, *rows = table.splitlines()
            self.assertIn("| 分组 |", header)
            for row in rows:
                self.assertEqual(row.count("|"), header.count("|"))
        for im in impls:
            self.assertEqual(report.count(f"| `{im}` | {wlb_groups.USB_GROUP[im]} |"), 5)
