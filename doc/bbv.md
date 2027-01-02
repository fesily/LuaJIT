# LuaJIT v2.1 的基本块多版本 JIT

BBV（Basic Block Versioning）按执行时遇到的类型为同一个基本块生成多个机器码版本。它与 Trace JIT 共用 Lua 虚拟机、栈、垃圾回收器及字节码格式。默认仍为 Trace JIT。可单独启用 BBV，也可试用 Trace 优先的混合模式。

## 构建和启用

在源码根目录运行以下命令。切换构建选项前先执行 `make clean`。

~~~sh
make -j4
make test-bbv
./src/luajit -jbbv program.lua
./src/luajit -jbbv=16,4 program.lua
~~~

- `-jbbv` 选用 BBV，首次开启时沿用 `-Ohotloop`（默认 56），每个字节码位置最多 4 个版本。
- `-jbbv=hybrid` 保留 Trace，允许 BBV 接管 Trace 多次录制失败后列入黑名单的入口。
- `-jbbv=16,4` 指定热点阈值和版本上限。`-jbbv=1` 适合检查短函数。`-jbbv=off` 切回 Trace JIT。
- 需要启用 JIT 和 GC64。支持 x64（POSIX、Windows）和小端 ARM64（POSIX，不含使用指针认证的 arm64e）。机器码使用 DynASM 生成。其他架构继续使用原有引擎。
- `make XCFLAGS=-DLUAJIT_DISABLE_BBV` 可以在构建时关闭 BBV。`jit.bbv.status()` 的第二个返回值说明当前构建是否包含此后端。

## 观察一个多态基本块

~~~lua
local bbv = require("jit.bbv")
local _, available = bbv.status()
assert(available)
bbv.on(1, 3)

local function choose(x, unused)
  if x then return 1 else return 0 end
end

assert(choose(false, 1) == 0)
assert(choose(false, "changed") == 0)
assert(choose(42) == 1)
assert(choose("abc") == 1)
assert(choose(nil) == 0)

for _, v in ipairs(bbv.versions(choose, 1)) do
  print(v.pc, v.id, v.slots[0] or "generic", v.hits)
end
bbv.off()
~~~

在默认的 x64 单数值构建上，预期输出如下。双数值构建中第二个版本显示 `integer`。

~~~text
1   1   false     2
1   2   number    1
1   3   generic   2
~~~

前两次调用只有未使用的第二个参数发生类型变化，复用同一版本。数值输入触发另一次编译。第三个版本是通用入口，可以同时处理字符串和 `nil`。在前两个专用版本中，入口检查通过后，编译器已经知道条件分支的方向。

## 类型推导和机器码

BBV 在扫描 LuaJIT 字节码时同步推导类型并调用 DynASM。它不生成 Trace 使用的 SSA 指令序列，也没有另一套独立的优化 IR。每个 `BBVVersion` 用 `in` 记录入口类型约束，用 `out` 记录当前已知的栈槽类型。普通专用版本在首次读取未改写的输入槽时观察实际类型，入口检查保证后续执行满足这一假设。

例如 `local y = x + 1` 后接 `return y * 2`，输入为浮点数时，编译器从加法推导出 `y` 为浮点数，乘法可以复用此结论。对于 `t.x`，表的类型无法说明字段值的类型。编译器先把读取结果标记为未知，再在使用处检查，或拆分基本块观察新值。前驱出口的类型已经蕴含后继全部约束时，跳转可略过后继的入口检查。`guards` 只统计入口约束，不包含块内检查。

## 混合模式（实验性）

通过 `jit.bbv.hybrid()`、`-jbbv=hybrid` 或 C API 的 `LUAJIT_MODE_HYBRID | LUAJIT_MODE_ON` 选择混合模式。普通入口继续使用 Trace 的热点计数、录制和惩罚机制。已有 Trace 保留。录制器在多次失败后把入口改成 `IFORL`、`IITERL`、`ILOOP` 或 `IFUNCF` 时，VM 才在相应位置尝试 BBV。显式调用 `jit.off(f)` 的函数仍禁用编译。启用调试钩子或正在录制时，BBV 让出分派。

两个编译器通过标准 Lua 栈帧和字节码 PC 交接。同一函数的不同循环可分别使用两种机器码。遇到普通循环入口或已编译的 Trace 入口时，BBV 把控制权交还 VM。发布根 Trace 或调用 `jit.on(f)` 恢复被禁用的入口时，对应原型的旧块缓存会失效。当前没有从 BBV 热边主动升层、改写 Trace 的侧出口或跨编译器直接跳转。

`jit.bbv.stats().hybrid` 表示选中了混合模式。`mapped` 和 `trace_mapped` 分别统计 BBV 和 Trace 映射的机器码字节。Trace 优先使用 `maxmcode` 预算，必要时回收 BBV 原型。BBV 只从剩余额度分配新页。Trace 自身的分配规则仍适用，建议 `maxmcode` 不小于 `sizemcode`。

## 引擎控制

`require("jit.bbv")` 与 `jit.bbv` 是同一张表。一个状态中的所有协程共享所选引擎和缓存。

| 接口 | 含义 |
| --- | --- |
| `bbv.on([hotloop [, maxversions]])` | 选择并开启 BBV。从 Trace 模式切换时先清除已有 Trace。若后端不可用或无法切换，抛出错误。 |
| `bbv.hybrid()` | 开启混合模式。保留已有 Trace，切换模式时清除旧的 BBV 版本。 |
| `bbv.off()` | 释放 BBV 代码，切回 Trace，保留全局开关状态。 |
| `bbv.flush()` | 清除 BBV 代码、版本和计数，不改变当前选择。 |
| `bbv.status()` | 返回 `enabled, available`。前者表示当前已选择且开启 BBV，后者表示构建支持。 |
| `jit.off()` / `jit.on()` | 暂停或恢复当前选中的引擎。`jit.status()` 的附加字符串 `bbv` 表示单独使用 BBV，`hybrid` 表示混合模式。 |
| `jit.off(f)` / `jit.on(f)` | 禁止或允许函数原型参与编译。禁止时释放对应版本。原有递归参数同样适用。 |
| `jit.flush(f)` / `jit.flush()` | 分别清除指定原型的代码或清空所有编译缓存。`jit.flush(traceno)` 仍针对 Trace。 |

`hotloop` 可取 -1 至 65535。-1 表示跟随 `jit.opt.start("hotloop=…")`，0 和 1 都会在首次探测时尝试编译。BBV 使用独立的散列计数器，阈值是近似值，计数可能因碰撞而提前或延后。混合模式由 Trace 判断热度，BBV 无需再次预热。`maxversions` 可取 1 至 16，包含最后一个通用版本。设为 1 即只使用通用入口。省略参数会沿用当前设置。改变任一设置或在 BBV 模式下改变 `maxmcode` 会清空块缓存。

C 宿主可以在打开标准库之前调用 `luaJIT_setmode`。此时还没有通过 `luaopen_jit` 探测的可选 CPU 指令集，依赖这些指令的操作会保守地回到虚拟机。

~~~c
#include "lua.h"
#include "luajit.h"

int enable_bbv(lua_State *L)
{
  return luaJIT_setmode(L, 0, LUAJIT_MODE_BBV | LUAJIT_MODE_ON);
}
~~~

成功返回 1，无法切换时返回 0。将 `LUAJIT_MODE_ON` 换成 `LUAJIT_MODE_FLUSH` 或 `LUAJIT_MODE_OFF` 可清空 BBV 缓存或退出 BBV 模式。全局暂停使用 `LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF`。

## 读取编译结果

`bbv.versions(func [, pc])` 按字节码位置和创建顺序列出当前缓存中属于该 Lua 函数原型的版本。`pc` 与 `jit.util.funcbc` 的编号一致，函数头之后第一条指令为 1。`id` 在每个 `pc` 内从 1 开始。缓存回收后编号可以复用。

| 字段 | 含义 |
| --- | --- |
| `slots`、`guards` | 输入类型约束的稀疏表及其数量。栈槽从 0 开始编号，布尔值区分 `true` 与 `false`。 |
| `generic`、`deferred` | 通用上下文，以及是否在产生新值后拆块以观察该值。 |
| `regin`、`regout`、`carried` | 栈槽位图。前两者分别表示入口预装、出口仍有效的浮点寄存器，最后一个表示跨过当前块的数值类型信息。 |
| `hits`、`nins`、`size` | 进入版本主体的次数、编译的指令条数及机器码字节数。测试指令和其后跳转按一个操作计。只做类型检查后回退的版本可有 0 个操作。 |

`bbv.mcode(func, pc [, id])` 返回机器码字节串的副本、编译地址及入口类型检查之后的字节偏移。`id` 默认为 1。未找到版本或使用 `LUAJIT_DISABLE_JITUTIL` 时没有返回值。地址只用于反汇编，缓存失效后不再有效。生成的代码依赖虚拟机寄存器和当前栈帧，不能作为普通 C 函数调用。

`bbv.stats()` 返回开关与配置，以及下列统计。全局清空会重置累计计数，回收单个函数不会重置累计计数。

| 类别 | 字段及口径 |
| --- | --- |
| 编译 | `compiled` 为成功发布的版本总数。`generic` 与 `deferred` 分别统计通用和延迟特化版本。`failures` 统计资源不足等编译失败。 |
| 执行 | `entries` 统计达到热点阈值的 VM 入口探测，`executed` 统计实际进入的版本主体。`misses` 是入口检查未命中次数，一个调用可能未命中多个版本。 |
| 链接 | `links` 统计建立的控制流链接。`direct` 可略过目标类型检查，`reglinks` 还可以沿用寄存器。`returns` 是命中返回缓存的次数，`tailcalls` 是原生复用栈帧的尾调用次数。 |
| 退出 | `exits` 统计运行时检查失败。`fallbacks` 统计已编译前缀末尾的显式解释器回退。未编译入口直接交给 VM，不计入这两项。`backoffs` 统计短路径临时退避次数。 |
| 容量 | `protos`、`blocks`、`versions` 是当前缓存的原型、入口和版本数。`bytes` 是有效代码字节数，`mapped` 是已映射代码页的字节数，`metadata` 是缓存元数据的字节数，不含状态结构和复用的 DynASM 工作区。`maxmcode` 的单位为 KiB。`evictions` 统计因空间不足淘汰的原型数。 |

## 编译、链接及退出

1. `lj_dispatch.c` 在 BBV 模式下替换函数头和循环入口的动态分派。`vm_x64.dasc` 与 `vm_arm64.dasc` 负责热度探测、入口缓存、慢路径解析和精确恢复。BBV 不向字节码写入跳转地址。
2. `lj_bbv.c` 为每个遇到的原型创建跳转目标位图。遇到分支、跳转目标、调用、返回或 32 个操作时结束基本块。条件边首次执行时各自解析，未走过的路径无需预编译。
3. `lj_bbv_emit.h` 和两个 `lj_bbv_*.dasc` 后端将字节码直接编译成本机指令。首次读取未修改的栈槽时可以从当前帧识别类型。读取表字段等操作产生的值暂时未知，使用时就地检查或在下一块观察。直连边只在出口事实蕴含目标的全部入口条件时跳过检查。
4. 每个版本有三处可进入的位置，依次执行入口类型检查、浮点寄存器预装和块主体。前驱已满足输入约束时可省略第一步，寄存器也匹配时还可省略第二步。分支可以传递未改写的数值类型，首个版本记录这些附加约束，后续版本不强制继承。
5. 类型不匹配时，先尝试同一位置的其他版本，必要时创建版本。达到上限前保留最后一个位置给通用入口，它使用局部检查或解释器回退来限制代码增长。链接更新只改写数据，不改写运行中的机器码。
6. 每个字节码边界的 Lua 栈保存可恢复的值。数值溢出、类型转换、元方法或需要 GC 屏障等情况，从当前尚未执行的指令返回 VM，之前的副作用不会重放。
7. 调用使用标准 Lua 帧。共享调用入口检查当前函数头、钩子、栈容量和实参数量。满足条件的定参 Lua 函数直接进入热点探测，其他调用通过 VM 分派。返回缓存按 Lua 返回 PC 精确匹配，并在返回后重新检查调用方输入类型。协程挂起时不保存需要长期有效的机器码返回地址。

## 适用范围与限制

- 原生路径覆盖常量和移动、数值四则运算与取模、位运算、比较和短路表达式、循环与迭代、数组和字符串键访问、全局变量、长度、上值、函数调用、常规帧的 Lua 尾调用、定长可变参数读取以及最多四个结果的短返回。实际覆盖依赖操作数类型和平台，例如 x64 原生浮点取模需要 SSE4.1。
- 新建表、扩容、创建闭包、拼接字符串、调用元方法、开放数量的可变参数读取和复杂返回等路径由 VM 完成。回到解释器后可在后续函数或循环入口重新进入 BBV。若同一入口多次只执行一两个块就退出，会暂缓探测，避免在 VM 和机器码之间频繁来回。
- 启用调试钩子时优先使用原有虚拟机分派。每个块会轮询钩子，异步中断和采样可在块边界生效。`jit.util.traceinfo`、`-jv` 和 `-jdump` 观察的是 Trace 编译器。验证 BBV 时使用 `bbv.versions`、`bbv.stats` 和 `bbv.mcode`。
- 代码按函数原型分配，默认沿用 LuaJIT 的写入和执行权限切换策略。编译只在控制权已交回 VM 时更改代码页权限。预算受 `-Omaxmcode` 约束，默认 2048 KiB。预算不足时用已有命中计数进行第二次机会淘汰，正在解析的原型不会被淘汰。单个原型超过预算或系统分配失败时回到解释器。元数据预算为代码预算的 8 倍。
- 缓存弱引用原型。原型释放、`jit.flush(f)` 和 `jit.off(f)` 都会撤销相关入口和机器码。原生分支链接只存在于同一原型内，跨函数返回缓存可以随时丢弃。

## 验证和测量

~~~sh
make test-bbv
./src/luajit test/bbv_diff.lua 10000 937
./src/luajit test/bbv_poly.lua 10000 8761
./src/luajit test/bbv_bench.lua 5000000 7
~~~

`test/bbv.lua` 覆盖版本上限、类型变化、分支、调用、元方法、协程、调试钩子、缓存压力和引擎切换。`test/bbv_diff.lua` 用确定性种子生成函数，将 BBV 的每个结果与关闭 JIT 的独立函数副本逐项比较，包括 NaN 和有符号零。`test/bbv_poly.lua` 重点检查混合类型、短路表达式、跨分支合流和表写入的副作用。两组差分测试的第二个参数均为种子。

`test/bbv_api.c` 测试多状态隔离、提前启用、逐个内存分配失败点的恢复，以及 POSIX 上的异步中断。交叉编译时可通过 `TEST_RUNNER` 指定测试执行器。

`test/bbv_bench.lua` 对解释器、BBV、Trace 和混合模式校验结果并打印热运行中位数。`hybrid blocks` 统计混合模式计时期间实际执行的 BBV 块数。高频元方法和频繁退出可能抵消收益，选择引擎前应在目标负载上测量。

`test/bbv_hybrid.lua` 降低录制上限以验证两种引擎交接、缓存失效和代码页淘汰。另可用默认录制上限运行下面的压力测试。它刻意生成一个含 4200 条加法的超长循环，结果只适用于这类录制失败的场景。

~~~sh
for mode in trace hybrid bbv; do
  ./src/luajit test/bbv_hybrid_bench.lua "$mode" 25000 7
done
~~~
