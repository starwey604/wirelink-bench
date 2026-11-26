# Wirelink 横向性能对比基准方案

## 0. 工作区现状（与本方案的关系）

| 已有能力 | 位置 | 可复用点 |
| --- | --- | --- |
| 自身回归基准体系（`bench.py` + `presets.toml` + SPEC：manifest/raw/normalized、A/B/B/A、median/MAD 噪声带） | `wirelink/benchmarks/README-cn.md` | **结果 schema 与方法论直接沿用**，但对比基准不进主仓（AGENTS.md 禁止加冗余门槛/子工程） |
| ESP32-S3 DevKitC 是唯一固件计时平台，Zephyr 跟踪 `main` + 临时 PR #127119/#127125 | `wirelink/west.yml`、`benchmarks/zephyr/` | 对比固件统一跑 Zephyr，同一 SoC/时钟/编译器 |
| Zephyr 适配器：`uart_dma` / `uart_irq` / `uart_poll` / `udp` / `usb_bulk` | `wirelink/adapters/zephyr` | 对比固件中 Wirelink 侧直接用 |
| 主机：Asio UDP、Astrial 串口/USB、C++20 绑定、Python SDK | `adapters/`、`bindings/cpp`、`wlc sdk` | 主机端 client/load generator |
| 已有串口采集脚本 | `wirelink/benchmarks/zephyr/capture_serial.py` | 固件结果回传 |

> [!NOTE]
> 现有基准全是**自身回归**（codec CPU、kernel API、footprint），没有任何跨库对比，也没有端到端物理链路延迟数据——这正是新工作区要补的空白。

---

## 1. 候选对比库

Wirelink 定位：**schema 驱动 + C11 零堆 + MCU↔上位机 + RPC 与遥测并存 + 字节流/包两类传输 + 生成 Python/C++ SDK**。按"定位重合度 × 能否两端都跑"分三层。

### A 层：直接竞品（x86 + ESP32-S3 两组都跑）

| 项目 | 语言/IDL | 通信模型 | 传输 | Zephyr/ESP32-S3 | 主机端 | 选它的理由 |
| --- | --- | --- | --- | --- | --- | --- |
| **nanopb + COBS/CRC 手写分发** | C / protobuf | 自建 req/resp + 推送 | 任意字节流/UDP | Zephyr 官方 module | Python protobuf | **"大多数人的做法"基线**，必选 |
| **eRPC** (NXP) | C/C++ / 自有 IDL | 同步 RPC + oneway | 串口、TCP、USB CDC、SPI、RPMsg | 有 Zephyr 移植（需验证版本） | C++ / Python | IDL 生成 RPC、面向 MCU，**定位最接近** |
| **Pigweed pw_rpc** (+pw_hdlc) | C++17 / protobuf | unary + server/client/bidi streaming | HDLC 串口、UDP 等 | 有 Zephyr 集成，接入成本高 | Python | Google 系嵌入式 RPC 标杆，静态内存 |
| **libcsp** | C | 端口/连接 + RDP 可靠层 + 路由 | KISS(UART)、CAN、UDP、ZMQ | 官方 Zephyr 支持 | C / libcsp_py3 | 用户点名；无 IDL，可体现"schema 带来的开销/收益" |
| **micro-ROS / Micro XRCE-DDS** | C / IDL(ROS msg) | pub/sub + service | 串口、UDP、USB CDC | Zephyr module、ESP-IDF 组件 | Agent + ROS 2 | 机器人场景事实标准，重量级对照 |
| **zenoh-pico** | C | pub/sub + query(≈RPC) | 串口、UDP、TCP | Zephyr、ESP-IDF | zenohd / zenoh-c / Python | 新一代轻量中间件，热度高 |
| **MAVLink v2** | C header-only / XML | 遥测 + COMMAND_LONG/ACK | 任意字节流 | 纯头文件 | pymavlink | **遥测场景**的事实标准（RPC 场景只做命令/应答近似） |

### B 层：可选（只跑部分场景或只跑 x86）

| 项目 | 说明 |
| --- | --- |
| **Cyphal**（libcanard / libudpard / libserard + Nunavut） | 哲学最像（C11、确定性、DSDL schema、pub/sub+service）；UDP 版成熟，串口版偏实验，ESP32-S3 无 CAN 收发器时先只跑 x86 |
| **TinyFrame** | 极简帧+ID 监听库，作为"比手写稍好"的轻量下限 |
| **Embedded Proto / FlatBuffers / MessagePack(cmp)** | 只做 **codec 微基准**（编解码 CPU/字节数），不做端到端 |

### C 层：Linux 端参考（只在 x86 组，给出"工业级 RPC 在同机上的量级"）

| 项目 | 传输 | 角色 |
| --- | --- | --- |
| **Raw UDP / raw pty memcpy echo** | 本机 UDP / pty | **物理下限（floor）**，所有结果都归一到它 |
| **gRPC (C++)** | TCP / UDS | 工业 RPC 上界参考 |
| **Cap'n Proto RPC** | TCP / UDS | 零拷贝序列化 + RPC |
| **ZeroMQ (+nanopb)** | ipc / tcp / udp(radio-dish) | 消息队列基线（REQ/REP、PUB/SUB） |
| **Cyclone DDS 或 Fast DDS** | UDP | ROS 2 底层，对照 micro-ROS 的主机侧 |
| **zenoh-c** | UDP | 与 zenoh-pico 对齐 |
| （可选）rpclib/msgpack-rpc、Thrift、eCAL | — | 按兴趣补 |

> [!TIP]
> 建议首批只做 **A 层 4 个 + C 层 3 个**：nanopb+COBS、eRPC、libcsp、zenoh-pico；raw floor、gRPC、ZeroMQ。pw_rpc 和 micro-ROS 接入成本最高，放第二批。

---

## 2. 场景矩阵

统一用一份"语义等价"的 schema（每个库用自己的 IDL 写一遍）：`Add(int32,int32)`、`Echo(bytes N)`、`Imu{6×float + u32 seq + u64 ts}`(≈36B)、`ArmCommand{6 关节×(pos,vel,torque,kp,kd)+mode}`(≈124B，仓库里已有同名示例)、`Blob{bytes ≤2000}`。

| # | 场景 | 典型应用 | 负载 | 主要指标 |
| --- | --- | --- | --- | --- |
| S1 | **小 RPC 乒乓** | 读寄存器/设参数 | `Add`，1 个在途 | RTT p50/p99/p99.9/max、主机/MCU CPU |
| S2 | **并发 RPC 吞吐** | 批量配置、多线程调用 | 在途 1/4/16（注明 Wirelink 默认 4 槽） | calls/s、尾延迟、`WOULD_BLOCK`/拒绝率 |
| S3 | **负载大小扫描** | 读取标定表、日志块 | Echo 16/64/256/1024/2000B | 延迟曲线、有效吞吐/线速占比、线上字节开销 |
| S4 | **高频遥测上行** | IMU/编码器 1 kHz–极限 | `Imu`、512B 帧 | 最大无丢包速率、固定速率下丢包率、单向延迟抖动 |
| S5 | **控制下行** | 机械臂 1 kHz 指令 | `ArmCommand` | 下发周期抖动、端到端时延（GPIO 打点） |
| S6 | **混合流量**（重点） | 遥测满载时插入控制 RPC | S4 背景 + S1 前景 | RPC 尾延迟劣化倍数（队头阻塞）、遥测年龄 |
| S7 | **大对象传输** | OTA、日志转储 1 MiB | 分块 | 有效吞吐、CPU、完成时间 |
| S8 | **故障注入** | 线缆干扰、丢包 | 串口随机翻转/丢字节 1e-4~1e-3；UDP `tc netem loss 1%` | 错帧误接收数（应为 0）、恢复时间、超时行为是否正确 |
| S9 | **启动/建链** | 上电即用 | 冷启动→首个 RPC 成功 | 时间（micro-ROS/zenoh 需会话握手，差异显著） |
| S10 | **资源占用**（静态） | 选型 | 同一 schema 的 client+server | Flash/RAM（`.text/.data/.bss`）、**malloc 调用次数/峰值堆**、栈高水位 |
| S11 | **上位机 Python 调用** | 测试脚本/产线工装 | S1、S4 用各家 Python SDK | calls/s、Python 进程 CPU |
| S12 | 接入代码量与开发体验 | 选型 | 同功能 | 自动统计手写接入 SLOC（代码、IDL、配置与构建）；定性记录生成步骤与所需外部进程（agent/router） |

> [!IMPORTANT]
> S6、S8、S10 是最能体现 Wirelink 设计（单线程 step、显式背压、零堆、CRC 分帧）差异化的场景；S1/S3 是大家都会看的"门面数据"。

---

## 3. 两组测试平台

### 组 1：x86 Linux 本机

- **传输**：
  - 包传输：本机 UDP loopback（所有支持 UDP 的库）；gRPC/Cap'n Proto 只能 TCP/UDS，单独标注。
  - 字节流：`socat` 或 `openpty` 建 **pty 对**，模拟串口；可加限速/故障注入代理（自写一个中间人进程，可控波特率等效延迟与比特错误）——让串口类库（MAVLink、KISS-libcsp、pw_hdlc、COBS）在 x86 上也有可比数据。
- **控制噪声**：`taskset` 绑核且 client/server 分核、`performance` governor、关 turbo、`isolcpus`（可选）、关闭其他负载；A/B/B/A 交替；预热；HdrHistogram 记录。
- **度量**：`clock_gettime(CLOCK_MONOTONIC)`、`perf stat`（指令数/上下文切换）、`/proc/self/status` 与 `LD_PRELOAD` malloc 计数器。

### 组 2：ESP32-S3 ↔ 本机

固件全部 **Zephyr + 同一 revision + 同一编译选项**（避免 ESP-IDF vs Zephyr 的 RTOS 差异混入结果；仅对没有 Zephyr 支持的库退回 ESP-IDF 并单独标注）。

| 通道 | 链路 | 适用库 | 说明 |
| --- | --- | --- | --- |
| **C1 UART** | UART1 → USB-UART 桥（CH343/CP2102N）@ 921600 / 2 Mbaud | 全部 | **主对比通道**，公平性最好 |
| **C2 USB CDC-ACM** | S3 原生 USB OTG（Zephyr CDC-ACM） | 全部字节流库 | 去掉桥芯片瓶颈，12 Mbps FS |
| C3 USB Bulk | 原生 USB vendor bulk | Wirelink、raw | **非对比**，展示 Wirelink 包传输上限 |
| C4 Wi-Fi UDP（可选） | S3 STA ↔ 本机 AP/路由 | 支持 UDP 的库 | 噪声大，仅做趋势 |

- **console 与数据口分离**：USB Serial/JTAG 只做日志/结果回传（沿用现有 `capture_serial.py`），数据走 C1/C2。
- **单向延迟**：设备在收到/发出时翻 GPIO，主机侧用逻辑分析仪或第二个 GPIO（如 FT232H/RP2040 时间戳采集器）对齐；没有仪器时只报 RTT。
- **设备侧 CPU**：Zephyr idle 线程计数/`k_thread_runtime_stats`；单次处理用 `k_cycle_get_32`。
- **静态资源**：`size` + `.map`，同一 Kconfig 基线减去"空固件"得增量。

---

## 4. 公平性原则

> [!NOTE]
> 已定：只测 *Idiomatic* 模式；harness 与传输解耦，后续如需 Same-pipe 只需替换传输初始化。

1. **两种模式**：
   - *Idiomatic*：每个库用自己推荐的传输/分帧/可靠层（比如 libcsp+RDP、micro-ROS reliable stream）。
   - *Same-pipe*：所有库压到同一管道（同一 UART 波特率 / 同一 UDP socket），只比协议栈本身。
2. **语义对齐**：可靠 vs 尽力而为分开列（MAVLink/裸 UDP 无重传，Wirelink 是"显式应用重试"模型，libcsp RDP/XRCE reliable 自带重传）——表格标注语义列，避免苹果比橘子。
3. **同等配置预算**：缓冲区、并发槽、MTU 尽量对齐；各库默认配置也单独跑一次。
4. **正确性先行**：每次运行校验每个响应/每个 payload 字节，失败的运行作废（沿用现有 benchmark 的做法）。
5. **可复现**：记录每个库的 commit、编译器、flags、Kconfig、固件 ELF 哈希；结果 JSON 沿用 `wirelink/benchmarks/SPEC-cn.md` 的 manifest/raw/normalized 结构。

---

## 5. 独立工作区结构建议

放在仓库外，例如 `~/codings/wirelink-bench`（独立 git 仓库，west 工作区）：

```text
wirelink-bench/
├── west.yml                 # zephyr(同 revision) + wirelink + libcsp + zenoh-pico + erpc + nanopb + micro-ROS ...
├── schema/                  # 同一语义在各 IDL 下的定义：bench.wl / bench.proto / bench.erpc / bench.xml(MAVLink) / dsdl/
├── harness/
│   ├── include/bench_impl.h # 每个库实现的统一接口：init / serve / call_add / call_echo / pub_imu / step ...
│   ├── host/                # 通用 load generator（C/C++）、HdrHistogram、pty/故障注入代理
│   └── python/              # 编排器：build → flash → run → collect → report（仿 bench.py）
├── impls/
│   ├── wirelink/   ├── nanopb_cobs/  ├── erpc/   ├── libcsp/
│   ├── zenoh/      ├── microros/     ├── pw_rpc/ ├── mavlink/
│   └── linux_only/{raw_udp,grpc,capnp,zmq,dds}
├── firmware/                # 单一 Zephyr app，通过 Kconfig/CMake 选择 impl 与通道（C1/C2/C3）
├── scenarios/*.toml         # S1..S12 参数
└── results/                 # 只放汇总；原始数据按 run-id 存档，不入库或用 LFS
```

关键设计：**一个 `bench_impl` 接口 + 一个固件 app + 一个主机 load generator**，新增库只写一个 impl 目录，避免 N×M 的脚本组合爆炸。

---

## 6. 分期

| 阶段 | 内容 | 产出 |
| --- | --- | --- |
| P0 | 工作区骨架、schema、harness、raw floor + Wirelink + nanopb+COBS；x86 UDP + pty 跑通 S1/S3/S4 | 第一张对比表 |
| P1 | 加 eRPC、libcsp、zenoh-pico；ESP32-S3 C1 UART 通道；S6、S10 | 嵌入式核心结论 |
| P2 | gRPC、ZeroMQ、DDS（x86）；C2 USB CDC；S8 故障注入、S9 | 完整矩阵 |
| P3 | micro-ROS、pw_rpc、MAVLink、Cyphal；S11 Python、GPIO 单向延迟 | 发布到文档站 |
