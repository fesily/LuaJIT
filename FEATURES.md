# StarveJIT 功能分支

所有 feature/* 的唯一父提交都是官方 [LuaJIT 2.1 b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。upstream 保存该基线，starvejit 保存原仓库 [88885cf9 的 vm/](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm) 全量实现。feature-index-v2 只添加说明、复测工具和结果。

## 使用

从 bundle 普通克隆时，其他分支在 origin 下。以下命令在独立目录编译一个功能，不影响原工作树。

```sh
git clone -b feature-index-v2 LuaJIT-features-v2.bundle ports
cd ports
git branch -r
git worktree add --detach ../vm-gc origin/feature/gengc
cd ../vm-gc
make -C src -j4 BUILDMODE=static
sh features/gengc/test.sh
src/luajit -e 'print(jit.version)'
```

当前云端仓库已建本地分支，可直接将 origin/feature/gengc 改为 feature/gengc。若已经有干净的上游检出，可在其中执行以下命令。

```sh
git fetch /workspace/LuaJIT-features-v2.bundle refs/heads/feature/gengc
git switch -c my-gc FETCH_HEAD
```

在 feature-index-v2 根目录运行 `python3 verify-features.py gengc pic` 可自动导出、构建并验证指定分支。省略名称可跑全部。每个分支的 features/功能名/ 下有单独的使用说明、来源、授权和测试。不要在未经清理的不同虚拟机分支之间复用构建产物。分支可单独使用，组合时仍可能存在源码冲突、GC 屏障、ABI 或字节码格式差异。

## 第二批独立分支

```sh
python3 verify-features.py mjit-late direct-call closures shapes mcode
```

五个分支均以 upstream 为唯一父提交。mjit-late 已包含运行所需的 Tier 1 和最新移植的局部优化，无需预先合并 mjit。详细边界、接口与运行示例见对应分支的 features/名称/README.md 和测试源码。

## 功能目录

| 分支 | 功能 | 提交 | 使用说明与范围 |
| --- | --- | --- | --- |
| `feature/mjit-late` | MJIT 访问点缓存与循环恢复 | fe30b2b3d7 | 独立包含固定参数 Tier 1。移植最新版 GGET、GSET、TGETS、TSETS 的按站点缓存思路，共享 x64 探测代码，核对 hmask 和真实键，沿用原来的 nil、元方法和写屏障路径。移植跳转目标处寄存器失效、常量和 MOV 的 RAX 复用及 JLOOP 原指令恢复。 |
| `feature/direct-call` | C 叶子函数直连 | 469b38cb8e | 采用最新版 SJDirectCFuncDesc 和 starvejit_register_direct_cfunc 接口的受限子集。已注册的纯函数可走 IR_CALLXS，按精确参数数目识别无上值 C 闭包，支持 double、受检查的 int32、布尔值、参数重排，返回单个 double。 |
| `feature/closures` | 闭包预关闭与录制 | 72f69cfcc2 | 移植最新版解析器的局部写入、循环生存期和多重捕获分析，录制 FNEW 和 UCLO。处理预先存在的开放上值，在关闭上值时限制跨调用读写消除。无法证明安全时退出录制。 |
| `feature/shapes` | 表形状缓存 | 21f4d2bc4c | 移植最新版形状池、迁移图、键槽索引和 GC 标记。保留原版 Node 布局，C 路径检查共享槽提示，x64 解释器 TGETS 检查最近添加的键。每次均验证边界与实际键，失配使用普通哈希查询。 |
| `feature/mcode` | 机器码子分配器 | 06cc217f71 | 移植最新版 lj_mcode.c 的 slab、分桶空闲块、相邻区间合并、空页回收和大页策略。跟踪机器码及常量池的实际范围，Trace 被 GC 回收时归还空间。 |
| `feature/mjit` | Method JIT | 867c626d20 | Linux x64 GC64 单数值模式。通过 require("jit.util").mjitstats() 查看编译次数。以早期 Tier 1 为主体，移植重新启用修复。保留原版表布局，移除游戏 Direct Bridge、Bloom 和尾调用调试依赖。仅固定参数入口，未移植后期 Win64、树遍历和分层桥接优化。使用可读写执行的代码区。 |
| `feature/pic` | 多态内联缓存 | e644a49f71 | 针对多种方法目标和异构表布局，使用上游机器码生命周期，独立于冷 Trace 回收。 |
| `feature/eviction` | 冷 Trace 选择性回收 | 42562ccd42 | 达到 maxtrace 或 maxmcode 上限时按活跃度回收。未合入后期机器码子分配器。 |
| `feature/vararg-trace` | 可变参数展开的 Trace 录制 | 8016db08fc | 录制帧深度为零的多返回值展开，保留普通 LuaJIT 参数语义。 |
| `feature/band-fold` | 按位与比较折叠 | 2aabb38bcc | 复用上游 IR 中支配当前测试的位掩码条件。 |
| `feature/string-case` | 字符串大小写快速路径 | 4f502d433d | JIT 录制 lower 和 upper 时，无需转换就直接返回原字符串。 |
| `feature/table-remove` | 数组删除快速路径 | 50f00b2560 | 使用 C 实现和 memmove 移动元素。缺少专用 IR 别名分析时回退到 C 调用，未启用后期专用 recorder。 |
| `feature/patterns` | 字符串模式匹配 | b1312fe2e6 | 对结尾否定字符类和单字节 gsub 做快速匹配，保留上游递归上限。 |
| `feature/gengc` | 分代垃圾回收 | fdb609a848 | 包含年轻代、脏字符串桶、老年代写屏障、Trace 标记与年轻代容量修复。未包含后期时间预算策略。 |
| `feature/slab` | 小对象 Slab 分配 | 9535ebc58a | 22 种尺寸，最大 1536 字节。完整 GC 时整理内存，关闭状态时释放块。无预分配大页池。 |
| `feature/warm-alloc` | 分配器缓存 | 3c1a208619 | 内置分配器保留最多 32 MiB 空闲段。使用系统分配器时不生效。测试覆盖分配和回收，未量化性能。 |
| `feature/profiler` | 原生性能分析器 | 9afd10d613 | 调用 require("jit.profiler")，提供计时、区域、帧、GC 和 Trace 统计。缺少分代 GC 和 PIC 时对应统计为零，不包含外部游戏采样或后期分配追踪。 |
| `feature/bc-verifier` | 字节码结构校验 | 8ac94b5886 | 编译源码和读取原生字节码时检查。适配原版 goto 的 -1 标记和 UCLO 到 RETM 的合法连续执行。SJ_BC_VERIFY_LOG=1 显示统计。 |
| `feature/gc-verifier` | GC 对象图校验 | 8add4e68bc | 在原子标记后检查可达引用，允许弱索引中等待清扫的白色 Trace。SJ_GC_VERIFY_LOG=1 显示统计。 |
| `feature/ir-verifier` | JIT IR 校验 | af4139393d | 在汇编前检查 IR 引用、快照与屏障。识别上游 op2=0 的表写屏障，移除只适用于其他分支的字段检查。SJ_IR_VERIFY_LOG=1 显示统计。 |
| `feature/luac51` | Lua 5.1 字节码读写 | 7f0cb7f204 | loadstring、string.dump 与 lua_dump 使用 LuaQ。内部自带翻译器需要的扩展常量指令、长跳转和 arg 运行时。源码解析沿用原版语义。私有 LuaJIT 格式版本 0x82。仅加载可信字节码。 |
| `feature/constants` | 扩展常量池 | 5c2f35af14 | KEXT0–7，支持单函数超过 65535 个常量。不引入 LuaQ。私有原生字节码版本 0x81。原生格式无法保存扩展池，显式拒绝此类 dump。 |
| `feature/wide-jumps` | 长跳转 | a40c4d11f7 | 源码函数跳转超过 16 位有符号范围时插入中继跳转，无需更改虚拟机指令集。 |
| `feature/upvalues` | 160 个上值 | 78261714f8 | 扩展每个函数捕获的上值数，JIT 对超出 UREF 编码范围的访问回退解释器。 |
| `feature/bytecode-policy` | 按状态禁止二进制加载 | 45d86d8ab4 | 在 C 中通过 luajit.h 的 starvejit_set_disallow_bytecode(L,1) 禁止预编译块，传入 0 恢复。默认允许。 |
| `feature/namespace` | 模块命名空间隔离 | ce0f669006 | 改用 starvejit 和 starvejit.util 等模块名，不预载 ffi。不提供安全沙箱。 |
| `feature/vararg` | Lua 5.1 隐式 arg | 11bfc82564 | 为源码定义的变参函数建立 arg 表，支持 arg.n。原生 dump 不保存额外标志，建议使用源码。 |
| `feature/iteration` | Lua 5.1 表遍历顺序 | 9b146d3f40 | 调整哈希、扩容和 JIT 查找。改变散列策略，仅面向可信输入。单项测试验证代表性顺序。 |
| `feature/tailcall` | 尾调用调试栈 | d94af63cf2 | 恢复尾调用栈占位和环境查询语义，包含该实现所需的调试调度修改。未移植后期完整调用栈修复。 |
| `feature/debug-hooks` | 调试钩子与 JIT 调度 | 50c3eac728 | 开启调试钩子时清理已有 Trace 并抑制热调用录制。无需额外尾调用栈。 |
| `feature/random` | Lua 5.1 随机序列 | a653afdea2 | 使用 C 库 srand 和 rand，状态跨 Lua 状态共享。专项用例的首个值针对 glibc。 |
| `feature/minmax` | 最小值与最大值语义 | 7490221e60 | x64 解释器、JIT、常量折叠统一处理 NaN 和带符号零。 |
| `feature/msvcr90` | MSVCR90 浮点解析 | 99ab08dc99 | 内置纯 C 舍入算法，在十进制扫描路径默认启用，不依赖 Windows 动态库或运行时切换接口。 |
| `feature/exponent` | 超大指数解析 | 603e6b8655 | 处理指数溢出、下溢和零值，保留非法尾缀检查。 |
| `feature/lexer` | 未知转义兼容 | c17bb6c840 | Lua 5.1 模式下未知非数字转义保留转义字符本身。 |
| `feature/reader` | 空读取器回调兼容 | cbf8a5f365 | 首次读取为空时再次调用 reader，匹配 Lua 5.1 的前瞻行为。 |
| `feature/format` | 字符串格式化兼容 | e7b6523324 | 字符串格式参数遵守 Lua 5.1 类型检查，不隐式调用任意对象的 __tostring。 |
| `feature/stdlib51` | 标准库旧接口 | ec76907ea7 | 恢复 math.mod、string.gfind 及废弃的 table.setn 报错行为。保留上游其他扩展。 |

## 验证范围

Linux x86-64、GCC、静态构建。38 个分支通过各自的功能用例。见 feature-tests.log。性能类测试覆盖执行结果与压力场景，未测量加速比。仅使用受信任的测试输入。没有验证 Windows、ARM、其他构建模式或跨分支组合。

另外从 StarveJIT 88885cf9 的 tests/upstream/luajit 目录对每个虚拟机运行 `路径/luajit test.lua -ffi`。未套用 StarveJIT 的跳过清单。原始测试结果见 regression.tsv，编号仅在对应测试清单内有效。

- upstream 通过 406/409。282、284、285 为 lib/contents.lua 对 math、string、table 成员的检查。34 个功能分支与这个基线完全一致。
- stdlib51 通过 408/409，仅 table 成员检查失败。
- random 通过 405/409，额外失败项 196 检查随机分布。
- luac51 通过 405/409，额外失败项 210 要求 dump 后重新读取再 dump 的字节完全相同。
- namespace 改变了 jit 模块发现方式，测试框架仅选择 296 项，通过 291 项。失败项为 base、math、string、table、package.loaded 的成员检查。不能据此判断未选择的 JIT 用例。
- Method JIT 另外跑过原项目的组合测试。重启编译、表缓存、桥接脚本通过。core_osr 和 waves_soundness 要求额外尾调用栈，tree 要求调试钩子精确计数，独立移植未通过这些断言。组合测试用 jit 和 jit.util 作为 StarveJIT 名称的别名。

mjit-late 使用 STARVEJIT_MJIT=1 和 STARVEJIT_MJIT_HOTFUNC=4 重跑上述 6 个项目测试，结果相同。core_osr 第 316 行缺尾调用栈，tree 第 86 行丢失调用计数，waves_soundness 第 108 行栈层级不符。单独功能用例观察到 139 次缓存命中、2992 次 JIT 闭包构造，C 直连的 10000 次循环与一次回退合计执行 7 次包装函数。这些是单次验证结果，具体计数会变化。

## 未覆盖部分

以上是局部移植。完整后期 MJIT 调度、Win64 展开、C 重入与复杂对象 ABI、闭包专用分配、紧凑形状表与模板、机器码校验器、时间预算 GC 和完整调试栈仍未全部拆出。starvejit 保留完整 vm 源码，第一批 33 个分支未改动。
