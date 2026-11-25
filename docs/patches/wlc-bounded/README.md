# 在独立目录构建有界字节字段编译器

下面的命令可在不改动 `deps/wlc` 或开发中的 WLC 工作树的情况下复现实验。补丁基于 `d7b25e4`，使用原 `WIRELINK_CODEGEN_CONTRACT=1`；两端可以用原来生成的节点互通。

在基准仓根目录执行：

```sh
lab="$PWD/build/wlc-bounded"
core="$(realpath ../wirelink)"
mkdir -p "$lab"
git clone --no-hardlinks deps/wlc "$lab/wlc"
git -C "$lab/wlc" switch -c perf/overnight-bounded-codecs d7b25e4
git -C "$lab/wlc" am "$PWD"/docs/patches/wlc-bounded/*.patch

# 部分编译器测试相对 wlc 的父目录寻找 C 源与冻结夹具。
for part in include src tests bindings runtime; do ln -s "$core/$part" "$lab/$part"; done
cargo test --locked --manifest-path "$lab/wlc/Cargo.toml"
cargo build --release --locked --manifest-path "$lab/wlc/Cargo.toml"
python3 tools/wlb_esp32.py build --wirelink ../wirelink \
    --wlc "$lab/wlc/target/release/wlc"
```

第一份补丁让参考解码器逐字节比较时的结构体填充具有确定初值，仅影响测试。第二份补丁为一个必需的有界 `bytes<N>` 字段、最多三个必需无符号标量的 tagged 消息生成直接编解码器。解码器先验证所有字段，再写入输出；输入与输出重叠时保留 `memmove`，分离时使用 `memcpy`。其它形状继续走原生成路径。默认不传 `--wlc` 仍使用仓库固定版。
