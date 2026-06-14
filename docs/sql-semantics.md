# OtterBrix SQL 语义说明（接入前行为固定）

本文档沿 **解析 → 规划 → 执行 → 存储** 这条链路，梳理五个最容易在接入时误判的场景，并明确区分：哪些是**引擎保证**的行为，哪些只是**当前实现碰巧如此**（不应依赖），哪些是**已知坑**（附 roadmap 坑号，修复后会让对应测试“响亮地”失败）。

配套测试：`integration/cpp/test/test_sql_semantics.cpp`（已注册进 `integration/cpp/test/CMakeLists.txt`，构建为 `test_otterbrix`）。每条断言都在测试里固定了当前行为。

> **本文档与测试的来源与可信度**
> 所有论断均有源码出处（下方均给出 `文件:行号`）。其中事务、索引一致性、`struct.*`、ENUM 等关键行为，已由仓库内**已合入的端到端测试**佐证（非推测）。
> 但**本次撰写环境没有 C++ 工具链，也没有 Docker**（`cmake/conan/gcc/g++/clang/ninja/make/docker` 均不可用），作者**无法在此环境实跑**。因此：
> - 能从源码确定的行为 → 测试里用硬断言 `REQUIRE`。
> - 只能经验观察、作者未能实跑确认的 → 测试里标注 `VERIFY-ON-RUN`（给出最可能的期望值，请在真实构建上确认后再固化）。
> - 真正不确定的（如隐式跨类型比较）→ 写成 `WARN` 特征化用例：永远通过，但把实际行为打进 Catch2 日志，方便你看到真实结果后再收紧。
> 请按本文末“如何构建并实跑”用 Docker 跑一遍，把 `VERIFY-ON-RUN` 项确认/翻正。

## 图例

- **【保证】** 引擎语义保证，可放心依赖。
- **【实现细节】** 当前碰巧如此，依赖具体实现，**不要在生产逻辑里依赖**。
- **【坑 F#】** 已知缺陷，标注 roadmap（`docs/post-pr508-roadmap.md`）发现编号。

## 链路与基本模型（速览）

- 入口 `dispatcher->execute_sql(session, "...")` 对调用方是**同步**的：默认 autocommit（每条语句一个隐式 commit 节点），返回时该语句的 MVCC 版本已提交。注意：**一次调用只执行 SQL 串里的第一条语句**，多语句要分多次调用。
- 事务是**纯 MVCC、无锁**，按 `session_id_t` 归属。多语句共享一个事务的方式是：**复用同一个 `session_id_t`** 跨 `BEGIN ... COMMIT/ROLLBACK`。
- WAL 是 **redo-only（没有 undo）**；`ROLLBACK` 不是物理回退，而是让该事务写入的 MVCC 版本对所有人不可见。
- NULL 用 **Arrow 风格的 validity 位图**表示。**没有独立的“缺失/absent”类型**：在 typed/SQL 路径上，引用一个不存在的列/字段是**报错**，不是悄悄返回 NULL（`components/types/types.hpp` 有 `physical_type::NA` / `logical_type::NA`，但无 MISSING）。
- 游标 API：`components/cursor/cursor.hpp`（`is_success/is_error/get_error/size/chunk_data`）；值 API：`components/types/logical_value.hpp`（`value<T>/is_null/children/type`）；错误码：`core/result_wrapper.hpp:14`（`error_code_t`）。

---

## 1. 嵌套字段过滤（struct / “JSON” 列）

**机制**：SQL transformer 把 `(col).field` 这种嵌套访问**摊平成单列** `get_field` 标量表达式（见 `components/sql/transformer/utils.hpp` 关于“nested fields are flattened into a single column”的说明；摊平在 `indirection_to_field` 中取最后一段作为字段名）。因此对 struct 子字段做投影、过滤、排序，都会退化成普通单列表达式来处理。

| 行为 | 级别 | 依据 / 测试 |
|---|---|---|
| `(s.p).px` 投影/过滤/`ORDER BY` 可解析并正确求值 | 【保证】 | 摊平为 `get_field`；测试 `nested_field_filtering` 各 SECTION |
| 引用**不存在的子字段**（`(s.p).nope`）→ 报错（不是 NULL） | 【保证】 | 测试 `nested_field_filtering` “reference to a NON-EXISTENT sub-field” |
| struct 字段通配 `(s.p).*` → 报错 `unimplemented_yet` | 【坑/未实现】 | `test_correctness_bugs.cpp:215-219`（已合入）；本测试同契约 |

> 接入提示：把“缺字段=NULL”当默认是**错的**。在 typed 表/struct 上，缺字段会**报错**；要表达可空请显式建可空列并写 `NULL`。
> `VERIFY-ON-RUN`：嵌套访问投影出来的列名与内层取值（如别名 `px`、值 `10/30`、`ORDER BY ... DESC` 的行序），请实跑确认（已用 `REQUIRE` 写入期望值，若 codegen/别名不同会失败提醒）。

---

## 2. 更新后立刻查询（autocommit 可见性）

**机制**：`execute_sql` 同步返回且默认 autocommit，`UPDATE` 返回时其 MVCC 版本已提交；随后**新 session** 的 `SELECT` 立即看到新值。

| 行为 | 级别 | 依据 / 测试 |
|---|---|---|
| autocommit 下 `UPDATE` 后立刻 `SELECT` 看到新值 | 【保证】 | autocommit 每语句一个 commit 节点；测试 `update_then_read` |

> 注意区分：这里说的是**autocommit 跨语句**的读后写一致。事务内的可见性见第 4 节（读己写）。后台索引/GC 是**异步、最终一致**的——它影响内部状态时机，但**不影响**上面这条 SQL 可见性结论。

---

## 3. 同一列建哈希索引前后

**机制/语义**：二级（哈希）索引只是**查询加速器，绝不改变结果集**。索引路径与扫描路径对每个谓词必须返回相同行集（仓库索引测试族对 `= / > / < / <> / >= / <=` 均断言 scan==index）。

测试 `hash_index_same_results`：对 30 行（key 0..29）先在**无索引**时记录每个谓词的结果，再 `CREATE INDEX idx_count ON t.h (count);`，重跑同样谓词并 `REQUIRE` 与建索引前**完全一致**。

| 行为 | 级别 | 依据 / 测试 |
|---|---|---|
| 建/删索引不改变任何查询结果 | 【保证】 | 索引测试族 scan==index；本测试 `hash_index_same_results` |
| `CREATE INDEX idx ON db.coll (col);` 语法 | 【保证】 | `test_collection_sql.cpp:482,550`、`test_sql_features.cpp:3722` |
| **磁盘**哈希索引在 compaction 复用 row_id 后可能命中错误行 | 【坑 F8】 | `components/index/disk_hash_single_field_index.cpp:62-69` |

> **【坑 F8】细节**：`disk_hash_single_field_index_t::find_impl`（`disk_hash_single_field_index.cpp:62-69`）直接 `storage_ref().get_all(encoded)` 得到 row_id，并以 `txn_id=0`（对所有人可见）放入结果，**没有再校验该 row_id 是否仍是这个 key 的活行**。当一次 compaction 回收并复用了某个 row_id 后，磁盘哈希路径可能返回**错行**。
> 触发条件需要 `storage='disk'` + 一次 compaction 循环，**本测试未触发**（纯内存默认配置下不会出现），仅在此文档登记。若你生产用磁盘存储 + 频繁压缩，请重点回归这一点。

---

## 4. 事务内先写后查 / 回滚后查询

**机制**：纯 MVCC，按 `session_id_t` 归属。多语句共享事务 = **复用同一 `session_id_t`** 跨 `BEGIN ... COMMIT/ROLLBACK`（每次 `execute_sql` 只执行一条语句，故每步分开调用）。`BEGIN/COMMIT/ROLLBACK` 的降级见 `components/sql/transformer/impl/transform_transaction.cpp:16-25`。

以下均有**已合入的端到端测试**佐证：

| 行为 | 级别 | 依据 / 测试 |
|---|---|---|
| 读己写：事务内 `SELECT` 看到本事务未提交的 `INSERT` | 【保证】 | `test_sql_features.cpp:2403-2423`；本测试 `transaction_write_then_read` |
| `COMMIT` 后对外可见；`ROLLBACK` 后对所有人不可见 | 【保证】 | `test_sql_features.cpp:2295-2337`(commit)、`2339-2377`(rollback) |
| **事务内 DDL 是完全事务性的，不被拒绝**：`BEGIN` 内 `CREATE TABLE` 自见、随 `COMMIT` 发布、随 `ROLLBACK` 丢弃 | 【保证】 | `test_sql_features.cpp:2392-2453` |
| `ROLLBACK` 后二级索引保持一致（无残留项）：插入后回滚的行不会经索引路径出现；删除后回滚的行经索引路径**重新出现** | 【保证】 | `test_sql_features.cpp:3727-3788`、`3963-4029` |
| `SAVEPOINT / RELEASE / ROLLBACK TO / 两阶段提交` → 报错（未支持） | 【保证/未支持】 | `transform_transaction.cpp:23-25`（fall through 到 `nullptr`） |

> **两处“文档已过时、行为更优”的纠偏**（正是“碰巧 vs 保证”的典型）：
> - roadmap 早期说“**DDL 不允许在事务块内**（报 `DDL not allowed inside a transaction block`）”。**当前已被取代**：事务内 DDL 现在是**事务性成功**的（`test_sql_features.cpp:2392-2453` 已固定）。请按当前行为接入。
> - roadmap 的遗留跟进项“`ROLLBACK` 未发 `revert_insert` → 内存索引 PENDING 项残留”。在 **SQL 可观察层面已是干净的**（回滚后的插入不出现、回滚后的删除重现，见上表）。这至多是内部代码级注记，不是可观察 bug。

> 接入提示：要做多语句事务，**务必复用同一个 `session_id_t` 对象**；新建 session 会被当成另一个（autocommit）会话，看不到对方未提交的写。

---

## 5. 空值 / 缺字段 / 隐式类型转换

**NULL 模型**：validity 位图；无独立 MISSING 类型。**三值逻辑（3VL）**：谓词列为 NULL 的行，既不满足 `= x` 也不满足 `<> x`；只有 `IS NULL / IS NOT NULL` 能筛出 NULL。

测试 `null_missing_and_conversion`，数据 `(1,NULL),(2,5),(3,NULL),(4,7)`：

| 行为 | 级别 | 期望（测试） |
|---|---|---|
| `WHERE b = 5` | 【保证】 | 1 行（id=2） |
| `WHERE b <> 5` | 【保证（3VL）】 | 1 行（id=4）；NULL 行被排除——**不是 3 行** |
| `WHERE b IS NULL` / `IS NOT NULL` | 【保证】 | 各 2 行 |
| `SELECT b WHERE id=1` 的单元格 | 【保证】 | `is_null() == true`（`logical_value.hpp:32`） |
| `SELECT nope ...` 引用不存在列 | 【保证】 | 报错（缺列 ≠ NULL） |
| `WHERE b = '5'`（INT 列 vs 字符串字面量） | 【实现细节/待测】 | 特征化：`WARN` 打印 success/size，可能是隐式转换成功(1 行)或 `comparison_failure` |
| `WHERE b = 5.0`（INT 列 vs 浮点字面量） | 【实现细节/待测】 | 同上，特征化 |

> 隐式转换为何不确定：`promote_type` 对“字符串 + 数值”返回 `NA`（`components/types/types.hpp`，约 `:320`），即跨这两类的提升未明确定义。因此 INT 列与字符串/浮点字面量比较**到底是 coerce 还是报错，必须实跑确认**——测试已写成不会误导的 `WARN` 特征化用例，把真实结果打进日志后再决定是否固化。**生产里不要依赖隐式跨类型比较**，请显式 `CAST`。
> `VERIFY-ON-RUN`：`b <> 5` 排除 NULL（期望 1）与 `SELECT` NULL 单元格 `is_null()`，标准 SQL 应如此，仍请实跑确认。

---

## 6. ENUM 列的字符串谓词（跨文件矛盾 → 固定现行行为）

`test_collection_sql.cpp` 里有一条**过时的 TODO**，声称 `WHERE enum='label'` 返回 0 行、需 JOIN/序数绕过。但**已合入**的 `test_correctness_bugs.cpp:366-370`（`enum_scan_predicate` 6a）断言 `WHERE kind='even'` → **2 行**。本测试 `enum_string_predicate` 固定**已合入版本**的行为，并标 `VERIFY-ON-RUN`。

| 行为 | 级别 | 期望（测试） |
|---|---|---|
| `WHERE kind = 'even'`（字符串谓词压到扫描） | 【保证（已合入佐证）/待复核】 | 2 行（若实跑得 0，说明该路径回归了） |
| `WHERE kind = 0`（序数基线） | 【保证】 | 2 行（序数 0 == 'even'） |
| `WHERE kind = 'invalid_xyz'`（非法标签） | 【保证】 | 报错 |

---

## 已知坑 / 注意点汇总（按坑号）

- **【坑 F8】** 磁盘哈希索引 `find_impl` 返回 row_id 不二次校验，compaction 复用 row_id 后可能命中错行：`components/index/disk_hash_single_field_index.cpp:62-69`。仅磁盘存储 + 压缩可触发，本测试未覆盖，生产磁盘场景需回归。
- **【未实现】** `(struct).*` 字段通配 → `unimplemented_yet`（`test_correctness_bugs.cpp:215-219`）。
- **【未支持】** `SAVEPOINT / RELEASE / ROLLBACK TO / 2PC` → 报错（`transform_transaction.cpp:23-25`）。
- **【文档过时纠偏】** 事务内 DDL 现为**事务性成功**（非拒绝）；`ROLLBACK` 后二级索引在 SQL 层**一致无残留**——以当前行为为准（详见第 4 节）。
- **【跨文件矛盾】** ENUM 字符串谓词：以已合入测试为准（2 行），`test_collection_sql.cpp` 的 0 行 TODO 已过时。
- roadmap 出处：`docs/post-pr508-roadmap.md`。

---

## 如何构建并实跑（确认 VERIFY-ON-RUN）

本环境无工具链，请在带 Docker 的环境执行（仓库 README 也说明“当前版本只能用 Dockerfile 构建”）：

```bash
# 1) 构建镜像（按需选 ubuntu-22）
docker build -f docker/Dockerfile-ubuntu-22 -t otterbrix-dev .

# 2) 在容器内构建 + 跑测试（脚本：scripts/run_tests.sh）
docker run --rm -v "$PWD":/src -w /src otterbrix-dev bash scripts/run_tests.sh

# 仅跑本语义测试（Catch2 标签按用例名过滤）：
#   ./test_otterbrix "integration::cpp::sql_semantics::*"
# 看到 WARN/INFO 行即为特征化输出（隐式转换、bare 行为等）。
```

跑完后请把以下 `VERIFY-ON-RUN` / 特征化项的真实结果回报，我再据此把测试硬化：
1. 嵌套访问的投影列名与取值、`ORDER BY` 行序（第 1 节）。
2. 事务内读己写计数（第 4 节）。
3. `b <> 5` 是否排除 NULL、NULL 单元格 `is_null()`（第 5 节）。
4. `b = '5'` / `b = 5.0` 隐式跨类型比较的真实结果（第 5 节，`WARN` 日志）。
5. `WHERE kind='even'` 实际返回 2 还是 0（第 6 节）。
