# 尾调用栈与调试钩子

该分支直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植来源为 [StarveJIT](https://github.com/f1sherb0y/StarveJIT) 的 a3d2c97e。详见本目录授权文件及根目录 COPYRIGHT。

保留尾调用占位和环境查询，启用钩子时清理 Trace 并抑制热调用录制。移植内置函数计数、行钩子及缺省参数修复。仅启用钩子修复时可用 make -C src BUILDMODE=static SJ_HOOKS_ONLY=1，并单独执行 src/luajit features/tailcall/debug-hooks.lua。未引入游戏 C 调用重入和 MJIT 虚拟栈。

合入原 feature/debug-hooks 的功能和测试，对照 StarveJIT 88885cf9。测试默认配置时，两个用例分别在新进程运行。

在 Linux x86-64 上从仓库根目录运行以下命令。切换分支时请使用新的工作树，或先清理上次构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/tailcall/test.sh
```

产物为 `src/luajit` 和 `src/libluajit.a`。该分支独立运行，无需合并其他补丁。与其他分支组合时，需重新核对对象布局、字节码格式与 JIT 假设。
