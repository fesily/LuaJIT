# 闭包预关闭与录制

直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植自 [StarveJIT 88885cf9](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm)。授权见 LICENSE.StarveJIT 和根目录 COPYRIGHT。

移植最新版解析器的局部写入、循环生存期和多重捕获分析，录制 FNEW 和 UCLO。处理预先存在的开放上值，在关闭上值时限制跨调用读写消除。无法证明安全时退出录制。

移植了 88885cf9 和 cc77991a 的相关实现。require("jit.util").preclosed() 统计 JIT 闭包构造器调用次数。测试覆盖循环捕获、递归、共享可变上值、写入与 GC。保留通用分配，未带入闭包专用 slab、MJIT 桥接。不承诺跨版本二进制字节码兼容，请从源码编译。

## 独立验证

在干净的 Linux x86-64 工作树根目录执行。无需合并其他分支。

```sh
make -C src -j4 BUILDMODE=static
sh features/closures/test.sh
```

产物为 src/luajit 和 src/libluajit.a。仅验证了 GCC 静态构建。
