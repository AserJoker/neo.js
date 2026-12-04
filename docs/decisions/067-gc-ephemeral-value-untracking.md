# ADR-067: ephemeral 值去 GC 表（评估与暂缓）

- 状态: 已评估，暂缓实施 (2026-12-03)
- 决策者: aserjoker（项目负责人） + CodeAgent
- 关联: ADR-008（Allocator/GC 分层）、ADR-012（Scope 树）、ADR-015（Value meta+data）、
  ADR-029（生命周期）、ADR-036（闭包作用域孤立化）、ADR-044（从作用域树可达）、
  ADR-065（两域所有权）、ADR-066（性能探针）

## 背景

GC 度量显示 `collect` 的 wall 占比 12–14%，其中 sweep 约 66%、mark 约 33%；
5 文件夹具累计 1462 次 collect、13.24M Value 分配/回收，而存活集仅约 55k，
每轮垃圾约 45k。成本近似正比于「(存活 + 垃圾) × collect 次数」。

绝大多数 Value 是**表达式临时值**：它们从不进入任何 `Scope::values_`，也不被
任何 `IData` 字段持有，仅由 VM 操作数栈的 `pinRef` 保活，生命周期不超过几条
指令。若让这类值**不进入 `values_` 跟踪表**、在 `pinRef` 归零时立即释放，
则：

- sweep 不再扫描它们（垃圾量骤降）；
- mark 不必标记它们；
- 分配路径可省去 `values_.push_back` 与阈值记账。

这看起来是比「分代」「池化」更大的杠杆。本 ADR 记录对该方案的评估结论。

## 决策

**暂缓实施「ephemeral 值去跟踪 + pinRef 即时回收」，不进入当前迭代。**

原因：该方案要求「ephemeral 值一旦被任何 GC 可图字段持有就必须物化」，而
审计表明这类边界遍布 VM、内建函数与作用域系统，且存在无法用局部修补闭环的
面（native `argv`、`Scope::add`）。在未完成全量改造前实施，会把「泄漏」问题
转化为「UAF」，而泄漏断言抓不到 UAF。

真正的解法是 **L3 tagged immediate**（Value 负载带 tag，primitive 完全内联、
不分配 Value），它与本方案目标重叠但不需要改变所有权模型。本 ADR 的审计清单
作为该方向的前置输入保留。

## 方案定义（被评估的对象）

- `Value` 增加 ephemeral 标志；`MarkSweepGC` 增加 `ephemeralValues_` 槽表；
- ephemeral 值**不进** `values_`，`pinRef` 归零即析构 + 回收槽位；
- 任何把 ephemeral 值写入 GC 图（`IData` 字段 / `Scope::values_`）的路径，
  必须先 `copyForStorage` 物化（新建 data-owned 副本，内联 number 物化为
  `NumberData`）。

## 审计结论（承重证据）

审计覆盖所有「直接保存 `Value*` 且 `enumerateChildren` 会 visit」的字段，以及
`Scope` 登记入口。结论：**需要物化的边界共 19 类，其中 3 类无法局部闭环**。

### 无法局部闭环的三类（决定性）

1. **native 内建 `argv`**：全部内建以裸 `Value* argv[]` 接收实参，可把参数
   直接存入 GC 字段。该面覆盖整个内建层，无法在不逐函数审计的前提下保证
   ephemeral 不逃逸。
2. **`Scope::add / bind / define`**（`Scope.h:277-323`）：作用域登记入口接受
   任意值。`trackRes`、`WithScope` 构造、`captureValue` 等直接把栈值登记为根。
   若 scope 本身不再保活 ephemeral，等于把「作用域树可达」这一根定义拆掉，
   与 ADR-044 冲突。
3. **控制信号的载荷**：`InterruptData` 的 `value/tailFn/tailThis/tailArgs`、
   `ExceptionData::child` 直接持有栈值；`TailCall` 物化过程中新建的 tracked
   signal 自身未 pin，中途 GC 即可回收。

### 其余可物化边界（按风险）

| # | 持有者 | 位置 |
|---|---|---|
| 1 | `InterruptData::value/tailFn/tailThis/tailArgs` | `Context.cpp:3700`，`VM.cpp:3336/3529/3648/3674/3747/3789/3821/3853/3977` |
| 2 | `CoroutineData::yielded/sentValue/receiver/initialArgs` | `Context.cpp:3742/3748/3799/3844`，`FunctionInvoke.cpp:182/610/626`，`GeneratorBuiltins.cpp:82/99/120`，`Module.cpp:546/554` |
| 3 | `ExceptionData::child` | `Context.cpp:3864`，`VM.cpp:2499` |
| 4 | `CollectionData` key/value | `CollectionBuiltins.cpp:96-108/298/320/351/415/963/995/1007` |
| 5 | `PromiseData::result` | `PromiseBuiltins.cpp:131` |
| 6 | `AsyncGeneratorRequest::value` | `AsyncGeneratorBuiltins.cpp:459` |
| 7 | `ProxyData::target/handler` | `Context.cpp:2517` |
| 8 | `WeakRefData::target` | `Context.cpp:2975` |
| 9 | `FinalizationRegistryData::cleanupCallback` + cell | `Context.cpp:2988`，`FinalizationRegistryBuiltins.cpp:134` |
| 10 | `PrimitiveWrapperData::primitiveValue` | `Context.cpp:2823` |
| 11 | `StringIteratorData::iteratedString` | `Context.cpp:2853` |
| 12 | `ArrayIteratorData::iteratedObject` | `Context.cpp:2836` |
| 13 | `FunctionData::self` | `Context.cpp:2123` |
| 14 | `RegExpStringIteratorData::regexp/string` | `Context.cpp:2871` |
| 15 | `IteratorWrapperData::iterated/nextMethod` | `Context.cpp:2945` |
| 16 | `InterruptData::delegateIterator` | `VM.cpp:3824/3856` |
| 17 | `IteratorHelperData::underlying/callback` | `Context.cpp:2960` |
| 18 | `PromiseReaction::handler` | `PromiseBuiltins.cpp:371` |
| 19 | `Scope::add/bind/define` 及调用点 | `Scope.h:277`，`VM.cpp:582/718`，`FunctionInvoke.cpp:173`，`Scope.cpp:295`，`Context.cpp:568/3680` |

已确认安全（`copyForStorage` 覆盖或来源恒为 tracked）：对象/数组属性、私有槽、
`FunctionData::boundThis/boundArgs`、`createTracked` 产物、`createUndefined()`
单例、`ModuleNamespace` 活绑定。

## 后果

- 优点：避免了一次「泄漏换 UAF」的高风险改造；审计清单可直接作为 L3 tagged
  immediate 与未来「按需物化」的输入。
- 代价：当前迭代放弃该杠杆，GC 成本仍以 sweep 为主项；已落地的 sweep 内联
  快路径（跳过内联 primitive 析构）是现阶段可安全取得的部分收益。
- 风险：若后续只做部分物化就开启去跟踪，残留边界会表现为悬垂指针。

## 不在本 ADR 范围

- L3 tagged immediate 的具体设计（另立 ADR）；
- 分代 GC、并发/增量标记、池分配器；
- 对上述 19 类边界的逐项改造（可作为独立工作项，先于任何去跟踪实施）。

## 开放问题

- 若先完成全部 19 类物化，`Scope::add` 与 native `argv` 两个面是否可接受
  「一律物化」的分配开销？
- 是否可只对「确定不逃逸」的指令级临时值（如二元运算中间值）做局部去跟踪，
  而不引入全局 ephemeral 标志？
- L3 tagged immediate 落地后，`values_` 是否可只保留对象类 Value，从而自然
  消除本 ADR 讨论的全部边界？
