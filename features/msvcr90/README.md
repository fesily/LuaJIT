# 浮点解析与超大指数

该分支直接基于 [LuaJIT b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。移植来源为 [StarveJIT](https://github.com/f1sherb0y/StarveJIT) 的 88885cf9。详见本目录授权文件及根目录 COPYRIGHT。

十进制使用纯 C MSVCR90 舍入。扫描器对超大指数处理溢出、下溢、符号零及非法尾缀，已饱和结果跳过二次舍入。仅需要指数修复时可用 XCFLAGS=-DSJ_NO_MSVCR90。

合入原 feature/exponent 的功能和测试，对照 StarveJIT 88885cf9。测试默认配置时，两个用例分别在新进程运行。

在 Linux x86-64 上从仓库根目录运行以下命令。切换分支时请使用新的工作树，或先清理上次构建产物。

```sh
make -C src -j4 BUILDMODE=static
sh features/msvcr90/test.sh
```

产物为 `src/luajit` 和 `src/libluajit.a`。该分支独立运行，无需合并其他补丁。与其他分支组合时，需重新核对对象布局、字节码格式与 JIT 假设。
