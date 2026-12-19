# 闭包录制与上值支持

直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植自 [StarveJIT 88885cf9](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm)。授权见 LICENSE.StarveJIT 和根目录 COPYRIGHT。

保留 FNEW、UCLO 录制、循环捕获分析和关闭上值的读写屏障。每个函数最多 160 个上值，超出 JIT 编码范围时回退解释器。使用 XCFLAGS=-DSJ_ORIGINAL_UV_LIMIT 可保留原版 60 个上值上限。

合入原 feature/upvalues 的功能和测试，对照 StarveJIT 88885cf9。测试默认配置时，两个用例分别在新进程运行。

## 独立验证

在干净的 Linux x86-64 工作树根目录执行。无需合并其他分支。

```sh
make -C src -j4 BUILDMODE=static
sh features/closures/test.sh
```

产物为 src/luajit 和 src/libluajit.a。仅验证了 GCC 静态构建。
