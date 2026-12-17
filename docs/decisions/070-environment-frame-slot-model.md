# ADR-070: 环境记录 + 静态槽位的分层执行模型

- 状态: 已接受 (2026-12-16)；Phase 1-4 已完成
  （Phase 4 的 computed-goto 分派经评估不实施，见 Phase 4 实施记录）
- 决策者: aserjoker（项目负责人） + CodeAgent
- 关联: ADR-012（Scope 树）、ADR-013（闭包作用域）、ADR-014（TDZ）、
  ADR-019（赋值语义）、ADR-025（两遍 walk）、ADR-044（从作用域树可达）、
  ADR-045/046（协程/挂起）、ADR-047（私有槽）、ADR-059（模块绑定）、
  ADR-065（Value 两域所有权）、ADR-068（L3 立即数化）

## 背景

当前运行期把**所有**绑定统一存放在 `Scope::namedValues_`
（`unordered_map<string, Binding>`）中：参数、函数体局部 `var/let/const`、
块级绑定、模块绑定、全局声明绑定都走同一个名字寻址表。`Context::load/store`
沿 `parent` 链逐层按名字哈希查找。

这带来两个结构性成本：

1. **编译器已知的答案被丢弃**。Sema 已经标注了 `Local/Captured` 与绑定所属
   ShadowScope（`ResolvePass.h` 的 `IdentifierBinding`），但 `compileIdentifier`
   仍只发射 `load(name)`，运行期重新按名字解析。
2. **Scope 职责过载**。`Scope` 同时是语义环境记录、GC 根集合（`values_`）、
   所有权/分配单元（`children_`）与全部绑定的存储（`namedValues_`）。
   `Scope.h` 中 7 个容器、每次函数调用建 `execScope` 并逐声明建 map 条目，
   使得 `ctx_load/ctx_store/scope_push/scope_pop` 长期占据热点前列。

URI 基准上微优化已到边际：`load_global/store_global` 只覆盖全局对象记录，
函数局部访问仍是名字哈希 + 链遍历。**继续在名字寻址上加特判收益有限。**

## 关键洞察

失败的不是「环境记录」抽象，而是**没有把静态存储与动态环境分开**。

- 规范的 Environment Record 是语义概念，必须保留（with/eval/import/全局/闭包）。
- 但静态可解析的绑定（Local/Captured）不需要名字寻址，它们可以用
  「作用域深度 + 槽位下标」直接寻址——这正是传统 env+slot 模型。
- 因此目标是**降级 Scope**：从「所有绑定的存储」降为「动态环境 + 可恢复帧的
  容器」，把静态绑定搬进索引槽位。不是推倒重写。

## 决策

### 1. 三层职责

| 层 | 职责 | 寻址方式 | 生命周期 |
|---|---|---|---|
| **Environment** | 动态环境记录：with / import / 全局对象记录 / 动态 var | 名字 | 现 Scope 树 |
| **Frame** | 函数调用帧：参数、局部、临时、块级槽位 | `(depth, slot)` | 随调用；可挂起（generator/async） |
| **Cell** | 被闭包共享的可变绑定 | `(depth, slot)` 指向同一 Cell | 与捕获闭包同寿 |

`Scope` 保留 Environment 与 Frame 容器两个角色，但 `namedValues_` 不再是
静态绑定的主存储，只作为**动态回退索引**惰性建立。

### 2. 槽位编号与作用域对齐

- ScopePass 为每个 `ShadowScope` 分配 `slotCount`，为其中每个 `ShadowBinding`
  分配 `slot`（声明序，从 0 开始）。
- 编译器在每个静态作用域入口发射 `enter_scope <slotCount>`，运行期
  `Scope::slots_` 一次性 resize 到该长度。
- 标识符访问发射 `load_slot <depth, slot>` / `store_slot <depth, slot>`；
  `depth` 是编译期从当前静态作用域到绑定所属作用域的层数。
- **对齐不变式**：使用槽位的代码路径上，运行期作用域层数必须与静态
  ShadowScope 层数一致。为此：
  - 编译器已为 block/catch/for-let 发射 `pushScope`；改为携带 `slotCount`。
  - 函数体静态作用域 ↔ 调用期 `execScope`（一一对应）。
  - `scriptScope` 不承载静态绑定，不参与 depth 计数。
  - for-let 的「逐迭代 vs 复用」两种形态都只对应一层运行期作用域；
    当绑定被槽位化时，若复用会破坏 depth，则强制逐迭代（或反之，
    统一为复用 + 显式重置槽位），在实现阶段二选一并加断言。

### 3. 运行时数据结构

```cpp
struct Binding {
    Value* value = nullptr;
    bool mutableBinding = true;
    bool initialized = true;   // false = TDZ
    bool varBinding = false;
    // ...现有字段保留
};

class Scope {
    std::vector<Binding> slots_;        // 静态绑定主存储
    std::unordered_map<string, uint32_t> slotIndex_;  // 惰性：eval/with 回退
    // namedValues_ 仅保留动态注入绑定（直接 eval 的 var/函数）
};
```

- `define_slot/initialize_slot` 写入 `slots_[i]`，同时登记 `values_` 作为根。
- TDZ/const/参数映射仍由 `Binding` 元数据表达，语义不变。
- `slotIndex_` 仅在直接 eval 或 with 需要按名字访问本作用域时构建。

### 4. 捕获（Phase 3）

- 未被捕获的绑定：`(depth, slot)` 直接访问所属 Scope 的 `slots_`。
- 被捕获的绑定：owner Scope 已被闭包作用域孤立化并挂载，`depth` 访问仍然成立。
  - 若同一绑定被多个闭包共享且需活绑定语义，则 slot 存放 `Cell`（共享
    `Value*` 槽位），闭包持有 Cell 引用。
- 直接 eval：所在函数一旦 `hasDirectEval`，该函数整体回退名字路径（沿用现有标注）。
- with：跨越 with 的引用已由 `crossedWith` 标注，回退名字路径；with 作用域
  自身仍占一个 depth（无槽位）。

### 5. generator / async

- 帧就是 `execScope` 的 `slots_`：挂起时随作用域孤立化保留，恢复时原样可用。
- 不引入原生栈帧/寄存器，避免破坏 ADR-045 的可恢复帧模型。

### 6. 指令集

新增（或扩展现有）：

| 指令 | 语义 |
|---|---|
| `enter_scope <u32 slotCount>` | push 作用域并按需分配槽位 |
| `define_slot <u32 index>, <u32 flags>` | `[value] → []`，写槽（含 TDZ/const 元数据） |
| `initialize_slot <u32 index>` | `[value] → []`，TDZ 初始化 |
| `load_slot <u32 depth, u32 index>` | `[] → [value]`，快照语义同 `load` |
| `store_slot <u32 depth, u32 index>` | `[value] → [value]` |
| `load_slot_ref / store_slot_ref` | 复合赋值引用捕获（depth,index） |

现有 `resolve_slot/load_slot_ref/store_slot_ref` 按名字实现，改造为
`(depth,index)` 的直接实现。

## 分阶段实施

### Phase 1（窄验证，先做）
只覆盖**函数体内层（owner == 当前函数作用域）的 `var/函数/顶层 let/const`
与参数**，depth 恒为 0，不涉及块级嵌套与捕获。
- ScopePass 标注声明节点的槽位（新增声明处标注，或复用 ShadowBinding 表）。
- Compiler 在函数体入口发射 `enter_scope`，参数/提升/声明改 `*_slot`。
- 访问仍保留名字回退（`hasDirectEval`、with、未标注）。
- 验收：新增「函数局部变量密集」基准，`ctx_load/ctx_store` 下降；
  ctest + 定向 test262 全绿。

### Phase 2（块级 + depth）
- block/catch/for-let 槽位化，建立静态↔运行期对齐断言。
- 复合赋值/更新表达式改 `load_slot_ref/store_slot_ref (depth,index)`。

### Phase 3（捕获）
- Captured 改 `(depth,slot)`；必要时引入 Cell。
- 覆盖闭包/for-let 逐迭代/参数映射。

### Phase 4（帧瘦身，可与 2/3 交错）
- `children_` 改侵入式链表/vector；容器惰性分配；
- 合并不必要的运行期作用域；评估 computed-goto 分派。

### Phase 1 实施记录（已完成）

- Sema：`ShadowBinding.slot` / `ShadowScope.slotCount` 在声明时分配槽位；
  `ResolvePass` 为同函数内、未跨越 with 的 FunctionArguments/FunctionBody
  引用写入 `slotScope/slot`，并生成 `FunctionLayout`（参数/函数体名字→槽位）。
- Code/VM：新增 `reserve_slots` / `define_slot` / `load_slot` / `store_slot` /
  `update_slot`。函数序言在参数作用域与函数体作用域各预留一段槽位区间并
  记录基线（随 `VmState` 挂起/恢复），槽位操作数为「基线 + 静态下标」。
- Compiler：参数、函数体顶层 var/let/const/函数声明、标识符读写、复合赋值、
  逻辑赋值、++/-- 均优先走槽位指令；槽位缺失时运行时回退按名字查找。
- 回退边界：直接 eval / eval 代码整函数禁用槽位；with、捕获、块级绑定、
  `arguments`、具名函数表达式内部名仍走名字路径。
- 静态块不参与函数级布局（只有单一作用域，arguments 为空）。

### Phase 2 实施记录（已完成）

原计划用 `depth+index` 寻址块级作用域，但运行期作用域按需创建（块无声明、
with 例外等会跳过），静态 depth 与运行期链容易错位。实施改为 **AST NodeId
定位运行期作用域**：Sema 给块作用域记录 `owner`（AST 节点 id），Compiler
在块入口用同一 id 标记运行期作用域，槽位指令携带该 id。

- Sema：`ShadowScope.owner`；ResolvePass 为 `Block` 作用域、同函数内未跨越
  with 的引用写 `slotScope=3 + slot + slotScopeId`，并生成以 NodeId 为键的
  `BlockLayout`（名字→槽位下标 + slotCount）。
- Scope：`lexicalId_/lexicalBase_` 与 `markLexicalScope`、`advanceSlotCount`、
  `defineAtSlot/hasSlot` 复用 Phase 1 的槽位存储。
- Code/VM：新增 `push_lex_scope` / `define_lex_slot` / `load_lex_slot` /
  `store_lex_slot` / `update_lex_slot`。VM 维护 `lexScopes_`（NodeId →
  {Scope*, 基线}）：入块登记、出块（pop_scope）摘除；挂起恢复后按当前作用域
  链 `rebuildLexScopes()` 重建，不作为 VmState 的一部分持久化。
- Compiler：块语句（`BlockStatement`）在有 `BlockLayout` 时发 `push_lex_scope`
  并用布局定义/读写槽位；函数体编译期间清空块布局，避免嵌套块误用。
- 回退边界：无 `BlockLayout` 的块仍用 `pushScope` + 名字路径。switch 的
  CaseBlock 已按同一机制接线（其 Sema 作用域本就是 Block 且带 owner）；
  catch 也把参数与块合并为同一 Catch 作用域接线（重叠名是早期错误，单
  运行期作用域与规范等价），块体直接提升进该作用域、不再额外 push。
  `for (let/const ...)` 同样接线：循环作用域按 NodeId 标记；逐迭代子作用域
  复制同一 id 与槽位布局，`iteration_env` 按父作用域的槽位下标复制绑定，
  出栈时把词法映射恢复到父循环作用域，恢复执行时由内向外重建（最近者
  优先）。for-in/of 同样接线：RHS 的 TDZ 作用域与每轮迭代作用域都用循环
  For 作用域的 NodeId 标记，绑定按 `BlockLayout` 静态槽位定义；每轮迭代
  新建作用域（与规范 ForIn/OfBodyEvaluation 一致），不再走名字回退。
- 验收：ctest 3010/3010；定向 test262（block-scope 145、switch 111、try 201、
  const 136、let 145、for 385、for-of 751、for-in 119、variable 178、with 181、
  function/assignment/arrow 等）全绿；class 套件 1 项失败为既有问题（旧
  Release 构建同样失败）。

### Phase 3 实施记录（已完成）

闭包采用**穿透捕获**：内层函数引用的外层绑定，会沿解析路径登记到每个被
穿越函数的捕获列表。因此对任一函数而言，其 Captured 引用一定落在**自己的**
`closureScope`，无需跨多层 depth 寻址。

- Sema：`registerCaptures` 为每个 owner 按首次登记顺序分配捕获槽位；
  `FunctionLayout.captures/captureSlotCount` 记录名字→槽位；Captured 且未跨
  with、非 Import、owner 是真实函数的引用标注 `slotScope=4`。
- Context：`setClosureAt` 以共享同一 Value 的方式把绑定落到 closureScope
  的静态槽位（with/导入/全局回退仍按名字定义）；`createScriptFunction`
  接收 `captureSlotCount` 并预留 `[0,count)`，避免具名函数表达式等按名字
  追加的绑定与捕获槽位冲突。
- Code/VM：新增 `set_closure_at` / `load_closure_slot` / `store_closure_slot` /
  `update_closure_slot`；`push_function` 增加捕获槽位总数操作数。VM 以入口
  execScope 的父作为当前 closureScope；槽位缺失（Environment 模式、
  with/导入回退）按名字查找。
- Compiler：函数对象创建时按 `FunctionLayout.captures` 选择
  `set_closure_at`；Captured 标识符读写与 ++/-- 走 closure 槽位指令。
- 回退边界：字段初始化器/静态块没有独立 FunctionLayout，其捕获仍走名字
  路径；直接 eval 仍整程序禁用槽位。
- 验收：ctest 3010/3010；定向 test262（function 264+451、block-scope 145、
  for 385、with 181、try 201、for-of 751、class 等）与 Phase 2 结果一致。

### Phase 4 实施记录（部分完成）

先做无风险、可独立验证的一项：`Scope::children_` 由 `std::unordered_set`
改为 `std::vector` 线性去重。绝大多数作用域只有 0-2 个子节点，省去每个子
作用域一次哈希节点分配；析构/摘除路径同步改为 `removeChild`。

新增 `neo_bench`（`tools/bench`，`NEO_BUILD_BENCH`，配合
`NEO_ENABLE_PERF_PROBE=ON`）提供三个独立基准：`locals`（函数局部变量密集）、
`closures`（闭包捕获）、`props`（属性/数组读写对照）。每个基准编译一次后
重复执行同一 Code，wall 只覆盖 VM 执行，并输出 `vm_run` /
`ctx_load` / `ctx_store` / `scope_push` / `scope_pop` 的调用次数与耗时。
Release + PERF_PROBE 基线（10 次/基准）：

| workload | ms/run | ctx_load | ctx_store | scope_push | scope_pop |
|---|---|---|---|---|---|
| locals   | 22.8 | 0 | 10（脚本顶层 1/次） | 6/次 | 6/次 |
| closures | 42.4 | 0 | 0 | 20005/次 | 20005/次 |
| props    | 71.3 | 0 | 0 | 4/次 | 4/次 |

结论：静态绑定已完全走槽位，`ctx_load` 在三个基准上均为 0；闭包基准的
`scope_push/pop` 与每轮迭代的作用域数量同阶，是后续「合并/瘦身作用域」
唯一有测量支撑的候选。

随后实施「稀有容器惰性分配」：`Scope::importBindings_`（仅模块）与
`withBindings_`（仅 with 捕获）改为 `unique_ptr`，未使用时为零开销；
`findWith/hasImport/findImport` 收口空容器判定。Scope 内联对象因此少了
两个 `unordered_map`（MSVC 下约 128B/作用域），直接降低逐迭代建作用域的
内存占用。实施后同口径复测：

| workload | ms/run（前 → 后） | 变化 |
|---|---|---|
| locals   | 22.8 → 21.8 | -4% |
| closures | 42.4 → 34.0 | -20% |
| props    | 71.3 → 62.9 | -12% |

- 验收：ctest 3010/3010；`language/statements/with` 181/181；
  `language/module-code` 582 pass / 0 fail（17 skip）。

再实施「合并冗余运行期作用域」：简单形参列表（全部是 Identifier）时，
规范只建一个 Function Environment Record（§10.2.1.2），因此参数作用域
直接复用为函数体作用域。新增 `merge_body_scope` 指令：不新建 Scope，
只在当前作用域上清 `param-init`、标 `var-scope`（并标 `merged-body` 供
直接 eval 判定词法冲突），再把 `slotScopes_[1]` 指向它。参数区与函数体区
在同一 Scope 的 `slots_` 中前后相邻，`reserve_slots` 的基线机制不变。

- 直接 eval 兼容：`arguments` 绑定标记为 var 绑定（可被 eval var 复用）；
  合并作用域上的词法声明（let/const/class）与 eval var 同名仍报 SyntaxError。
- 非简单形参（默认值/解构/rest）保持两个作用域，行为不变。
- 同口径复测：`scope_push/pop` closures 20005 → 15005/次、locals 6 → 4/次、
  props 4 → 3/次（每调用少建一个作用域）；wall 受噪声影响基本持平。
- 验收：ctest 3010/3010；test262 function 451/451、expressions/function
  264/264、eval-code 346 pass / 0 fail、generators 266/266、
  async-generator 622 pass / 0 fail、class 4405 pass / 0 fail、
  for 385/385、for-of 736 pass / 0 fail。
- computed-goto 分派评估结论（不实施）：当前 `execute()` 已是扁平函数指针
  表（`(this->*table[op])()`），处理函数体不在 `execute()` 内。改为 computed
  goto 后每个 opcode 只能是一个 `goto *labels[op]` 跳转到的 thunk，thunk 内
  仍是同一次成员函数调用——只是把「间接调用」换成「间接跳转 + 调用」，没有
  消除主要成本。要获得实质收益必须把处理函数内联进 `execute()`，那是一次
  覆盖全部指令的大规模重写，收益需先用指令级采样证明；当前无此数据，按
  ADR 的「无测量不重构」原则不实施。

## 度量与验收

- 基准：新增「函数局部密集」「闭包捕获」「属性/数组读写」三个基准，
  与 URI 全局基准分开报告。
- 指标：`vm_run` + PerfProbe `ctx_load/ctx_store/scope_push/scope_pop`。
- 每阶段门槛：ctest 全绿；定向 test262 套件全绿；无 GC gauge 累积；
  单阶段 `ctx_load+ctx_store` 相对上一阶段下降 ≥ 15%（否则回退）。

## 风险

1. **静态↔运行期作用域不对齐**导致 depth 错位：用 `enter_scope` 与断言强制。
2. **TDZ/const/参数映射**语义回归：槽位仍复用 `Binding` 元数据，逐用例覆盖。
3. **直接 eval / with**：整函数回退，不追求快路径。
4. **GC 根**：`slots_` 中的值必须继续登记/扫描，漏登记会造成悬垂。
5. **generator/async 挂起**：帧随作用域孤立化，禁止引入原生栈帧。
6. **for-let 逐迭代**：槽位复用与 depth 的交互，需在 Phase 2 明确并测试。

## 不在本 ADR 范围

- 分代 GC（ADR 另立）。
- 内联缓存 / 类型反馈。
- 指令融合与分派方式（Phase 4 再评估）。
- 模块绑定存储（保持共享 Value* 槽位）。

## 开放问题

1. 槽位下标由 ScopePass 标注到声明节点，还是由 Compiler 二次推导？
   倾向前者，避免编译器重复语义。
2. for-let 统一「逐迭代创建」还是「复用 + 重置槽位」？需结合捕获判定。
3. Cell 的 GC 表达：独立的 Data 类型，还是继续用共享 `Value*`（现活绑定模型）？
4. 是否在 Phase 1 就引入 `enter_scope`，还是先复用现有 `pushScope` 加操作数？
