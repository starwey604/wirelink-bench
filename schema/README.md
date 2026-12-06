# 基准 schema 语义

每个被测库都用自己的 IDL 实现同一组语义，wire 格式各不相同：

| 名称 | 方向 | 字段 | 校验 |
| --- | --- | --- | --- |
| `Add` RPC | host → device → host | `a:int32, b:int32` → `sum:int32` | `sum == a + b`（`wlb_add_operands`） |
| `Echo` RPC | host → device → host | `data:bytes≤2000` → 原样返回 | 逐字节比对（`wlb_fill`/`wlb_check`） |
| `Sample` 消息 | device → host | `seq:uint32, t_ns:uint64, data:bytes≤2000` | 逐字节比对；`t_ns` 计单向延迟（仅同一主机时钟有效） |

| 库 | 文件 |
| --- | --- |
| wirelink | [bench.wl](bench.wl) |
| wirelink_session | [bench_session.wl](bench_session.wl)，相同消息和 RPC，两个节点均启用 500 ms 会话租约 |
| nanopb | [bench.proto](bench.proto) + [bench.options](bench.options)，外加 8 字节手写信封（见 `impls/common/envelope.h`） |
| zmq | 复用 [bench.proto](bench.proto) + 8 字节手写信封，经 ZeroMQ `DEALER`/`ROUTER` 与 `XPUB`/`SUB`（TCP）传输 |
| erpc | [bench.erpc](bench.erpc)（`Add` / `Echo` 同步 RPC + `oneway Sample`，经 eRPC TCP + CRC16 传输） |
| libcsp | 无 IDL：连接无关 CSP v2 包（端口号区分 `Add`/`Echo`/`Sample`，小端字段，CRC32 校验） |
| libcsp_rdp | 与 libcsp 相同的小端字段，RPC 在同一 RDP 连接上应答，Sample 使用独立的 RDP 连接 |
| zenoh_pico | 无 IDL：keyexpr `wlb/add`、`wlb/echo`（Queryable/Querier）与 `wlb/sample`（Pub/Sub），小端负载经 TCP peer 传输 |
| raw_udp | 无 schema：同样 8 字节信封 + 小端原始字段，作为物理下限 |
