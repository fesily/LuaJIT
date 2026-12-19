# 原生性能分析器

该分支直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植来源为 [StarveJIT](https://github.com/f1sherb0y/StarveJIT) 的 c3b14f74。详见本目录授权文件及根目录 COPYRIGHT。

调用 require("jit.profiler")，提供计时、区域、帧、GC 和 Trace 统计。缺少分代 GC 和 PIC 时对应统计为零，不包含外部游戏采样或后期分配追踪。

在 Linux x86-64 上从仓库根目录运行以下命令。切换分支时请使用新的工作树，或先清理上次构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/profiler/test.sh
```

产物为 `src/luajit` 和 `src/libluajit.a`。该分支独立运行，无需合并其他补丁。与其他分支组合时，需重新核对对象布局、字节码格式与 JIT 假设。
