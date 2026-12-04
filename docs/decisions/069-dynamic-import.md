# ADR-069: 动态 import 与宿主模块加载

- 状态: 设计中 (2026-12-04)
- 决策者: aserjoker（项目负责人） + CodeAgent
- 关联: ADR-011（Context 门面）、ADR-044（从作用域树可达）、ADR-059（模块绑定与链接）、
  ADR-060（VM 框架）、ADR-061（Compiler 框架）、ADR-064（模块顶层 await）

## 背景

动态 `import()` 的求值骨架已经具备：

- Parser 产出 `ImportExpression{source, options}`；
- Compiler 求值 source、求值 options 后丢弃（保留副作用），发射 `dynamic_import`；
- VM 取 `code_->moduleId` 作 referrer，调用 `Context::importModuleDynamic`；
- `importModuleDynamic` 建 Promise → ToString → 相对 referrer 解析 → `importModule(id)`；
- 模块顶层 await 未完成时等待环根求值 Promise（ADR-064）。

但 test262 `language/expressions/dynamic-import` 仍有 260 个失败，根因不在求值，
而在两处基础设施缺失：

1. **宿主无法按 id 加载模块**。`importModule(id)` 对未登记的模块直接返回空导出对象，
   既不读文件也不报错。test262 的 `*_FIXTURE.js` 因此从未被加载，导入方看到的是
   空命名空间。
2. **Module Namespace exotic 内部方法不完整**。导出描述符、删除、赋值、可扩展性、
   键序、`@@toStringTag` 属性特性均与 §10.4.6 不符。

此外，宿主（例如自定义标准库）需要一个**统一的模块注入点**，能在不触碰文件系统的
前提下提供虚拟模块。

## 目标

- 引擎提供宿主模块加载钩子，`import()` 与静态 `import` 共用同一加载路径。
- 钩子同时作为**自定义模块（虚拟标准库）注入点**。
- 补齐 Module Namespace exotic 语义。
- test262 `language/expressions/dynamic-import` 失败清零（`import-attributes` /
  `import-defer` 除外）。

## 非目标

- `import attributes` / `import defer`：`options` 仍只求值副作用，不传给宿主。
- 宿主的 bare-specifier 映射策略：引擎原样传递 id，由宿主决定。
- 解析失败的跨调用缓存（非规范可观测行为）。

## 决策

### 1. 命名与分层

现有 `ModuleLoader` 表示「执行已登记模块的原生代码」，与新钩子语义冲突。重命名：

| 名称 | 语义 |
|---|---|
| `ModuleLoader`（新） | 宿主按 id **加载**模块：解析、读取/合成源码、编译并登记 |
| `ModuleExecutor`（旧 `ModuleLoader` 重命名） | 执行已登记模块的原生代码 |

对应 API：

```cpp
// Module.h
// 宿主按已解析 id 加载模块：成功时须通过 setModuleCompilation / setModuleExecutor
// 完成登记并返回 nullptr；无法解析、读取或编译失败返回 Exception/Fatal。
using ModuleLoader = Value* (*)(IContext* ctx, std::string_view id, void* userData);

// 执行已登记模块的原生代码（原 ModuleLoader）。
using ModuleExecutor = Value* (*)(IContext* ctx, Value* exports);

// IContext.h
virtual void setModuleLoader(ModuleLoader loader, void* userData) = 0;
virtual void setModuleExecutor(std::string_view id, ModuleExecutor executor) = 0;
```

**职责边界**：引擎负责「相对 referrer 的路径解析 + 模块缓存 + 实例化/链接/求值」；
宿主只负责「id → 源码 → 编译产物」。引擎核心不依赖 frontend/compiler，保持分层。

### 2. 加载流程

`importModule(id)` 在「无 compilation、无 executor、未 loaded/loading」分支前插入：

```text
if (hostLoader_ != nullptr && !mod->loaded && !mod->loading &&
    mod->compilation.code == nullptr && mod->executor == nullptr) {
    Value* err = hostLoader_(this, id, hostLoaderData_);
    if (err != nullptr) return err;   // 解析/编译失败 → 透传
    // 重新取 mod：hook 内 setModuleCompilation 已填充
}
```

- hook 返回错误：动态 import 侧 reject，静态 import 侧沿既有错误通道抛出。
- hook 未登记（`nullptr`）：保持旧行为（返回当前导出对象），不破坏既有单测。
- 已通过 `setModuleCompilation` / `setModuleExecutor` 预登记的模块不经过 hook。

### 3. 动态 import 语义

- **Promise 创建先于 ToString**（§13.3.10.1 步骤 5），现状已符合。
- **ToString 抛错**：reject 原始抛出值（`ExceptionData::child`），不包装。
- **加载/链接/求值失败**：reject 同一原因；重复 import 已失败模块返回缓存的
  `evaluationError`（ADR-064）。
- **referrer**：脚本与 eval 均用 `code_->moduleId`（宿主文件名）。eval 的合成文件名
  `<file> <evalScript>` 经 `dirnameOf` 仍得到正确目录，无需特殊处理。
- **options**：求值后丢弃，显式标注 `import attributes: not implemented`。

### 4. Module Namespace exotic（§10.4.6）

| 内部方法 | 行为 |
|---|---|
| `getOwnProperty` | 字符串导出 → `{value, writable:true, enumerable:true, configurable:false}`；`@@toStringTag` → `{value:"Module", writable:false, enumerable:false, configurable:false}`；其余不存在 |
| `defineProperty` | 公开路径一律 `false`；内部建导出改走 `defineExport()` |
| `deleteProperty` | 导出键与 `@@toStringTag` → `false`；其他字符串/symbol → `true` |
| `setProperty` | 一律 `false`（不抛）；strict 由调用方按 false 转 TypeError |
| `isExtensible` | `false` |
| `preventExtensions` | `true` |
| `ownKeys` | 字符串导出按码元升序，后接 `@@toStringTag` |
| `@@toStringTag` | `writable=false, enumerable=false, configurable=false` |

内部创建：新增 `ModuleNamespaceType::defineExport(ctx, self, key, slot)`，存槽位并置
`writable=true/enumerable=true/configurable=false`；`Context::exportSlot` 与
`createModuleNamespace` 改调它。

### 5. 宿主注入自定义模块

`ModuleLoader` 是自定义标准库的**唯一注入点**。宿主在回调中按 id 分派：

```cpp
Value* hostLoader(IContext* ctx, std::string_view id, void* user) {
    if (id == "neo:std/math") {
        // 方式 A：内存源码 → 编译为模块
        auto compilation = compileModule(id, kMathSource);   // 宿主侧 Parser/Sema/Compiler
        if (!ctx->setModuleCompilation(id, std::move(compilation))) return oom;
        return nullptr;
    }
    if (id == "neo:std/native") {
        // 方式 B：原生执行器（无需源码）
        ctx->setModuleExecutor(id, nativeStdExecutor);
        return nullptr;
    }
    return loadFromDisk(ctx, id);   // 或返回 TypeError
}
```

注入的虚拟模块与文件模块**完全同构**：同一缓存、只求值一次、导出为活绑定、
参与循环依赖与顶层 await。宿主可拦截任意 id（含 bare specifier 与自定义 scheme），
引擎不感知其来源，也从不直接访问文件系统。

### 6. test262 runner

runner 注册 `ModuleLoader`：

```text
resolve id → <test262Root>/test/<id>
  读取失败        → TypeError("Failed to resolve module specifier ...")
  Parser(SourceType::Module) / Sema / Compiler(CompilerOptions{id}) 失败 → SyntaxError
  成功            → setModuleCompilation(id, compilation)，返回 nullptr
```

同一文件既作 Script 执行、又被 `import()` 作 Module 加载（如
`eval-self-once-script.js`），两条编译路径互不影响。模块 id 统一用 runner 的相对
路径，与 `code_->moduleId` 一致。

## 后果

- 引擎新增一个宿主回调与一次模块登记重定向；既有预登记路径不变。
- `ModuleLoader` → `ModuleExecutor` 是公共 API 重命名，需同步单测与文档。
- Module Namespace 的公开 `defineProperty` 不再能建导出，内部调用方统一改走
  `defineExport`。
- 宿主获得统一的自定义模块能力，无需引擎内置任何标准库路径。

## 分阶段实施

| 阶段 | 内容 | 验收 |
|---|---|---|
| P1 | 重命名 + `ModuleLoader` 钩子 + `importModule` 接线 + runner 宿主 | usage/assignment/根目录大量转 pass |
| P2 | Module Namespace exotic 补齐 | namespace 40 → 0 |
| P3 | catch：ambiguous / circular / not-exist 的链接错误传播复核 | catch 75 → 0 |
| P4 | 动态 import 收口单测 + 全量回归 | dynamic-import 260 → 0（除 skip） |

## 实现状态

- P1–P4 已实现。
- `language/expressions/dynamic-import`：523 pass / 0 fail / 482 skip（skip 为
  import attributes / import defer 等未实现特性）。
- 附带修复：副作用导入 `import "x"` 记录为依赖；TLA 循环 SCC 中异步成员继承
  祖先索引并以环根 `[[EvaluationError]]` 拒绝；`importModuleDynamic` 的匿名
  Promise 以 `PinGuard` 钉住；eval 的动态 import referrer 继承调用方 script id。
- 单测同步：native executor 改用 `define` + `exportBinding` 建导出；命名空间
  可变性测试按 §10.4.6 断言。
