# Lua 方法调用的多态内联缓存

基于 LuaJIT 2.1 的 b82d612f，移植自 StarveJIT 的 ba76f833、bee0849f 和 df9ff50。授权见本目录 LICENSE.StarveJIT 和根目录 COPYRIGHT。独立运行，不依赖 MJIT、Eviction、Shapes 或 hetero-href。

在 x64 GC64 上，Recorder 为动态 Lua 调用保留独立的调用前快照。只有独占退出点的函数检查才能用于调度。第一个子 Trace 直接连接，出现新的调用目标时升级为哈希调度。Lua 闭包共享原型键，子 Trace 读取实际闭包的上值。C 函数继续走原有路径。

哈希表从 32 槽扩展到 512 槽，单个调度点最多容纳 256 个目标。原版 maxside 默认值仍为 100。测试大容量时显式提高该限制。哈希表和辅助数组通过 calloc 分配，不计入 Lua 的 collectgarbage("count")。父 Trace 持有目标原型和子 Trace 引用。函数级清理遵循 LuaJIT 原有的解绑与垃圾回收流程，其他 Trace 仍能到达的调度表会保留。全量清理同步释放调度表和机器码。

## 编译与验证

在仓库根目录执行。更换编译参数时先清理构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/pic/test.sh
src/luajit features/pic/bench.lua 40 direct
src/luajit features/pic/bench.lua 40 meta
src/luajit features/pic/bench.lua 40 store
```

基准依次覆盖直接方法、通过 __index 查找、调用前写字段。每次运行输出五轮中位数，单位为 ns/调用。可用原版 LuaJIT 运行相同脚本对照。少量目标下调度开销可能超过收益，尤其是直接字段读取。

以下构建额外统计真实的调度命中次数，适合回归验证。计数器默认关闭。

```sh
make -C src clean
make -C src -j4 BUILDMODE=static XCFLAGS="-DLUAJIT_PIC_STATS -DLUA_USE_ASSERT"
sh features/pic/test.sh stats
```

启用统计后，jit.util.traceinfo 返回 pichits（机器码调度命中次数）、picentries（活动哈希表目标数合计）、piccapacity（最大表槽数）。测试要求普通方法和 __index 方法都实际命中，覆盖扩容、容量上限、方法替换、GC、关闭和重新启用 JIT、清理后重录。
