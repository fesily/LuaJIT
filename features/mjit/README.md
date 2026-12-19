# Method JIT

该分支直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植来源为 [StarveJIT](https://github.com/f1sherb0y/StarveJIT) 的 b4c956aa + 88885cf9。详见本目录授权文件及根目录 COPYRIGHT。

Linux x64 GC64 单数值模式。通过 require("jit.util").mjitstats() 查看编译次数。以早期 Tier 1 为主体，移植重新启用修复。保留原版表布局，移除游戏 Direct Bridge、Bloom 和尾调用调试依赖。仅固定参数入口，未移植后期 Win64、树遍历和分层桥接优化。使用可读写执行的代码区。

在 Linux x86-64 上从仓库根目录运行以下命令。切换分支时请使用新的工作树，或先清理上次构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/mjit/test.sh
```

产物为 `src/luajit` 和 `src/libluajit.a`。该分支独立运行，无需合并其他补丁。与其他分支组合时，需重新核对对象布局、字节码格式与 JIT 假设。
