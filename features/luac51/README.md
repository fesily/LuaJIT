# Lua 5.1 字节码读写

该分支直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植来源为 [StarveJIT](https://github.com/f1sherb0y/StarveJIT) 的 88885cf9 + a719d9d6 + 2c9d0cd7。详见本目录授权文件及根目录 COPYRIGHT。

loadstring、string.dump 与 lua_dump 使用 LuaQ。内部自带翻译器需要的扩展常量指令、长跳转和 arg 运行时。源码解析沿用原版语义。私有 LuaJIT 格式版本 0x82。仅加载可信字节码。

在 Linux x86-64 上从仓库根目录运行以下命令。切换分支时请使用新的工作树，或先清理上次构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/luac51/test.sh
```

产物为 `src/luajit` 和 `src/libluajit.a`。该分支独立运行，无需合并其他补丁。与其他分支组合时，需重新核对对象布局、字节码格式与 JIT 假设。
