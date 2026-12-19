# 机器码子分配器

直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植自 [StarveJIT 88885cf9](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm)。授权见 LICENSE.StarveJIT 和根目录 COPYRIGHT。

移植最新版 lj_mcode.c 的 slab、分桶空闲块、相邻区间合并、空页回收和大页策略。跟踪机器码及常量池的实际范围，Trace 被 GC 回收时归还空间。

默认启用。require("jit.util").mcodeinfo() 依次返回已分配区域字节数、空闲字节数与累计归还字节数。测试覆盖反复编译、回收、flush 和再次编译。保留原版默认页面保护。未移植冷 Trace 淘汰、分析器和机器码校验器，达到容量限制时由原版处理。大页可用性取决于操作系统，未验证实际大页命中。

## 独立验证

在干净的 Linux x86-64 工作树根目录执行。无需合并其他分支。

```sh
make -C src -j4 BUILDMODE=static
sh features/mcode/test.sh
```

产物为 src/luajit 和 src/libluajit.a。仅验证了 GCC 静态构建。
