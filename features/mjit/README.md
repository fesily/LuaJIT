# Method JIT（MJIT）

直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植自 [StarveJIT 88885cf9](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm)。授权见 LICENSE.StarveJIT 和根目录 COPYRIGHT。

包含固定参数 Tier 1 编译器及 jit.on 和 jit.flush 后的重新编译修复。移植最新版 GGET、GSET、TGETS、TSETS 的按站点缓存思路，共享 x64 探测代码，核对 hmask 和真实键，沿用原来的 nil、元方法和写屏障路径。移植跳转目标处寄存器失效、常量和 MOV 的 RAX 复用及 JLOOP 原指令恢复。

基于 b4c956aa 的编译器骨架及 88885cf9 的 mjit/07_bc_compiler.inc 等。Linux x64、GC64、单数值模式。设置 STARVEJIT_MJIT=1，STARVEJIT_MJIT_HOTFUNC=4 后运行 src/luajit。require("jit.util").mjitstats().ic_hits 统计当前存活原型的槽位命中，原型回收后计数会下降。保留可读写执行代码区，仅建议在可信输入的隔离环境评估。未集成 Win64、游戏 Direct Bridge、完整分层调度、尾调用栈与调试钩子扩展。

## 独立验证

在干净的 Linux x86-64 工作树根目录执行。无需合并其他分支。

```sh
make -C src -j4 BUILDMODE=static
sh features/mjit/test.sh
```

产物为 src/luajit 和 src/libluajit.a。仅验证了 GCC 静态构建。
