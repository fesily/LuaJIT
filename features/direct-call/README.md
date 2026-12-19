# C 叶子函数直连

直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植自 [StarveJIT 88885cf9](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm)。授权见 LICENSE.StarveJIT 和根目录 COPYRIGHT。

采用最新版 SJDirectCFuncDesc 和 starvejit_register_direct_cfunc 接口的受限子集。已注册的纯函数可走 IR_CALLXS，按精确参数数目识别无上值 C 闭包，支持 double、受检查的 int32、布尔值、参数重排，返回单个 double。

需 x64、JIT、FFI。参照 test.c，嵌入程序在初始化时注册，成功返回 0，失败返回 -1。必须保证整个状态生命周期内函数指针有效，包装与原生函数语义一致。仅允许无副作用、无分配、无重入、不会抛出异常或访问 Lua 状态的函数，设置 SJ_DCALL_PURE_READ。每个状态最多 64 项。拒绝重复注册和外部 C 包装模式共用。参数不符合时回退。未移植 userdata、表指针、回调重入、动态替换、多返回值和游戏相关桥接。仅声明 STARVEJIT_DIRECT_LEAF 宏。

## 独立验证

在干净的 Linux x86-64 工作树根目录执行。无需合并其他分支。

```sh
make -C src -j4 BUILDMODE=static
sh features/direct-call/test.sh
```

产物为 src/luajit 和 src/libluajit.a。仅验证了 GCC 静态构建。
