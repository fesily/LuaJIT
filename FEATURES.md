# StarveJIT 功能分支

目录中的 33 个功能分支 的唯一父提交都是官方 [LuaJIT 2.1 b82d612f](https://github.com/LuaJIT/LuaJIT/commit/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180)。starvejit/feature/upstream 保存该基线，starvejit/feature/full 保存原仓库 [88885cf9 的 vm/](https://github.com/f1sherb0y/StarveJIT/tree/88885cf9eed7fe84195a353a3eeb46c8232f019a/vm) 全量实现。starvejit/feature/index 只添加说明、复测工具和结果。

## 使用

从 GitHub 克隆时，其他分支在 origin 下。以下命令在独立目录编译一个功能，不影响原工作树。

```sh
git clone -b starvejit/feature/index https://github.com/fesily/luajit.git ports
cd ports
git branch -r
git worktree add --detach ../vm-gc origin/starvejit/feature/gengc
cd ../vm-gc
make -C src -j4 BUILDMODE=static
sh features/gengc/test.sh
src/luajit -e 'print(jit.version)'
```

若已经有干净的上游检出，可在其中执行以下命令。

```sh
git fetch https://github.com/fesily/luajit.git refs/heads/starvejit/feature/gengc
git switch -c my-gc FETCH_HEAD
```

在 starvejit/feature/index 根目录运行 `python3 verify-features.py gengc pic` 可自动导出、构建并验证指定分支。省略名称可跑全部。每个分支的 features/功能名/ 下有单独的使用说明、来源、授权和测试。不要在未经清理的不同虚拟机分支之间复用构建产物。分支可单独使用，组合时仍可能存在源码冲突、GC 屏障、ABI 或字节码格式差异。

## v4 归并记录

以 StarveJIT 88885cf9 为参照，比较 v3 全部 37 个分支相对 upstream 的源码增量、入口及测试。未发现另一份完整的 MJIT 式版本副本。以下四组按功能归并，均保留原来的两组测试，默认配置分别启动新进程运行。被替换的 8 个提交在 starvejit/feature/archive/v3/ 下，v2 的 MJIT 版本在 starvejit/feature/archive/v2/ 下。

| 当前分支 | 合入的旧分支 | 可选构建参数 | 该配置的测试文件 |
| --- | --- | --- | --- |
| starvejit/feature/vararg | vararg-trace | XCFLAGS=-DSJ_NO_IMPLICIT_ARG | vararg-trace.lua |
| starvejit/feature/tailcall | debug-hooks | SJ_HOOKS_ONLY=1 | debug-hooks.lua |
| starvejit/feature/msvcr90 | exponent | XCFLAGS=-DSJ_NO_MSVCR90 | exponent.lua |
| starvejit/feature/closures | upvalues | XCFLAGS=-DSJ_ORIGINAL_UV_LIMIT | test.lua |

可选参数追加到干净工作树的 make 命令。然后执行 `src/luajit features/分支名/测试文件`。默认配置可在索引分支执行以下命令。

```sh
python3 verify-features.py vararg tailcall msvcr90 closures
```

### 保持独立的功能

- luac51 读写 LuaQ。它内置翻译所需的变参和常量支持，源码编译器仍沿用原版语义。constants、wide-jumps 和 vararg 可分别用于源码编译，无需切换为 LuaQ。
- eviction 决定何时淘汰冷 Trace，mcode 负责机器码空间分配和回收。二者各有独立的触发条件和测试。
- slab 管理小对象，warm-alloc 缓存内置分配器的空闲段。gengc 改变垃圾收集策略。
- shapes 缓存表字段位置，pic 处理多态调用。MJIT 的字段缓存属于 Tier 1 内部路径。
- 字节码、GC 和 IR 校验分别运行于不同阶段，可以单独启用。lexer 和 reader 分别改变转义规则与输入回调行为。

## 功能目录

| 分支 | 功能 | 提交 | 使用说明与范围 |
| --- | --- | --- | --- |
| `starvejit/feature/mjit` | Method JIT（含后期优化） | 07fdacd40e | 固定参数 Tier 1，含重新启用修复。Linux x64 GC64 单数值模式，使用可读写执行代码区。移植最新版 GGET、GSET、TGETS、TSETS 的按站点缓存思路，共享 x64 探测代码，核对 hmask 和真实键，沿用原来的 nil、元方法和写屏障路径。移植跳转目标处寄存器失效、常量和 MOV 的 RAX 复用及 JLOOP 原指令恢复。 |
| `starvejit/feature/direct-call` | C 叶子函数直连 | 469b38cb8e | 采用最新版 SJDirectCFuncDesc 和 starvejit_register_direct_cfunc 接口的受限子集。已注册的纯函数可走 IR_CALLXS，按精确参数数目识别无上值 C 闭包，支持 double、受检查的 int32、布尔值、参数重排，返回单个 double。 |
| `starvejit/feature/closures` | 闭包录制与上值支持 | 11c2d82633 | 保留 FNEW、UCLO 录制、循环捕获分析和关闭上值的读写屏障。每个函数最多 160 个上值，超出 JIT 编码范围时回退解释器。使用 XCFLAGS=-DSJ_ORIGINAL_UV_LIMIT 可保留原版 60 个上值上限。 |
| `starvejit/feature/shapes` | 表形状缓存 | 21f4d2bc4c | 移植最新版形状池、迁移图、键槽索引和 GC 标记。保留原版 Node 布局，C 路径检查共享槽提示，x64 解释器 TGETS 检查最近添加的键。每次均验证边界与实际键，失配使用普通哈希查询。 |
| `starvejit/feature/mcode` | 机器码子分配器 | 06cc217f71 | 移植最新版 lj_mcode.c 的 slab、分桶空闲块、相邻区间合并、空页回收和大页策略。跟踪机器码及常量池的实际范围，Trace 被 GC 回收时归还空间。 |
| `starvejit/feature/pic` | 多态内联缓存 | e644a49f71 | 针对多种方法目标和异构表布局，使用上游机器码生命周期，独立于冷 Trace 回收。 |
| `starvejit/feature/eviction` | 冷 Trace 选择性回收 | 42562ccd42 | 达到 maxtrace 或 maxmcode 上限时按活跃度回收。未合入后期机器码子分配器。 |
| `starvejit/feature/band-fold` | 按位与比较折叠 | 2aabb38bcc | 复用上游 IR 中支配当前测试的位掩码条件。 |
| `starvejit/feature/string-case` | 字符串大小写快速路径 | 4f502d433d | JIT 录制 lower 和 upper 时，无需转换就直接返回原字符串。 |
| `starvejit/feature/table-remove` | 数组删除快速路径 | 50f00b2560 | 使用 C 实现和 memmove 移动元素。缺少专用 IR 别名分析时回退到 C 调用，未启用后期专用 recorder。 |
| `starvejit/feature/patterns` | 字符串模式匹配 | b1312fe2e6 | 对结尾否定字符类和单字节 gsub 做快速匹配，保留上游递归上限。 |
| `starvejit/feature/gengc` | 分代垃圾回收 | fdb609a848 | 包含年轻代、脏字符串桶、老年代写屏障、Trace 标记与年轻代容量修复。未包含后期时间预算策略。 |
| `starvejit/feature/slab` | 小对象 Slab 分配 | 9535ebc58a | 22 种尺寸，最大 1536 字节。完整 GC 时整理内存，关闭状态时释放块。无预分配大页池。 |
| `starvejit/feature/warm-alloc` | 分配器缓存 | 3c1a208619 | 内置分配器保留最多 32 MiB 空闲段。使用系统分配器时不生效。测试覆盖分配和回收，未量化性能。 |
| `starvejit/feature/profiler` | 原生性能分析器 | 9afd10d613 | 调用 require("jit.profiler")，提供计时、区域、帧、GC 和 Trace 统计。缺少分代 GC 和 PIC 时对应统计为零，不包含外部游戏采样或后期分配追踪。 |
| `starvejit/feature/bc-verifier` | 字节码结构校验 | 8ac94b5886 | 编译源码和读取原生字节码时检查。适配原版 goto 的 -1 标记和 UCLO 到 RETM 的合法连续执行。SJ_BC_VERIFY_LOG=1 显示统计。 |
| `starvejit/feature/gc-verifier` | GC 对象图校验 | 8add4e68bc | 在原子标记后检查可达引用，允许弱索引中等待清扫的白色 Trace。SJ_GC_VERIFY_LOG=1 显示统计。 |
| `starvejit/feature/ir-verifier` | JIT IR 校验 | af4139393d | 在汇编前检查 IR 引用、快照与屏障。识别上游 op2=0 的表写屏障，移除只适用于其他分支的字段检查。SJ_IR_VERIFY_LOG=1 显示统计。 |
| `starvejit/feature/luac51` | Lua 5.1 字节码读写 | 7f0cb7f204 | loadstring、string.dump 与 lua_dump 使用 LuaQ。内部自带翻译器需要的扩展常量指令、长跳转和 arg 运行时。源码解析沿用原版语义。私有 LuaJIT 格式版本 0x82。仅加载可信字节码。 |
| `starvejit/feature/constants` | 扩展常量池 | 5c2f35af14 | KEXT0–7，支持单函数超过 65535 个常量。不引入 LuaQ。私有原生字节码版本 0x81。原生格式无法保存扩展池，显式拒绝此类 dump。 |
| `starvejit/feature/wide-jumps` | 长跳转 | a40c4d11f7 | 源码函数跳转超过 16 位有符号范围时插入中继跳转，无需更改虚拟机指令集。 |
| `starvejit/feature/bytecode-policy` | 按状态禁止二进制加载 | 45d86d8ab4 | 在 C 中通过 luajit.h 的 starvejit_set_disallow_bytecode(L,1) 禁止预编译块，传入 0 恢复。默认允许。 |
| `starvejit/feature/namespace` | 模块命名空间隔离 | ce0f669006 | 改用 starvejit 和 starvejit.util 等模块名，不预载 ffi。不提供安全沙箱。 |
| `starvejit/feature/vararg` | Lua 5.1 变参与展开录制 | b2bec0317f | 包含隐式 arg 表、arg.n 和顶层 Trace 变参多返回值展开。保留缺失参数和槽位清理逻辑。原生 dump 不保存额外标记，请用源码加载。仅需要展开优化时可用 XCFLAGS=-DSJ_NO_IMPLICIT_ARG。 |
| `starvejit/feature/iteration` | Lua 5.1 表遍历顺序 | 9b146d3f40 | 调整哈希、扩容和 JIT 查找。改变散列策略，仅面向可信输入。单项测试验证代表性顺序。 |
| `starvejit/feature/tailcall` | 尾调用栈与调试钩子 | c981027e64 | 保留尾调用占位和环境查询，启用钩子时清理 Trace 并抑制热调用录制。移植内置函数计数、行钩子及缺省参数修复。未引入游戏 C 调用重入和 MJIT 虚拟栈。 |
| `starvejit/feature/random` | Lua 5.1 随机序列 | a653afdea2 | 使用 C 库 srand 和 rand，状态跨 Lua 状态共享。专项用例的首个值针对 glibc。 |
| `starvejit/feature/minmax` | 最小值与最大值语义 | 7490221e60 | x64 解释器、JIT、常量折叠统一处理 NaN 和带符号零。 |
| `starvejit/feature/msvcr90` | 浮点解析与超大指数 | ab80580995 | 十进制使用纯 C MSVCR90 舍入。扫描器对超大指数处理溢出、下溢、符号零及非法尾缀，已饱和结果跳过二次舍入。仅需要指数修复时可用 XCFLAGS=-DSJ_NO_MSVCR90。 |
| `starvejit/feature/lexer` | 未知转义兼容 | c17bb6c840 | Lua 5.1 模式下未知非数字转义保留转义字符本身。 |
| `starvejit/feature/reader` | 空读取器回调兼容 | cbf8a5f365 | 首次读取为空时再次调用 reader，匹配 Lua 5.1 的前瞻行为。 |
| `starvejit/feature/format` | 字符串格式化兼容 | e7b6523324 | 字符串格式参数遵守 Lua 5.1 类型检查，不隐式调用任意对象的 __tostring。 |
| `starvejit/feature/stdlib51` | 标准库旧接口 | ec76907ea7 | 恢复 math.mod、string.gfind 及废弃的 table.setn 报错行为。保留上游其他扩展。 |

## 验证范围

Linux x86-64、GCC、静态构建。33 个分支通过各自的功能用例。见 feature-tests.log。性能类测试覆盖执行结果与压力场景，未测量加速比。仅使用受信任的测试输入。没有验证 Windows、ARM、其他构建模式或跨分支组合。

另外从 StarveJIT 88885cf9 的 tests/upstream/luajit 目录对每个虚拟机运行 `路径/luajit test.lua -ffi`。未套用 StarveJIT 的跳过清单。原始测试结果见 regression.tsv，编号仅在对应测试清单内有效。

- upstream 通过 406/409。282、284、285 为 lib/contents.lua 对 math、string、table 成员的检查。29 个功能分支与这个基线完全一致。
- stdlib51 通过 408/409，仅 table 成员检查失败。
- random 通过 405/409，额外失败项 196 检查随机分布。
- luac51 通过 405/409，额外失败项 210 要求 dump 后重新读取再 dump 的字节完全相同。
- namespace 改变了 jit 模块发现方式，测试框架仅选择 296 项，通过 291 项。失败项为 base、math、string、table、package.loaded 的成员检查。不能据此判断未选择的 JIT 用例。
- Method JIT 另外跑过原项目的组合测试。重启编译、表缓存、桥接脚本通过。core_osr 和 waves_soundness 要求额外尾调用栈，tree 要求调试钩子精确计数，独立移植未通过这些断言。组合测试用 jit 和 jit.util 作为 StarveJIT 名称的别名。

上述 MJIT 项目测试使用 STARVEJIT_MJIT=1 和 STARVEJIT_MJIT_HOTFUNC=4。core_osr 第 316 行缺尾调用栈，tree 第 86 行丢失调用计数，waves_soundness 第 108 行栈层级不符。单独功能用例观察到 139 次缓存命中、2992 次 JIT 闭包构造，C 直连的 10000 次循环与一次回退合计执行 7 次包装函数。这些是单次验证结果，具体计数会变化。

## 未覆盖部分

以上是局部移植。完整后期 MJIT 调度、Win64 展开、C 重入与复杂对象 ABI、闭包专用分配、紧凑形状表与模板、机器码校验器、时间预算 GC 和完整调试栈仍未全部拆出。starvejit 保留完整 vm 源码，本轮更新四个功能分支，其他 29 个沿用 v3 的提交。
