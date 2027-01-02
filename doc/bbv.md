# LuaJIT v2.1 的基本块多版本 JIT

BBV（Basic Block Versioning）按执行时遇到的类型为同一个基本块生成多个机器码版本。它与 Trace JIT 共用 Lua 虚拟机、栈、垃圾回收器及字节码格式。默认引擎仍为 Trace JIT。BBV 可以独立运行，也可以在 Trace 录制前后参与执行。

## 构建和启用

在源码根目录运行以下命令。切换构建选项前先执行 `make clean`。

~~~sh
make -j4
make test-bbv
./src/luajit -jbbv=tiered program.lua
./src/luajit -jbbv=tiered,8,4 -Ohotloop=56 program.lua
~~~

| 模式 | 命令行 | 执行策略 |
| --- | --- | --- |
| Trace | 无附加参数，或 `-jbbv=off` | 原版热点计数、录制和优化。 |
| 分层 | `-jbbv=tiered[,warmup[,maxversions]]` | 较早使用 BBV，热点达到 Trace 阈值时转交录制。两级默认阈值为 8 和 56。 |
| 混合 | `-jbbv=hybrid` | 保留 Trace，仅在反复录制失败并列入黑名单的入口尝试 BBV。 |
| 独立 BBV | `-jbbv[=hotloop[,maxversions]]` | 单独使用块编译器。默认跟随 `-Ohotloop`，每处最多 4 个版本。`-jbbv=1` 适合检查短函数。 |

分层和混合模式均为实验功能。短循环可能在编译成本摊平之前就结束。多数时间已经在 Trace 内运行的程序可先使用默认配置。频繁录制失败时可以比较混合与分层模式。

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

## 块 IR 和类型推导

BBV 使用独立的、带类型的块级中间表示。每个版本有一段最多 32 条操作的直线 IR，栈槽直接对应 Lua 帧中的位置。测试与随后的跳转共用一个终结操作。Trace 继续使用自己的 SSA IR，以及原有的循环优化、录制和机器码后端。两种 IR 之间没有转换步骤。

`lj_bbv_record.h` 记录操作，`lj_bbv_reg.h` 选择寄存器和可以提前加载的数值常量，`lj_bbv_emit.h` 调用 x64 或 ARM64 的 DynASM 后端。IR 默认只在编译期间存在。可以在新版本编译前开启保留。

~~~lua
local b = require("jit.bbv")
jit.off(true)
b.on(1, 4)
b.keepir(true)

local function calc(x)
  local y = x + 1.25
  return y * 2.5
end

assert(calc(3.5) == 11.875)
local v = b.versions(calc, 1)[1]
print(v.slots[0], v.guards, v.elided)
for _, ins in ipairs(b.ir(calc, 1)) do
  print(ins.pc, ins.op, ins.type)
end
b.keepir(false)
b.off()
~~~

这次调用的入口只有一个 `number` 检查。IR 依次是 `ADD number`、`MUL number` 和 `RET unknown`。加法推导出 `y` 的类型，乘法沿用它。返回操作没有定义新的栈槽。Lua 调用方可以接收寄存器中的结果。C 帧或复杂返回需要经 VM 处理，退出代码会先恢复栈。

`BBVVersion.in` 表示入口约束，`out` 表示块内已知类型。未接触的输入槽可以从当前栈帧观察类型。读表得到的值暂时未知，使用处会增加检查，或拆块后观察新值。编译器不能把读表前同一位置保存的旧值当作新值的类型证据。类型足以决定真假时，测试可以折叠成单个跳转。

双数值模式区分带标记的 32 位整数与双精度浮点数。整数运算可以直接比较有符号整数，发生溢出时保留两侧原值，由 VM 继续处理。对整数与正的 2 的幂次常量取模，IR 可将 `x % 8` 等操作专门化为 `MODPOW2`，用低位掩码计算。结果表示遵循对应平台的 VM，x64 为双精度数，ARM64 为整数。

例如 `t.x = t.x + y`，当下一条浮点运算需要检查读表结果时，优化器可把这次检查移到加载处，直接从表中读入浮点寄存器。只有旧值通过检查、表与键都未改写、运算成功且新值为数值时，紧随的写表才可复用元素地址。失败时会在原始读操作或运算处恢复。若元方法对表进行了扩容，VM 会重新确定写入位置。连续的同键数值写入和读取还可折叠为一次栈槽移动。

## 分层执行和混合执行

在独立进程里运行以下例子。它在升层前后执行同一个函数，检查结果以及两个编译器的计数。

~~~lua
local b = require("jit.bbv")
jit.off(true)
jit.flush()
b.tiered(4, 4)
jit.opt.start("hotloop=56")

local function sum(n)
  local s = 0.5
  for i=1,n do s = s+i end
  return s
end

assert(sum(12) == 78.5)
local warm = b.stats()
assert(warm.executed > 0 and warm.promotions == 0)
assert(sum(300000) == 45000150000.5)
local hot = b.stats()
assert(hot.handoffs > 0 and hot.promotions > 0)
assert(sum(300000) == 45000150000.5)
assert(b.stats().executed == hot.executed)
print(warm.executed, hot.executed, hot.handoffs, hot.promotions)
~~~

1. 分层模式分别维护 BBV 预热计数和 LuaJIT 原有的 Trace 热点计数。普通定参函数在头部经过 VM 的热调用探测。BBV 生成的 `FORL`、`ITERL` 和 `LOOP` 在执行副作用前扣减与 VM 相同的 Trace 计数。专用的 `ITERN` 路径仍由 VM 处理。
2. Trace 计数下溢时，BBV 撤销本次扣减，将寄存器中最新的值恢复到 Lua 帧，并从相同的字节码 PC 交给 VM。这样由原处理程序准确计数一次并进入正常录制流程。相同指令上的检查失败也会撤销扣减。先达到 Trace 阈值时可能直接进入录制。
3. 录制过程中暂停 BBV 探测。成功发布根 Trace 后，改写过字节码的原型会清除旧 BBV 版本，其他原型可继续使用。撤销根 Trace、进入黑名单和重新启用该原型时也会处理失效。Trace 录制中止时沿用原重试惩罚，期间 BBV 可以运行。对应入口被列入黑名单后，BBV 不再为其触发录制。
4. 混合模式保留普通入口的原始行为。只有 Trace 将入口改成 `IFORL`、`IITERL`、`ILOOP` 或 `IFUNCF` 后，VM 才会在该位置尝试 BBV。显式 `jit.off(f)` 的原型始终排除在外。

### Trace 的侧出口

分层模式保留原有的侧轨迹录制和链接。侧轨迹达到 `maxside` 或耗尽 `tryside` 重试次数时，LuaJIT 可生成一个恢复快照后返回解释器的短 Trace。分层模式在编译这个短 Trace 时，检查退出位置是否适合交给 BBV。如果前 4 条操作中遇到表访问，或开头至少有 4 条连续的移动、数值运算、常量或上值操作，就可以在恢复 Lua 帧后执行 BBV 探测。较短的简单路径直接交给 VM。该筛选是启发式优化。入口为调用、返回或依赖多返回值的操作时不使用这条路径。

探测使用 BBV 的预热计数、版本缓存和类型检查。在 BBV 到达已改写的 `JFORI`、`JFORL`、`JITERL` 或 `JLOOP` 时，先写回待提交的值，再让 VM 按原字节码进入 Trace。此类交接不会触发短路径降温。切换引擎或打开钩子后，已生成的侧出口会依据当前分派模式跳过 BBV。切换前已存在的普通 Trace 不会被重编译。即使 `jit.util.traceinfo(id).linktype` 为 `"interpreter"`，仍可通过 `sideprobes` 确认是否启用了这种交接。

两种组合模式均保留已有 Trace，可在同一函数中运行不同编译器生成的循环。交接使用标准 Lua 栈和字节码 PC，不在任一引擎的机器码中嵌入另一引擎的代码地址。Trace 优先使用 `maxmcode` 预算，必要时回收 BBV 原型。BBV 只从剩余额度分配新页。Trace 自身的分配规则仍适用，建议 `maxmcode` 不小于 `sizemcode`。

## 引擎控制

`require("jit.bbv")` 与 `jit.bbv` 是同一张表。一个状态中的所有协程共享所选引擎和缓存。

| 接口 | 含义 |
| --- | --- |
| `bbv.on([hotloop [, maxversions]])` | 选择并开启 BBV。从 Trace 模式切换时先清除已有 Trace。若后端不可用或无法切换，抛出错误。 |
| `bbv.tiered([warmup [, maxversions]])` | 开启分层模式。保留已有 Trace。默认 `warmup` 为 8，0 和 1 都会在首次探测时尝试编译。 |
| `bbv.hybrid()` | 开启混合模式。保留已有 Trace，切换模式时清除旧的 BBV 版本。 |
| `bbv.off()` | 释放 BBV 代码，切回 Trace，保留全局开关状态。 |
| `bbv.flush()` | 只清除 BBV 代码、版本和计数。保留 Trace、其惩罚计数及当前模式。 |
| `bbv.status()` | 返回 `enabled, available`。前者表示当前已选择且开启 BBV，后者表示构建支持。 |
| `jit.off()` / `jit.on()` | 暂停或恢复当前选中的引擎。`jit.status()` 的附加字符串 `bbv` 表示单独使用 BBV，`hybrid` 表示混合模式，`tiered` 表示分层模式。 |
| `jit.off(f)` / `jit.on(f)` | 禁止或允许函数原型参与编译。禁止时释放对应版本。原有递归参数同样适用。 |
| `jit.flush(f)` / `jit.flush()` | 分别清除指定原型的代码或清空所有编译缓存。`jit.flush(traceno)` 仍针对 Trace。 |

`hotloop` 可取 -1 至 65535。-1 表示跟随 `jit.opt.start("hotloop=…")`，0 和 1 都会在首次探测时尝试编译。`warmup` 可取 0 至 65535。BBV 使用独立的散列计数器，阈值是近似值，计数可能因碰撞而提前或延后。混合模式由 Trace 判断热度，BBV 无需再次预热。`maxversions` 可取 1 至 16，包含最后一个通用版本。设为 1 即只使用通用入口。独立和分层模式的预热值分开保留，三个 BBV 模式共享版本上限。省略参数会沿用当前设置。改变这些设置、切换模式或在 BBV 启用时改变 `maxmcode` 会清空块缓存。

C 宿主可以在打开标准库之前调用 `luaJIT_setmode`。此时还没有通过 `luaopen_jit` 探测的可选 CPU 指令集，依赖这些指令的操作会保守地回到虚拟机。

~~~c
#include "lua.h"
#include "luajit.h"

int enable_tiered(lua_State *L)
{
  return luaJIT_setmode(L, 0, LUAJIT_MODE_TIERED | LUAJIT_MODE_ON);
}
~~~

独立 BBV 和混合模式的常量分别为 `LUAJIT_MODE_BBV` 和 `LUAJIT_MODE_HYBRID`。成功返回 1，无法切换时返回 0。将 `LUAJIT_MODE_ON` 换成 `LUAJIT_MODE_FLUSH` 或 `LUAJIT_MODE_OFF` 可清空 BBV 缓存或退出 BBV 模式。全局暂停使用 `LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF`。

## 读取编译结果

`bbv.versions(func [, pc])` 按字节码位置和创建顺序列出当前缓存中属于该 Lua 函数原型的版本。`pc` 与 `jit.util.funcbc` 的编号一致，函数头之后第一条指令为 1。`id` 在每个 `pc` 内从 1 开始。缓存回收后编号可以复用。

| 字段 | 含义 |
| --- | --- |
| `slots`、`guards` | 输入类型约束的稀疏表及其数量。栈槽从 0 开始编号，布尔值区分 `true` 与 `false`。 |
| `generic`、`deferred` | 通用上下文，以及是否在产生新值后拆块以观察该值。 |
| `out` | 传给后继块的已知类型，按栈槽编号。返回、调用和纯 VM 退出没有可复用的出口类型。 |
| `regin`、`regout`、`carried` | 栈槽 0 到 15 的兼容位图。依次表示入口需要的寄存器、出口有效寄存器和附加类型约束。 |
| `ncarry`、`nreg`、`ngp` | 附加类型约束数、分配给栈槽的寄存器总数、其中的通用寄存器数。 |
| `registers` | 栈槽到寄存器的完整映射。浮点寄存器用数字编号，通用寄存器用名称字符串，如 `"rsi"` 或 `"x0"`。 |
| `loopregs`、`loopslots` | 自循环中暂缓写回的寄存器数量及映射。 |
| `accept`、`pending` | 可承接前驱尚未写回的值，以及可交给下一块的待写回值。两张表均按栈槽列出寄存器，实际跳转还需通过链接验证。 |
| `elided`、`snapshots`、`hoisted` | 直接消除的写回数、需要保存恢复信息的字节码位置数和预装的数值常量数。 |
| `loadchecks`、`reused` | 移到加载处的数值检查数，以及复用表元素地址或刚写入值的次数。 |
| `hits`、`nins`、`size` | 进入版本主体的次数、编译的指令条数及机器码字节数。测试指令和其后跳转按一个操作计。只做类型检查后回退的版本可有 0 个操作。 |

`bbv.keepir([boolean])` 返回是否保留 IR。开启后只影响新编译的版本。关闭后已保留的副本仍随原版本存活。快照使用缓存的元数据预算。预算不足时仍可发布机器码，省略 IR 副本。

`bbv.ir(func, pc [, id])` 返回 IR 节点的 Lua 副本，缺省版本编号为 1。没有相应副本时无返回值。每个节点包含字节码位置 `pc`、原字节码操作号 `bc`、IR 操作 `op`、定义类型 `type`、操作数类型 `x` 和 `y`、操作数字段 `a`、`b`、`d` 以及标志 `flags`。`checks` 按栈槽列出操作前的局部类型检查。标为 `number` 的 `TGET` 自身检查加载结果。`firstdef` 标记编译器识别出的先写入后读取的目标槽，`reuse` 标记省去的表查询。数值运算的 `x` 对应 `b` 槽，`y` 对应 `d` 槽或常量。运算方向由 `flags` 中的 `BIR_VN`、`BIR_NV` 或 `BIR_VV` 确定。操作数含义随操作而变，定义见 `src/lj_bbv_ir.h` 与 `src/lj_bbv_record.h`。

`bbv.mcode(func, pc [, id])` 返回机器码字节串的副本、编译地址及入口类型检查之后的字节偏移。`id` 默认为 1。未找到版本或使用 `LUAJIT_DISABLE_JITUTIL` 时没有返回值。地址只用于反汇编，缓存失效后不再有效。生成的代码依赖虚拟机寄存器和当前栈帧，不能作为普通 C 函数调用。

`bbv.stats()` 返回开关与配置，以及下列统计。全局清空会重置累计计数，回收单个函数不会重置累计计数。

| 类别 | 字段及口径 |
| --- | --- |
| 模式 | `enabled`、`available`、`tiered` 和 `hybrid` 区分开关、平台支持和执行策略。`tierwarm` 为分层预热阈值。`hotloop` 在独立 BBV 下为其有效阈值，其他情况下是 Trace 参数。 |
| 升层 | `handoffs` 为原生循环触发的 Trace 计数下溢次数，包含可能失败的尝试。`promotions` 为新发布的根 Trace 中，起点或函数头后首条指令曾被执行过的 BBV 版本覆盖的次数，包含热函数入口。 |
| 侧出口 | `sideprobes` 统计 Trace 从侧出口请求 BBV 探测的次数，包含尚未达到预热阈值的请求。`tracejoins` 统计 BBV 控制流抵达已有 Trace 的入口字节码的次数，也包括从其他 BBV 路径到达的入口。两者不要求相等。 |
| 编译 | `compiled` 为成功发布的版本总数。`generic` 与 `deferred` 分别统计通用和延迟特化版本。`failures` 统计资源不足等编译失败。 |
| IR | `irins` 为已发布的 IR 操作总数。`carried`、`elided`、`snapshots`、`loopregs`、`hoisted`、`loadchecks`、`reused` 按版本累计对应的编译期数量，不乘以运行次数。 |
| 执行 | `entries` 统计达到热点阈值的 VM 入口探测，`executed` 统计实际进入的版本主体。`misses` 是入口检查未命中次数，一个调用可能未命中多个版本。 |
| 链接 | `links` 统计建立的控制流链接。`direct` 可略过目标类型检查，`reglinks` 还可以沿用寄存器。`forwarded` 统计跳过写回的跨块链接数。`returns` 是命中返回缓存的次数，`tailcalls` 是原生复用栈帧的尾调用次数。 |
| 退出 | `exits` 统计运行时检查失败。`fallbacks` 统计已编译前缀末尾的显式解释器回退。未编译入口直接交给 VM，不计入这两项。`backoffs` 统计短路径临时退避次数。 |
| 容量 | `protos`、`blocks`、`versions` 是当前缓存的原型、入口和版本数。`bytes` 是有效代码字节数，`mapped` 和 `trace_mapped` 分别是 BBV 和 Trace 映射的代码页字节数，`metadata` 是缓存元数据的字节数，不含状态结构和复用的 DynASM 工作区。`maxmcode` 的单位为 KiB。`evictions` 统计因空间不足淘汰的原型数。 |

## 编译、链接及退出

1. `lj_dispatch.c` 在 BBV 模式下替换函数头和循环入口的动态分派。`vm_x64.dasc` 与 `vm_arm64.dasc` 负责热度探测、入口缓存、慢路径解析和精确恢复。BBV 不向字节码写入跳转地址。
2. `lj_bbv.c` 为每个遇到的原型创建跳转目标位图。遇到分支、跳转目标、调用、返回或 32 个操作时结束基本块。条件边首次执行时各自解析，未走过的路径无需预编译。
3. 首个版本可以从前驱继承未改写的类型事实，最多 16 个。对于缺少前驱的回边，可在有界范围内查找数值比较或累加变量，增加入口检查。后续版本不强制继承这些附加约束。类型不匹配时尝试其他版本，必要时再编译。最后一个版本保留为通用入口，使用局部检查和 VM 回退控制代码增长。
4. 按重复读取、读改写及循环变量的使用频率为栈槽分配固定寄存器，优先沿用前驱的分配。x64 System V 可分配 XMM3 至 XMM15，Windows x64 可分配 XMM3 至 XMM5，ARM64 可分配 D16 至 D31。可选槽覆盖整个 Lua 帧。空闲浮点寄存器可保存简单自循环内的数值常量。双数值模式下，x64 System V 还可用 RSI、RDI，ARM64 可用 X0 至 X7，保存带有完整类型标记的整数。Windows x64 的整数和未分到寄存器的槽使用栈。
5. 每个版本有三处入口，依次执行类型检查、寄存器预装和块主体。前驱的出口类型满足全部入口约束时可略过第一步，寄存器布局也匹配时还可略过第二步。自循环可将累加值留在寄存器中。跨块链接默认先写回，只有后继可以接收所有待写回槽时才允许跳过这一步。链接更新只写数据。
6. 编译器按可能退出的字节码位置记录已写槽和待写回寄存器的位图。生成的退出代码也会恢复上轮或前驱留下的、在本块尚未重新定义的值。溢出、元方法、类型转换、GC 屏障和钩子都能从准确的位置恢复。已经完成的副作用不会重放。
7. 调用前同步 Lua 帧。独立 BBV 可以直接探测符合要求的定参 Lua 函数。两种组合模式使用 VM 的函数入口，保留 Trace 的热调用探测。返回缓存按 Lua 返回 PC 精确匹配，随后重新检查调用方输入类型。协程挂起时不保留需要长期有效的机器码返回地址。

## 适用范围与限制

- 原生路径覆盖常量和移动、数值四则运算与取模、位运算、比较和短路表达式、循环与迭代、数组和字符串键访问、全局变量、长度、上值、函数调用、常规帧的 Lua 尾调用、定长可变参数读取以及最多四个结果的短返回。实际覆盖依赖操作数类型和平台，例如 x64 原生浮点取模需要 SSE4.1。
- 新建表、扩容、创建闭包、拼接字符串、调用元方法、开放数量的可变参数读取和复杂返回等路径由 VM 完成。回到解释器后可在后续函数或循环入口重新进入 BBV。
- 若同一入口多次只执行一两个块就退出，会暂缓探测。一个块已完整执行至少 12 条 IR 后才显式转交 VM 时，这次退出不触发退避。例如创建闭包前已有较多计算的侧分支。中途类型检查失败仍按原规则计数，避免因块尾有大量未执行的指令而反复重试。
- 启用调试钩子时优先使用原有虚拟机分派。每个块会轮询钩子，异步中断和采样可在块边界生效。`jit.util.traceinfo`、`-jv` 和 `-jdump` 观察的是 Trace 编译器。验证 BBV 时使用 `bbv.versions`、`bbv.stats` 和 `bbv.mcode`。
- 代码按函数原型分配，默认沿用 LuaJIT 的写入和执行权限切换策略。编译只在控制权已交回 VM 时更改代码页权限。预算受 `-Omaxmcode` 约束，默认 2048 KiB。预算不足时用已有命中计数进行第二次机会淘汰，正在解析的原型不会被淘汰。单个原型超过预算或系统分配失败时回到解释器。元数据预算为代码预算的 8 倍。
- 缓存弱引用原型。原型释放、`jit.flush(f)` 和 `jit.off(f)` 都会撤销相关入口和机器码。原生分支链接只存在于同一原型内，跨函数返回缓存可以随时丢弃。

## 验证和测量

~~~sh
make test-bbv
./src/luajit test/bbv_diff.lua 10000 937
./src/luajit test/bbv_poly.lua 10000 8761
./src/luajit test/bbv_tier_diff.lua 2000 1493
./src/luajit test/bbv_bench.lua 5000000 7
./src/luajit test/bbv_bench.lua 5000000 7 bbv while
./src/luajit test/bbv_cold.lua tiered 200 9
~~~

`test/bbv.lua` 覆盖版本上限、类型变化、分支、调用、元方法、协程、调试钩子、缓存压力和引擎切换。`test/bbv_diff.lua` 用确定性种子生成函数，将 BBV 的每个结果与关闭 JIT 的独立函数副本逐项比较，包括 NaN 和有符号零。`test/bbv_poly.lua` 重点检查混合类型、短路表达式、跨分支合流和表写入的副作用。三组差分测试的第二个参数均为种子。

`test/bbv_ir.lua` 检查类型、寄存器分配、表优化和不同出口下的值恢复。`test/bbv_tiered.lua` 检查函数与循环升层、与纯 Trace 对齐的录制时机、较低 Trace 阈值、重试与黑名单、侧轨迹优先级和切换模式后的侧出口行为。`test/bbv_tier_diff.lua` 用独立解释器副本验证嵌套循环、闭包、表写入、切换模式和原型失效。

`test/bbv_api.c` 测试多状态隔离、提前启用、分层控制、逐个内存分配失败点的恢复，以及 POSIX 上的异步中断和局部变量恢复。交叉编译时可通过 `TEST_RUNNER` 指定测试执行器。

`test/bbv_bench.lua` 校验解释器、BBV、Trace、混合模式和分层模式的结果并打印热运行中位数。第三、第四个参数可限定模式和用例。`hybrid blks` 和 `tiered blks` 是计时期间执行的 BBV 块数，`promoted` 含预热阶段。即使循环已经升层，函数入口仍可能执行少量 BBV 块。

`test/bbv_cold.lua` 测试新函数原型的首次调用。每次调用前在计时区间外加载字节码、清缓存并重置计数。测量包含 VM 分派和可能的编译，复用进程与编译器工作区。每批取均值，跨批取中位数。默认独立 BBV 阈值为 1，分层预热阈值为 8，可用第四个参数指定。

`test/bbv_deferred_bench.lua` 在默认录制参数下模拟处理订单，每四条记录有一条需要计算折扣并将回调加入队列。侧轨迹在创建闭包的 `FNEW` 指令处中止。分层模式可以先用 BBV 执行这一分支的计算，再让 VM 创建闭包。计时包括处理订单和排队，核验汇总及逐个调用回调在计时区间外。每个模式使用独立进程。

~~~sh
for mode in interp bbv trace hybrid tiered; do
  ./src/luajit test/bbv_deferred_bench.lua "$mode" 160000 7
done
~~~

`test/bbv_side_bench.lua` 测量一个每两轮命中一次的分支。`normal` 允许生成正常侧轨迹，`capped` 把 `maxside` 降到 0，`retry` 通过降低 `maxrecord` 触发侧轨迹重试耗尽。后两个用例刻意限制了 Trace。不同模式在单独进程中运行。

~~~sh
for scenario in normal capped retry; do
  for mode in trace hybrid tiered; do
    ./src/luajit test/bbv_side_bench.lua "$mode" "$scenario" 500000 7
  done
done
~~~

`test/bbv_hybrid.lua` 降低录制上限以验证两种引擎交接、缓存失效和代码页淘汰。另可用默认录制上限运行下面的压力测试。它刻意生成一个含 4200 条加法的超长循环，结果只适用于这类录制失败的场景。

~~~sh
for mode in trace hybrid tiered bbv; do
  ./src/luajit test/bbv_hybrid_bench.lua "$mode" 25000 7
done
~~~
