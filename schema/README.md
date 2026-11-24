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
| nanopb | [bench.proto](bench.proto) + [bench.options](bench.options)，外加 8 字节手写信封（见 `impls/nanopb/envelope.h`） |
| raw_udp | 无 schema：同样 8 字节信封 + 小端原始字段，作为物理下限 |
