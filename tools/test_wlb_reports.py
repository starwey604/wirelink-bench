# SPDX-License-Identifier: Apache-2.0
import tempfile
import unittest
from pathlib import Path

import wlb_esp32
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

    def test_uart_groups_and_fault_matrix(self):
        plain = ["raw_uart", "nanopb_cobs", "libcsp", "erpc", "wirelink_irq", "wirelink_dma"]
        session = ["wirelink_irq_session", "wirelink_dma_session", "libcsp_rdp"]
        self.assertEqual(wlb_groups.UART_GROUP, {**dict.fromkeys(plain, wlb_groups.STATELESS),
                                                **dict.fromkeys(session, wlb_groups.SESSION)})
        self.assertEqual(wlb_esp32.ALL_IMPLS, ["empty", *plain, *session])
        cases = [dict(kind=k) for k in ("mixed", "rpc", "echo", "telemetry", "flip", "drop", "insert")]
        for im in plain + session:
            self.assertEqual(wlb_esp32.cases_for_impl(im, cases), cases[:4] if im == "libcsp_rdp" else cases)

    def test_uart_s1_pairs_by_baud(self):
        for plain, session in [("wirelink_irq", "wirelink_irq_session"),
                               ("wirelink_dma", "wirelink_dma_session"), ("libcsp", "libcsp_rdp")]:
            with self.subTest(session=session):
                records = [
                    dict(impl=im, rep=0, case=dict(scenario_id="s1_rpc_latency", window=1, size=16,
                                                   count=10, warmup=1, baud=baud),
                         server={"ok": True}, client={"ok": True, "lat_us": {"p50": p50 + offset}})
                    for baud, p50 in [(3000000, 10), (921600, 30)]
                    for im, offset in [(plain, 0), (session, 5)]
                ]

                def compare(rows):
                    return [line for line in wlb_groups.comparison_lines(wlb_groups.UART_GROUP,
                                                                         [plain, session], rows)
                            if line.startswith("- S1")]
                low = f"`{plain}` 30.0 µs → `{session}` 35.0 µs（1 轮配对）。"
                high = f"`{plain}` 10.0 µs → `{session}` 15.0 µs（1 轮配对）。"
                self.assertEqual(compare(records), ["- S1 Add RTT p50 (921600 bps)：" + low,
                                                    "- S1 Add RTT p50 (3000000 bps)：" + high])
                self.assertEqual(compare(records[:2]), ["- S1 Add RTT p50：" + high])
                self.assertEqual(compare([records[0], records[3]]), [])

    def workload_fixture(self, impls, board):
        manifest = dict(impls=impls, timestamp="", board=board, board_profile=board,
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
        return manifest, records

    def test_usb_group_labels_for_every_workload(self):
        impls = ["wirelink_usb_bulk", "wirelink_usb_bulk_session"]
        manifest, records = self.workload_fixture(impls, "mcxn947")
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

    def test_uart_summary_groups_and_s8_scope(self):
        impls = ["wirelink_irq", "wirelink_irq_session", "libcsp_rdp"]
        manifest, records = self.workload_fixture(impls, "esp32s3")
        for r in records:
            r["case"]["baud"] = 921600
        footprint = dict.fromkeys(["empty_server", "wirelink_irq_server", "wirelink_irq_session_client"],
                                  dict(rom_bytes=10, ram_bytes=5, flash_text=6, iram_text=2, dram_bss=3,
                                       heap_symbols=[]))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)

            def summary():
                wlb_esp32.write_summary(path, manifest, records, footprint)
                return (path / "summary.md").read_text()

            self.assertNotIn("ARQ", summary())
            for im in impls[:2]:
                records.append(dict(impl=im, rep=0,
                                    case=dict(scenario_id="s8_flip", title="S8", kind="flip", size=16,
                                              window=1, rate_hz=200, count=2, warmup=1, baud=921600,
                                              fault_stride=125),
                                    server=dict(ok=True, injected=1, exposed_bytes=125, sent=3,
                                                tx_us=[1, 5001, 10001], damaged_seq=[1]),
                                    client=dict(ok=True, corrupt=0, dup=0, ooo=0, receive_deadline=1,
                                                expected=3, valid_rx_us=[2, 0, 10002])))
            report = summary()
        self.assertIn("## 无状态 vs 有会话组对照摘要", report)
        self.assertIn("- S1 Add RTT p50：`wirelink_irq`", report)
        self.assertIn("total/rate + 750 ms", report)
        self.assertIn("ARQ", report)
        for label, group in [("empty_server", "基线"), ("wirelink_irq_server", "无状态"),
                             ("wirelink_irq_session_client", "有会话")]:
            self.assertIn(f"| `{label}` | {group} |", report)
        tables = [p for p in report.split("\n\n") if p.startswith("|")]
        self.assertEqual(len(tables), 7)  # S10, metadata, RPC, Echo, telemetry, mixed, fault
        for table in tables:
            header, *rows = table.splitlines()
            self.assertIn("| 分组 |", header)
            for row in rows:
                self.assertEqual(row.count("|"), header.count("|"))
        for im in impls:
            self.assertEqual(report.count(f"| `{im}` | {wlb_groups.UART_GROUP[im]} |"),
                             5 if im == "libcsp_rdp" else 6)
