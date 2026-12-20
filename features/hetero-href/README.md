# 异构表布局识别

基于原版 LuaJIT b82d612f，独立提取 StarveJIT 的常量字符串键访问优化。录制侧 Trace 时检查父 Trace 的槽位和哈希容量。发现布局不一致后，按字节码位置缓存结果，后续录制使用 HREF。全量清理 Trace 时清空缓存。保留原拆分版本的 64 项缓存。

在仓库根目录运行 `make -C src -j4 BUILDMODE=static` 和 `sh features/hetero-href/test.sh`。授权见同目录 LICENSE.StarveJIT 和仓库 COPYRIGHT。
