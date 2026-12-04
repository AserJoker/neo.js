# ADR-068: L3 立即数化——叶子值去 GC 跟踪

- 状态: 设计中 (2026-12-03)
- 决策者: aserjoker（项目负责人） + CodeAgent
- 关联: ADR-015（Value meta+data）、ADR-029（生命周期）、ADR-044（从作用域树可达）、
  ADR-065（两域所有权）、ADR-066（性能探针）、ADR-067（ephemeral 去跟踪评估）

## 背景

L2 已把 Number 负载内联进 `Value`（`scopeRef_` 借位 `kInlineBit`，`data()==nullptr`），
但**每个临时值仍是一个 32B `Value`，仍进 `values_` 跟踪表**。度量（5 文件 test262）：

- 1462 次 collect、13.24M Value 分配/回收；
- 存活集约 55k，每轮垃圾约 45k；
- `gc_collect` 占 wall 12–14%，其中 sweep 66%、mark 33%。

成本近似正比于「(存活 + 垃圾) × collect 次数」。绝大多数垃圾是表达式临时值
（算术结果、字面量、`load` 快照），它们从不进入作用域，也不被任何 `IData`
字段持有。

ADR-067 评估过「ephemeral 值去跟踪 + pinRef 即时回收」，因逃逸边界（native
`argv`、`Scope::add`、控制信号载荷）无法局部闭环而暂缓。本 ADR 给出可落地的
收敛方案：**把边界从「所有可能持有 Value* 的字段」收敛为少数显式物化点**。

## 关键洞察

ADR-067 的失败不是「去跟踪」本身，而是「谁可能持有 ephemeral」没有边界约束：
任何 `Value*` 字段都可能被写入，审计面等于整个代码库。

换一个约束方式：**immediate 值只允许存在于 VM 操作数栈与单条指令的 C++ 局部**，
跨出这三类边界必须显式物化：

1. **函数调用边界**：native `argv`、函数返回值；
2. **作用域边界**：`Scope::add/bind/define`；
3. **GC 图数据边界**：`IData` 字段（统一经 `copyForStorage` 或 Context 工厂）。

控制信号（Interrupt/Exception/Coroutine/Promise）的载荷属于第 3 类的工厂入口。
边界数量从「19 类字段」降到「约 10 个 choke point」，且每个点都可加断言。

## 决策

### 1. 三域所有权

| 域 | 进 `values_` | 进 `Scope` | 生命周期 | 释放者 |
|---|---|---|---|---|
| **scope-tracked** | 是 | 是 | 作用域可达 | GC |
| **transient** | 是 | 否 | tracing 可达 | GC |
| **immediate** | 否 | 否 | VM 栈引用 | 栈引用归零即回收 |

- 现有 `createEphemeral*` 的实际语义是 **transient**（GC 跟踪、不入 scope），
  本 ADR 沿用其行为，仅在文档中澄清；是否重命名为 `createTransient*` 见开放问题。
- 新增 **immediate** 域：不进 `values_`、不参与 mark/sweep、不进作用域。

### 2. immediate 只含叶子类型

immediate 仅允许 **data 无子 Value 或 inline** 的类型：

- 允许：`Undefined`、`Null`、`Boolean`、`Number`（inline）、`String`、`BigInt`、
  `Symbol`、`Uninitialized`；
- 禁止：`Object`、`Array`、`Function`、`Exception`、`Interrupt`、`Coroutine`、
  `Promise`、`Collection` 等一切 `enumerateChildren` 非空的类型。

已确认：**`String` / `BigInt` 纳入 immediate**。它们虽是叶子但有 data 分配，
本方案的收益在「不进 `values_`」，data 分配本来就有。

原因：非叶子 `Value` 的 data 持有 tracked 子 `Value`。若该 `Value` 不进
`values_`，GC 不会遍历其 data，子 `Value` 会被当作不可达回收，形成 UAF。
对象字面量（`createEphemeralObject/Array`）因此**保持 tracked**，不属于本 ADR
的 immediate 域。

### 3. Value 表示与分配

- `Value` 新增 `kImmediateBit`（`scopeRef_` 剩余高位 `0x10000000`）。
- immediate 值的 `markEpoch_` 复用为 **owner 指针**（仅 immediate 使用；immediate
  永不被标记，故不冲突）。
- 分配走 GC 的 immediate free-list（与 `freeValues_` 并列的独立链表），
  `createImmediateValue` 不触发 `maybeCollect`、不 `values_.push_back`；
  回收时析构 `Value`（data ref--，归 0 则析构 + free data）并归还槽位。
- 永久单例（`undefined/null/true/false/小整数`）**保持 pinned tracked**：
  它们已经零分配，且作为永久根，不需要改为 immediate。
- `~MarkSweepGC` 统一归还 immediate free-list，并断言无存活 immediate。

### 4. 创建 API：不进入公共接口

**引擎的公共 API 面向 native 扩展作者，必须保持窄而稳定。** immediate 是 VM
执行器的内部表示，不暴露到 `IContext`，避免 native 作者需要理解三域所有权。

- 新增**私有**接口 `src/private/core/IImmediateFactory.h`（仅 private 代码可见），
  由 `Context` 实现：

  ```cpp
  class IImmediateFactory {
  public:
      virtual Value* createImmediateNumber(double n) = 0;
      virtual Value* createImmediateString(std::string_view s) = 0;
      virtual Value* createImmediateBigInt(const neo::bigint::BigInt& v) = 0;
      virtual Value* materialize(Value* v) = 0;
      virtual void   releaseValuePin(Value* v) = 0;
  };
  ```

- `VM` / `FunctionInvoke` / `Module` 等 private 执行层在构造时
  `dynamic_cast<IImmediateFactory*>(ctx)` 一次并缓存（debug 断言非空）。
  `IContext` 的公共方法签名保持不变。
- native 内建继续使用 `createEphemeral*`（transient，GC 跟踪、不入 scope）。
  这样 native 永远拿不到 immediate，ADR-067 审计里的内建侧边界（Collection /
  Promise / Proxy / WeakRef / FinalizationRegistry / 迭代器 / 包装对象等）
  **自动安全**，无需逐函数审计。
- 共享运算符层（`TypeBehavior` / `OperatorBehavior`）继续返回 transient；
  VM 热路径用独立快路径直接产生 immediate（见阶段 L3-2）。**不**按 Context
  标志让通用运算符层返回 immediate——那会把内部表示泄漏给 native 调用链。

### 5. 物化（materialize）

`Value* Context::materialize(Value* v)`：

- `v` 非 immediate：原样返回；
- `v` 为 immediate：创建 **tracked** 副本（inline number 装箱为 `NumberData`，
  其余共享 data 并 ref++），返回新指针。

**关键纪律**：materialize 返回的是新指针，调用方必须使用返回值；不能只在
`Scope::add` 内部物化后丢弃返回值（否则调用方仍持有 immediate，随后悬垂）。

物化边界清单：

| 边界 | 位置 | 处理 |
|---|---|---|
| 函数返回 | `FunctionInvoke.cpp:172` | `res = immediate_->materialize(res)` 后再 `savedCurrent->add(res)` 并返回 |
| native `argv` | `FunctionInvoke.cpp:149` | 逐参 materialize 到 `matArgv`，再调 native |
| native 返回值 | `FunctionInvoke.cpp:149` | 返回前 materialize |
| 顶层 `run` | Module / eval 消费点 | materialize 后再存储/返回 |
| `Scope::add/bind/define` | `Scope.h` | debug 断言 `!immediate`；调用方负责 materialize |
| `copyForStorage` | `Context.cpp:2166` | 扩展：immediate → tracked 副本（inline number 装箱） |
| `createInterrupt` | `Context.cpp:3700` | 工厂内 materialize `value/tailFn/tailThis/tailArgs` |
| `createException` | `Context.cpp:3864` | 工厂内 materialize `child` |
| `createCoroutine` / `createAsyncGenerator` / `resumeCoroutine` | `Context.cpp:3741/3799/3842` | 工厂内 materialize `receiver/initialArgs/sentValue` |
| `CoroutineData::yielded` | `FunctionInvoke.cpp:182/610/626`、`NativeCoroutine.cpp:49`、`Module.cpp:546/554` | 写入前 materialize |
| `AsyncGeneratorRequest::value` | `AsyncGeneratorBuiltins.cpp:459` | 入队前 materialize |
| `PromiseData::result` | `PromiseBuiltins.cpp:131` | settle 前 materialize（防御性） |
| `bindFunctionThis` | `Context.cpp:2121` | materialize `self` |

`Context::store/define/initialize` 不需要物化：它们经 `cloneForNewValue`
（`Context.cpp:3908`）复制 data，inline number 已被装箱，不会把 immediate
指针写入槽位。

### 6. 释放

- VM 栈仍用 `pinRef` 表示「栈引用」：`push` +1、`pop` 转移到 `borrowed_`、
  `releaseBorrowed` / `truncateStack` / `releaseStack` / VM 析构 -1。
- 上述释放点改调 `IImmediateFactory::releaseValuePin(v)`：
  - `v->immediate() && pinRef==0` → `owner->releaseImmediate(v)`；
  - 否则 `pinRefDec()`。
- `PinGuard` 对 immediate **不增不减**：immediate 不进 GC 图，生命周期由
  VM 栈管理，PinGuard 的 GC-root 语义对它无意义；若它 `pinRefDec` 归零会
  绕过 `releaseValuePin` 泄漏槽位。公共 `IContext` 的字符串键便捷重载可能
  收到 immediate 值，故 PinGuard 必须容忍而不是断言。
- VM 内需要「持有并最终释放」的 immediate 临时值（`opUpdateLocal` /
  `increment` 的 `updated`、`old`、`numeric`、`one`）改用 `TempValueRef`：
  语义同 PinGuard，但释放走 `releaseValuePin`，归零即回收。
- 匿名控制信号（`createInterrupt(TailCall)` 的返回值）在填充 `tailArgs`
  前必须 `PinGuard`：`materialize` 会分配并可能触发 GC，信号不在作用域树
  上，未 pin 时 `InterruptData` 会被回收，随后写 `tailArgs` 即 UAF。
  四个 `opTailCall*` 出口均已加 pin（WSL ASan 复现并验证）。
- `VM::snapshot()` 必须把栈上的 immediate 物化为 tracked：VM 析构会释放
  栈引用，而 `VmState` 只靠 GC 标记存活；若保留 immediate，恢复时即为悬垂
  指针。物化副本在构建期间临时 pin，避免 `createValueRaw` 触发的 GC 回收。
- `IGCEngine::unref` / `freeUnowned` / `releaseValue` 须先判 `immediate()`，
  避免把 immediate 误当 native-owned 走 `alloc_->free`。

### 7. 调试防线

- `Scope::add/bind/define`：`assert(!v->immediate())`。
- `Marker::visit`（`MarkSweepGC.cpp`）统一 `assert(!v->immediate())`：immediate
  不在 `values_`，一旦进入作用域/data 子节点/根提供者即说明漏物化。一处断言
  覆盖所有 `IData::enumerateChildren`，无需逐类改。
- 新增 debug 计数 `immediateLive_`；`~Context` 断言为 0（所有 VM 先于
  Context 销毁），`~Context` 统一 free 剩余 free-list 槽位。
- `neo_gc_probe` 增加 `gc_immediate_*` 探针（分配/回收/峰值），用于度量。
- UAF 验证在 **WSL + ASan**（`build/wsl-asan`）下跑 test262：Windows 的
  CRT 断言/访问违例默认弹框会阻塞批处理，不适合作为崩溃验证环境。

## 分阶段实施

1. **L3-1 基础设施**：immediate 标志 / owner / free-list / 私有
   `IImmediateFactory` / `materialize` / `releaseValuePin` / 断言；VM 的
   `push_number`、`load` 快照、`cloneValueEphemeral` 切到 immediate。
   此时运算符结果仍是 transient。度量。
2. **L3-2 VM 数字快路径**：`add/sub/mul/div`、比较、`inc/dec`、`update_local`
   在「双 Number」时直接计算并 push immediate，绕过通用运算符层；其余类型回退。
3. **L3-3 边界收口**：按 §5 清单逐个 materialize；打开断言跑全量 ctest +
   test262 定向套件；ASan 验证。
4. **L3-4 度量与决策**：若 Value 构造本身仍是瓶颈，再评估 L4（NaN-boxed 栈槽）。

## 度量与验收

- `neo_gc_probe` arith-let：`gc_collect` 时间、collect 次数、`gc_live_values`、
  `gc_allocated_total`。
- 5 文件 test262：wall、`gc_sweep`、`gc_collect`。
- 正确性：ctest 全绿；test262 定向（assignment / for / while / try / throw /
  yield / Promise / GeneratorPrototype / BigInt / for-in），0 fail。
- 目标：arith-let 的 collect 时间再降 ≥50%；5 文件 wall 降 ≥5%；零泄漏、零 UAF。

## 风险

- **漏物化 → UAF**：靠 §7 断言 + 全量 test262 + ASan 兜底；断言只在 debug 生效，
  Release 回归必须覆盖。
- **native `argv` 物化增加分配**：primitive 参数从 immediate 变为 tracked 副本；
  用现有单例（undefined/null/bool/小整数）与字符串驻留缓解。
- **owner 指针复用 `markEpoch_`**：须保证 immediate 永不被标记；tracked 与
  immediate 的转换只经 `materialize`，不得把 immediate 直接塞进 `values_`。
- **驻留字符串**：`StringData` 可能被 `stringPool_` 持有，immediate 释放只减 ref，
  不会误释放池内 data。
- **`createEphemeralObject/Array` 命名混淆**：它们仍是 tracked；本 ADR 明确
  immediate 只覆盖叶子工厂。

## 备选：NaN-boxed 栈槽（L4，不在本 ADR）

把 VM 操作数栈改为 8B `Slot`：double 直接存，指针用 NaN-boxing 编码，
primitive 完全不构造 `Value`。收益是再省掉 32B `Value` 的构造与 free-list 操作；
代价是重写 176 处 `pop()`、117 处 `push()`、362 处 `ctx_->` 调用，且 native
ABI 仍需 `Value*`。作为 L3 达标后仍不足时的下一步，另行设计。

## 不在本 ADR 范围

- 对象 / 数组 / 函数等非叶子值的去跟踪；
- 分代 GC、并发/增量标记、池分配器；
- native ABI 改为 `Slot`；
- `createEphemeral*` 的全局重命名。

## 已定结论

- **immediate 包含 `String` / `BigInt`**：收益在「不进 `values_`」，data 分配本来就有。
- **只做 VM 快路径，不做「按 Context 标志返回 immediate」的通用运算符层**：
  引擎公共 API 面向 native 扩展作者，必须保持窄而稳定；immediate 是执行器内部
  表示，不进 `IContext`，避免 native 作者理解三域所有权的学习成本。

## 开放问题

1. `createEphemeral*` 是否重命名为 `createTransient*`？
   影响约 30 处调用，可延后到 L3-3 一并处理。
2. immediate free-list 放 GC 还是 Context？
   倾向 GC：与 `Value` 分配同源，便于统一归还与泄漏断言。
3. `materialize` 对 inline number 一律装箱（`NumberData`）是否可接受？
   必须装箱，否则落盘为绑定槽后 `replaceMeta` 会断言失败。
4. 私有 `IImmediateFactory` 由 `dynamic_cast` 获取，是否改为 `Context` 构造时
   显式注入给 VM（避免 RTTI 依赖）？倾向先 `dynamic_cast` + debug 断言。
