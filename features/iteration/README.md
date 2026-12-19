# Lua 5.1 表遍历顺序

该分支直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植来源为 [StarveJIT](https://github.com/f1sherb0y/StarveJIT) 的 9e76cf28。详见本目录授权文件及根目录 COPYRIGHT。

调整哈希、扩容和 JIT 查找。改变散列策略，仅面向可信输入。单项测试验证代表性顺序。

在 Linux x86-64 上从仓库根目录运行以下命令。切换分支时请使用新的工作树，或先清理上次构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/iteration/test.sh
```

产物为 `src/luajit` 和 `src/libluajit.a`。该分支独立运行，无需合并其他补丁。与其他分支组合时，需重新核对对象布局、字节码格式与 JIT 假设。

## 兼容范围与验证

编译器按最终容量和源码字段顺序构建常量前缀的 `TDUP` 模板。遇到动态字段后，后续写入保留在运行时，防止跨越可能覆盖相同键的赋值。常量列表按 Lua 5.1 的 50 项一组处理。字节码仍使用标准模板格式。含有重复键、动态字段或预留空槽的构造器不保证在任意 VM 上重新加载后保持相同的布局。

哈希部分保留 LuaJIT 的两个物理槽下限。PUC 只需一个槽时，扩容代码将剩余空间标记为不可用，使下次插入及时重排。零索引走哈希部分。JIT 对已证明正数的循环索引省去下界检查，对普通动态索引使用偏移后的无符号范围检查。

`test.sh` 覆盖解释器和 JIT，检查 100 个删除后扩容样例、碰撞键的 dump 回读、重复键、零索引、原始表指令和 IR 边界检查。以下命令从仓库根目录运行，`PUC51` 为 PUC Lua 5.1.5 的可执行文件路径。

```sh
d=features/iteration
PUC51="$PUC51" sh "$d/test.sh"
for flag in -joff -jon; do
  src/luajit "$flag" "$d/bench.lua"
  src/luajit "$flag" "$d/bench-deadkey.lua"
done
```

## GC 与删除后重新插入

`deadkey.lua` 覆盖碰撞键、弱表、删除当前键后继续调用 `next` 和带分配的热循环。GC 扫描到值为 nil 的可回收键时，保留原对象的身份位，供 `next` 比较。普通查找不再命中该键，冲突分配也不能把该槽当成从未使用过的空槽。数字键和布尔键不需要标记。实际运行的 trace 可能持有跨 GC 步骤的哈希槽引用，因此在 trace 中遇到这种情况时，等到离开 trace 的原子阶段再处理。

`churn.lua` 检查 1,000 组混合键增删，每组输出 10 个遍历快照。指定 `PUC51` 后，测试脚本在暂停 GC 及六个固定 GC 间隔下逐行比较输出。也可以单独执行 `churn.lua collect 90`，每 90 次操作做一次完整 GC。

`churn.lua auto` 让各 VM 自行调度 GC。相同的操作序列可能在一个 VM 中跨过回收步骤，在另一个 VM 中没有跨过。本机自动调度测试中仍有约 1% 到 2% 的快照顺序不同，因而没有把自动模式下逐行一致作为通过条件。Lua 本身不保证遍历顺序。

`bench-deadkey.lua` 分批删除并重插 2,048 个字符串键。结果为每对操作的平均纳秒数，包含该批次的分配和 GC 时间。强制完整 GC 后，冲突键可能需要重新查找空位或扩容，旧实现则可以直接复用原槽。

`bench.lua` 的时间单位为纳秒，取预热后 7 轮的中位数。建表测试使用 64 个槽保存最近构造的对象，避免消除分配。读取测试中 `masked` 为循环索引取模后加一，`array` 为间接数组读取，`zero` 为通过索引表反复读取键 0。
