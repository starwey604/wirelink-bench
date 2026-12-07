# wirelink-bench

Wirelink 与同类通信库在常见应用场景下的**横向**性能对比。与主仓 `wirelink/benchmarks/`（只做自身回归）互补，独立成库、独立 west 工作区。

- 方案、候选库与场景矩阵：[docs/plan.md](docs/plan.md)
- 统一 schema 语义：[schema/README.md](schema/README.md)
- 场景参数：[scenarios/x86.toml](scenarios/x86.toml)

## 公平性口径

每个库使用**自己推荐的传输、分帧与可靠层**（idiomatic）。为让以后"同一管道"对比不翻倍维护成本，所有库共用同一个 harness（[wlb.h](harness/include/wlb/wlb.h)）：

- harness 负责：在途窗口、payload 生成与逐字节校验、计时、百分位、CPU 统计、JSON 报告；
- 每个库只写 `submit / poll / publish` 三个回调和自己的传输初始化（每侧约 60–100 行）。

x86、USB 和双板 UART 报告按**基准所用的协议会话**分为无状态和有会话两组，不按底层是否使用 TCP 分类。例如，eRPC 使用 TCP，但 RPC 层不管理对端会话。对比会话开销时，优先看同一传输、同一负载的一对实现：

| 传输 | 无状态 | 有会话 |
| --- | --- | --- |
| x86 UDP | `wirelink` / `libcsp` | `wirelink_session` / `libcsp_rdp` |
| ESP32-S3 双板 UART IRQ | `wirelink_irq` / `libcsp` | `wirelink_irq_session` / `libcsp_rdp` |
| ESP32-S3 双板 UART DMA | `wirelink_dma` | `wirelink_dma_session` |
| FRDM-MCXN947 / ESP32-S3 USB Bulk | `wirelink_usb_bulk` | `wirelink_usb_bulk_session` |
| FRDM-MCXN947 / ESP32-S3 USB CDC-ACM | `libcsp_cdc` | `libcsp_rdp_cdc` |

Wirelink 的会话租约为 500 ms；libcsp RDP 使用持久连接，关闭延迟 ACK，协议窗口在 x86 上为 24、USB 和 UART 上为 8。RPC 和 Echo 在建连后开始计时；遥测先启动订阅端，发布端建连后才发送第 0 条。USB 和 UART 混流的 Add 和 Sample 共用同一条会话 / RDP 连接。x86 的 `zenoh_pico`、`zmq` 同属有会话组，使用 TCP，适合跨栈对照。

S12 **接入代码量（SLOC）**可直接从源码统计，无需构建或连接板卡：

```sh
python3 tools/wlb.py codeloc                          # x86
python3 tools/wlb_esp32.py codeloc                    # 双板 UART
python3 tools/wlb_usb.py codeloc --board mcxn947      # USB；默认 esp32s3
```

三条命令都支持 `--impls`（逗号分隔）和 `--out PATH`（逐文件 JSON）。每次 `run` 自动把全套实现的 S12 表写入报告，并保存 `code_metrics.json`；`report` 优先使用该快照，旧结果没有快照时按当前源码计算。

## 当前状态

| 组 | 传输 | 已实现 | 场景 |
| --- | --- | --- | --- |
| x86 Linux 本机 | 各库惯用 loopback | `raw_udp`（UDP 下限）、`nanopb`（UDP + 8 B 信封）、`wirelink`（UDP + 生成节点）、`libcsp`（UDP + CSP CRC32）、`zenoh_pico`（TCP peer）、`erpc`（TCP + CRC16）、`zmq`（TCP + nanopb）、`wirelink_session`、`libcsp_rdp` | S1–S4、S12 |
| FRDM-MCXN947 / ESP32-S3 单板 | 原生 USB ↔ Linux | Bulk：raw、nanopb、Wirelink（无状态 / 会话）；CDC：raw、nanopb、libcsp（无连接 / RDP）、eRPC | S1–S4、S6、S10、S12 |
| ESP32-S3 双板 | UART1（921600 / 3M baud） | `empty`（S10 基线）；无状态：`raw_uart`（UART IRQ 下限）、`nanopb_cobs`、`libcsp`、`erpc`、`wirelink_irq`、`wirelink_dma`；有会话：`wirelink_irq_session`、`wirelink_dma_session`、`libcsp_rdp` | S1–S4、S6、S8、S10、S12（Zephyr `main` + PR #127119/#127125） |

> [!NOTE]
> `zenoh-pico` 暂仅保留主机端对比：1.10.2 版本的串口链路要求接入端主动响应 `zenohd` 路由器握手（`_Z_FLAG_SERIAL_ACK`），Zephyr `uart_zephyr.c` 未提供服务端应答逻辑且串口接收使用 `uart_poll_in` 忙等，同时其串口 MTU 固定为 1500 B，无法直接做双 MCU 对测。

## 快速开始（仅主机，不需要 west）

```sh
python3 tools/wlb.py fetch          # 按 manifest/west.yml 的固定 revision 拉 deps/*，并构建 WLC
# 会话目标需要支持 lease_ms 的 WLC 及配套的 Wirelink 运行时
python3 tools/wlb.py build --wirelink ../wirelink --wlc ../wlc/target/release/wlc
python3 tools/wlb.py run --quick --repeat 1     # 冒烟
python3 tools/wlb.py run                        # 完整 S1–S4，每 case 3 次
python3 tools/wlb.py run --scenarios s1,s3 --impls raw_udp,wirelink
python3 tools/wlb.py report results/<run-id>    # 从 raw.jsonl 重建 summary.md
```

每次运行写入独占目录 `results/<run-id>/`：`manifest.json`（主机、编译器、各依赖 revision 与 dirty 状态、场景文件哈希、绑核）、`raw.jsonl`（每次运行两侧的原始报告）、`summary.md`（各次中位数）。

> [!TIP]
> 计时前把 CPU 调到性能模式：KDE 电源管理滑块拉到"性能"即可（`amd-pstate-epp` 下会把 governor 和 EPP 都设为 `performance`，`manifest.json` 会记录）。默认把 server/publisher 绑到 CPU 2、client/subscriber 绑到 CPU 4（`--server-cpu/--client-cpu` 可改）。
>
> `--max-cstate-latency-us 0` 在运行期间通过 `/dev/cpu_dma_latency`（PM QoS，需要 `audio` 组或 root）禁止进入深度 C-state，进程结束自动恢复。它能消除低频场景（1 kHz 遥测）的唤醒抖动，但会吃掉 boost 余量，让 RPC/吞吐类场景变慢约 10–20%，所以两种口径的结果不要混在一起比较。

## 完整 west 工作区（ESP32-S3 固件阶段）

仓库根目录就是 west topdir，manifest 在 `manifest/`：

```sh
cd ~/codings/wirelink-bench
west init -l manifest
# 如使用外部 ../wirelink，可通过 project-filter 跳过重复的 deps/wirelink
west update --narrow -o=--depth=1
west blobs fetch hal_espressif
```

`zephyr/`、`modules/`、`deps/` 都被 git 忽略。

### 临时基准基线（Zephyr `main` + PR #127119/#127125）

在上游合入 ESP32 UART 修复之前，ESP32-S3 双板基准统一在本地分支 `bench/esp32-uart-pr-a-b` 上叠加 PR #127119（`esp32-uart-err-check.patch`）与 PR #127125（`esp32-uart-async-perf.patch`）：

```sh
git -C zephyr checkout -B bench/esp32-uart-pr-a-b manifest-rev
git -C zephyr apply --check ../wirelink/adapters/zephyr/patches/esp32-uart-err-check.patch
git -C zephyr apply ../wirelink/adapters/zephyr/patches/esp32-uart-err-check.patch
git -C zephyr apply --check ../wirelink/adapters/zephyr/patches/esp32-uart-async-perf.patch
git -C zephyr apply ../wirelink/adapters/zephyr/patches/esp32-uart-async-perf.patch
```

### 双板 UART 构建、静态占用与实测

两块 `esp32s3_devkitc` 通过 `UART1` 交叉连接，各自保留板载 `UART0`（CH343 USB 转串口 `/dev/ttyACM*`）作控制与结果回传口：

- Server TX `GPIO17` ↔ Client RX `GPIO18`
- Server RX `GPIO18` ↔ Client TX `GPIO17`
- Server `GND` ↔ Client `GND`

```sh
python3 tools/wlb_esp32.py build --wirelink ../wirelink --wlc ../wlc/target/release/wlc
python3 tools/wlb_esp32.py footprint
python3 tools/wlb_esp32.py run --server-port /dev/ttyACM0 --client-port /dev/ttyACM1 --repeat 3
```

只看控制流与遥测争用时，给 `run` 加 `--scenarios s6`。同一轮先跑无背景的 Add（win=1），再让 server 在控制请求期间按 500、1000 Hz 发送 256 B Sample。每个请求都校验返回值，正确回复才进入 RTT 分位数。报告按同一实现、波特率和轮次计算 p50/p99/max 相对空载的倍数；**未发时隙**是发送端未能维持目标速率，**传输丢失**按已接受发送数与接收数之差计算，两者分开报告。921600 baud 下，500 Hz × 256 B 的载荷本身已超过 8N1 线速。

用 `--scenarios s8` 单独测干扰恢复。发送端在各库完成封帧后，每 1250 或 125 个原始线上字节翻转一位、删除一字节或插入 `0xa7`；相当于每 $10^4$ 或 $10^3$ 个数据位一次事件。每轮先发 8 帧预热，最后 16 帧不注入。应用按序号、时间标签和完整载荷判定**错误交付**；被 CRC 拒收或失同步而丢失另计。恢复间距取发送端故障帧到下一个已证实交付的无故障帧；接收中断取接收端前后两次无故障交付的间隔。板间时钟无需同步。

S8 以 200 Hz 发送不重传的数据流，在固定的 `total/rate + 750 ms` 窗口内观察帧重同步，以及 Wirelink 的 500 ms 租约能否保持。IRQ 和 DMA 的会话实现都参加翻转、删除、插入三种测试。KISS+CRC32 的分帧恢复由无连接的 `libcsp` 测量；`libcsp_rdp` 在 $10^{-3}$ BER 下会因阻塞式 ARQ 窗口停顿而超出观测期，因此只跳过 S8。

`run` 使用已构建镜像，不在采集期间重编译；源代码或配置更改后先执行 `build`。

这套板级配置在九个实现上使用同一个 UART1 RX FIFO 水位（21）和接收超时（2），TX 水位不变。支持 `batch_rx_frames` 的 Wirelink IRQ 适配器会合并未收完的长帧通知；旧版适配器仍可编译，使用原通知路径。要复现历史设置，请使用历史固件或把板级 overlay 中的 `rx-fifo-threshold` 和 `rx-timeout` 两项去掉后重建。

若优先考虑 DMA 小包性能，且每块板能多留 16 KiB 片内 SRAM 给指令缓存，可在独立目录构建 32 KiB 配置。空镜像、所有协议栈及两个角色都用同一配置，S10 静态 ΔRAM 不含硬件的缓存预留。默认构建仍是 16 KiB，便于重现原基线。

```sh
python3 tools/wlb_esp32.py build --wirelink ../wirelink --wlc ../wlc/target/release/wlc \
    --build build/esp32s3-perf --extra-conf firmware/conf/icache32.conf
python3 tools/wlb_esp32.py run --build build/esp32s3-perf --server-port /dev/ttyACM0 --client-port /dev/ttyACM1 --repeat 3
```

此工作区固定版 ESP32-S3 驱动的 DMA 配置使用 `CONFIG_WLB_FW_DMA_TIMEOUT_US=0`：保留 UHCI 硬件空闲或满槽事件，不再周期唤醒 workqueue 查询 RX 计数。这里的 0 与 `SYS_FOREVER_US` 不同，后者会禁用硬件空闲 EOF。复现最初的 200 µs 软件定时器对照时，在 DMA 固件配置中将其改为 200 并重新构建。

要复现有界 `bytes<N>` 消息的 ROM 对照，按[独立构建 WLC](docs/patches/wlc-bounded/README.md)应用补丁并通过 `build --wlc` 指定编译器。其它实现保持同一工具链和优化等级。

## 目录

```text
manifest/west.yml      依赖与版本唯一来源（west 与 tools/wlb.py fetch 共用）
schema/                同一语义的各 IDL 版本（bench.wl / bench.proto）
harness/               公共测量代码（C11 + POSIX）
impls/<lib>/           每个库的 server.c（设备角色）与 client.c（主机角色）
scenarios/x86.toml     S1–S4 参数
tools/wlb.py           fetch / build / run / report / codeloc
results/               运行结果（不入库）
```

## 新增一个库

1. 在 `manifest/west.yml` 固定其 revision（`path: deps/<lib>`）；
2. 在 `schema/` 下写同语义的 IDL；
3. 新建 `impls/<lib>/{server.c,client.c,CMakeLists.txt}`，用 `wlb_executable()` 生成 `<lib>_server` / `<lib>_client`；
4. 在根 `CMakeLists.txt` `add_subdirectory`，在 `tools/wlb_groups.py` 的 `X86_GROUP` 和 `tools/wlb.py` 的 `IMPL_META` 中登记分组和传输语义。
