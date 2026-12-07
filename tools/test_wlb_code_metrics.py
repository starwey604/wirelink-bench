# SPDX-License-Identifier: Apache-2.0
"""Run with python3 -m unittest discover -s tools."""
import tempfile
import unittest
from pathlib import Path
from textwrap import dedent

import wlb_code_metrics as metrics


class CodeMetricsTest(unittest.TestCase):
    def fixture(self, filename, text):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / filename
        path.write_text(dedent(text).lstrip("\n"))
        return path

    def test_role_union_inside_opaque_conditions(self):
        path = self.fixture("impl.c", r"""
            #ifdef __cplusplus
            const char *url = "http://host/\"/*literal*/"; // comment
            #else
            char quote = '\''; /* comment
                still a comment */
            #endif
            #if DT_HAS_ALIAS(bench_uart)
            #if (defined(CONFIG_WLB_FW_ROLE_SERVER) && 2) || \
                !defined(CONFIG_WLB_FW_TRANSPORT_USB)
              server_or_uart();
            #elif CONFIG_WLB_FW_USB_CDC
              cdc_client();
            #else
              bulk_client();
              bulk_only();
            #endif
            #else
              no_alias();
            #endif
            #ifndef CONFIG_WLB_FW_IMPL_WIRELINK_DMA
              no_dma();
            #endif
        """)
        server = {metrics.FW + "ROLE_SERVER": True, metrics.FW + "TRANSPORT_USB": True}
        client = {metrics.FW + "TRANSPORT_USB": True}
        # Five opaque __cplusplus lines, four DT lines, one non-DMA line,
        # then either one server line or two bulk client lines.
        self.assertEqual(metrics.count_c_sloc(path, [server]), 11)
        self.assertEqual(metrics.count_c_sloc(path, [client]), 12)
        self.assertEqual(metrics.count_c_sloc(path, [server, client]), 13)
        cdc = {**client, metrics.FW + "USB_CDC": True}
        self.assertEqual(metrics.count_c_sloc(path, [server, cdc]), 12)

    def test_known_selector_constrains_an_opaque_condition(self):
        path = self.fixture("mixed.c", """
            #if CONFIG_WLB_FW_ROLE_SERVER && DT_HAS_ALIAS(bench_uart)
              conditional_server();
            #else
              fallback();
            #endif
        """)
        self.assertEqual(metrics.count_c_sloc(path, [{}]), 1)
        self.assertEqual(metrics.count_c_sloc(path, [{metrics.FW + "ROLE_SERVER": True}]), 5)

    def test_only_harness_kconfig_assignments_are_excluded(self):
        path = self.fixture("usb.conf", """
            # comment
            CONFIG_WLB_FW_IMPL_RAW_CDC=y
            CONFIG_WIRELINK=n # workspace override
            CONFIG_WIRELINK_ZEPHYR_USB_BULK_DEVICE=n
            CONFIG_SAMPLE_USBD_PRODUCT="sample#1" # product
            CONFIG_WLB_FW_RX_FIFO_SIZE=123
        """)
        self.assertEqual(metrics.config_sloc(path), 3)
        self.assertIn('"sample#1"', metrics.source_lines(path)[4])

    def test_host_cmake_multiline_target_ownership(self):
        path = self.fixture("CMakeLists.txt", """
            add_library(wlb_usb_host STATIC a.c)
            target_include_directories(wlb_usb_host PUBLIC .)
            if(TARGET Wirelink::usb)
              wlb_executable(usb_wirelink_bulk_client
                client.cpp)
              wirelink_target_schema(usb_wirelink_bulk_client schema/bench.wl NODE client TRANSPORT usb_bulk)
            endif()
            wlb_executable(usb_raw_bulk_client raw.c)
            target_link_libraries(usb_raw_bulk_client
              PRIVATE wlb_usb_host)
        """)
        self.assertEqual(metrics.host_cmake(path, "usb_wirelink_bulk_client"), 3)
        self.assertEqual(metrics.host_cmake(path, "usb_raw_bulk_client"), 5)

    def test_usb_bootstrap_excludes_other_transport_blocks(self):
        path = self.fixture("main.c", """
            #if defined(CONFIG_WLB_FW_TRANSPORT_USB)
            shared_test_loop();
            #endif
            #if defined(CONFIG_WLB_FW_WIRELINK_USB_DEVICE)
            #include "native.h"
            #elif defined(CONFIG_WLB_FW_TRANSPORT_USB)
            #include "sample.h"
            static void cb(void);
            #endif
            int main(void) {
            #if defined(CONFIG_WLB_FW_WIRELINK_USB_DEVICE)
              init_native();
            #elif defined(CONFIG_WLB_FW_TRANSPORT_USB)
              init_sample(cb);
            #endif
              return run_tests();
            }
        """)
        env = {metrics.FW + "TRANSPORT_USB": True}
        self.assertEqual(metrics.usb_bootstrap(path, [env]), 3)
        env[metrics.FW + "WIRELINK_USB_DEVICE"] = True
        self.assertEqual(metrics.usb_bootstrap(path, [env]), 2)

    def test_firmware_cmake_scopes_and_role_union(self):
        path = self.fixture("CMakeLists.txt", """
            project(shared)
            if(CONFIG_WLB_FW_IMPL_ERPC OR CONFIG_WLB_FW_IMPL_ERPC_CDC OR CONFIG_CPP)
              project(cxx)
            else()
              project(c)
            endif()
            if(CONFIG_WLB_FW_TRANSPORT_USB AND NOT CONFIG_WLB_FW_WIRELINK_USB_DEVICE)
              include(sample_usbd)
            endif()
            if(CONFIG_WLB_FW_IMPL_EMPTY)
              add_library(empty)
            elseif(CONFIG_WLB_FW_IMPL_ERPC)
              if(NOT DEFINED GENERATOR)
                set(GENERATOR default)
              endif()
              if(CONFIG_WLB_FW_ROLE_SERVER)
                target_sources(app PRIVATE server.cpp)
              else()
                target_sources(app PRIVATE client.cpp)
              endif()
            endif()
        """)
        env = {metrics.FW + "IMPL_EMPTY": False, metrics.FW + "IMPL_ERPC": True,
               metrics.FW + "IMPL_ERPC_CDC": False, "CONFIG_CPP": True,
               metrics.FW + "WIRELINK_USB_DEVICE": False, metrics.FW + "TRANSPORT_USB": False}
        roles = [{**env, metrics.FW + "ROLE_SERVER": r} for r in (True, False)]
        self.assertEqual(metrics.firmware_cmake(path, roles), 6)
        self.assertEqual(metrics.firmware_cmake(path, [{**roles[0], metrics.FW + "TRANSPORT_USB": True}]), 6)

    def test_session_sources_and_active_branches(self):
        for suite, plain, session in [
            ("x86", "wirelink", "wirelink_session"),
            ("usb", "wirelink_usb_bulk", "wirelink_usb_bulk_session"),
            ("usb", "libcsp_cdc", "libcsp_rdp_cdc"),
            ("x86", "libcsp", "libcsp_rdp"),
        ]:
            with self.subTest(session=session):
                def files(impl):
                    return {f["path"]: f["sloc"] for f in metrics.metric_row(suite, impl, "esp32s3")["files"]}
                a, b = files(plain), files(session)
                if plain.startswith("wirelink"):
                    self.assertIn("schema/bench_session.wl", b)
                    self.assertNotIn("schema/bench.wl", b)
                    self.assertIn("impls/wirelink/wl_poll.h", b)
                    self.assertIn("impls/wirelink_session/session_poll.h", b)
                else:
                    self.assertIn("impls/common/csp_rdp_server.h", b)
                    self.assertIn("impls/libcsp_rdp/client_loop.h", b)
                    self.assertNotIn("impls/common/csp_rdp_server.h", a)
                if plain == "wirelink_usb_bulk":
                    for src in ("firmware/src/impl_wirelink_usb_bulk.c", "impls/usb/wirelink_bulk_client.cpp"):
                        self.assertGreater(b[src], a[src])
                    self.assertEqual(a["firmware/src/main.c"], b["firmware/src/main.c"])

    def test_uart_session_breakdown(self):
        self.assertEqual(metrics.SUITES["uart"], tuple(metrics.UART_GROUP))
        data = metrics.collect_code_metrics("uart")
        files = {row["impl"]: {f["path"]: f["sloc"] for f in row["files"]} for row in data["rows"]}
        table = metrics.format_code_metrics_md(data)
        self.assertIn("| 实现 | 分组 |", table)
        for impl, group in metrics.UART_GROUP.items():
            self.assertIn(f"| `{impl}` | {group} |", table)
        for base in ("wirelink_irq", "wirelink_dma"):
            a, b = files[base], files[base + "_session"]
            self.assertIn("schema/bench.wl", a)
            self.assertIn("schema/bench_session.wl", b)
            self.assertNotIn("schema/bench.wl", b)
            self.assertGreater(b["firmware/src/impl_wirelink.c"], a["firmware/src/impl_wirelink.c"])
            self.assertIn(f"firmware/conf/{base}_session.conf", b)
        rdp = files["libcsp_rdp"]
        self.assertGreater(rdp["firmware/conf/libcsp_rdp.conf"], 0)
        self.assertIn("impls/common/csp_rdp_server.h", rdp)
        self.assertNotIn("impls/common/csp_rdp_server.h", files["libcsp"])
        self.assertNotIn("impls/libcsp_rdp/client_loop.h", rdp)  # POSIX host only
        csp = "firmware/src/impl_libcsp.c"
        usb_rdp = metrics.metric_row("usb", "libcsp_rdp_cdc", "esp32s3")
        server_only = next(f["sloc"] for f in usb_rdp["files"] if f["path"] == csp)
        self.assertGreater(rdp[csp], server_only)

    def test_file_breakdown_and_board_selection(self):
        data = metrics.collect_code_metrics("all", board="mcxn947")
        for suite in data["suites"]:
            for row in suite["rows"]:
                with self.subTest(suite=suite["suite"], impl=row["impl"]):
                    files = row["files"]
                    self.assertEqual(len({f["path"] for f in files}), len(files))
                    for col, count in row["counts"].items():
                        self.assertEqual(count, sum(f["sloc"] for f in files if f["category"] == col))
                    self.assertEqual(row["total"], sum(f["sloc"] for f in files))
                    overlays = {f["path"] for f in files if f["path"].endswith(".overlay")}
                    if suite["suite"] == "usb":
                        kind = "cdc" if row["impl"].endswith("_cdc") else "bulk"
                        expected = {f"firmware/overlays/mcxn947_usb_{kind}.overlay"}
                        if row["impl"] in ("wirelink_usb_bulk", "wirelink_usb_bulk_session"):
                            expected.add("firmware/overlays/wirelink_usb_bulk.overlay")
                        self.assertEqual(overlays, expected)
                    elif suite["suite"] == "uart":
                        base = row["impl"].removesuffix("_session")
                        expected = {"wirelink_irq": "uart_irq", "wirelink_dma": "uart_dma"}.get(base)
                        self.assertEqual(overlays, {f"firmware/overlays/{expected}.overlay"} if expected else set())


if __name__ == "__main__":
    unittest.main()
