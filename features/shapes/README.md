# 表形状缓存

直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植自 [StarveJIT 88885cf9](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm)。授权见 LICENSE.StarveJIT 和根目录 COPYRIGHT。

移植最新版形状池、迁移图、键槽索引和 GC 标记。保留原版 Node 布局，C 路径检查共享槽提示，x64 解释器 TGETS 检查最近添加的键。每次均验证边界与实际键，失配使用普通哈希查询。

require("jit.util").shapeinfo(t) 返回形状 ID、记录的键数和该形状的 C 路径命中次数。动态插入时学习，限 hmask ≤ 127、键长 ≤ 128 字节、每形状最多 56 键。形状只提供命中提示，不可用于判断表相等或字段不存在。形状池持有已学习的键直到状态销毁，动态键较多时会增加内存占用。未引入紧凑槽存储、模板缓存或多态 JIT 特化。

## 独立验证

在干净的 Linux x86-64 工作树根目录执行。无需合并其他分支。

```sh
make -C src -j4 BUILDMODE=static
sh features/shapes/test.sh
```

产物为 src/luajit 和 src/libluajit.a。仅验证了 GCC 静态构建。
