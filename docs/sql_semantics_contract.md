# OtterBrix SQL 语义合约

> 本文档顺着 **解析 → 规划 → 执行 → 存储** 链路，梳理引擎中容易被误解的 SQL 行为。
> 每条行为标注三类标签之一：

| 标签 | 含义 |
|------|------|
| **[保证]** | 代码逻辑明确强制，重构后仍应成立 |
| **[现状]** | 当前实现的副产品，可能随重构改变 |
| **[非标准]** | 偏离 SQL:2003 标准 |

对应集成测试：`integration/cpp/test/test_sql_semantics_contract.cpp`

---

## 1. 空值 (NULL) 处理

### 1.1 比较运算符对 NULL 的行为 [保证]

`col OP NULL`（其中 OP 为 `=`, `!=`, `<`, `>`, `<=`, `>=`）**始终返回空结果**（0 行）。

**实现链路**：解析器将 `NULL` 作为参数绑定到 `parameter_id_t`；`full_scan.cpp:217-231` 的 `await_async_and_resume` 检测到参数为 NULL 且比较类型不是 `is_null`/`is_not_null`，直接返回空 `output_`，跳过扫描。

**例外**：`col ALL(NULL)`（ALL 量化器）设置 `null_param_skip_filter = true`，跳过过滤扫描全部行——这是对 `ALL(空集)` 的空虚真解释。

**推论**：必须使用 `IS NULL` / `IS NOT NULL` 来检测空值。`WHERE col = NULL` 永远不会匹配任何行，即使 col 中的值确实是 NULL。

### 1.2 标量算术对 NULL 的行为 [非标准]

**⚠️ 重要偏离**：OtterBrix 的标量算术 **不传播 NULL**。当一个操作数为 NULL 时，引擎用该类型的默认构造值 (`T{}`) 替代：

| 表达式 | 结果 | SQL 标准应为 |
|--------|------|-------------|
| `NULL + 5` | `5` | `NULL` |
| `NULL * 10` | `0` | `NULL` |
| `NULL - 3` | `-3` | `NULL` |
| `NULL \|\| 'hello'` | `'hello'` | `NULL` |
| `NULL + NULL` | `NULL` | `NULL`（碰巧一致） |

**实现**：`logical_value.cpp:927-939` 中的 `op` 模板——当 `value1.is_null()` 时用 `T{}` 作为左操作数；当 `value2.is_null()` 时用 `T{}` 作为右操作数。当两者均为 NULL 时直接返回 NULL。

**影响范围**：此路径主要在常量折叠阶段（planner 的 `constant_folding.cpp`）和纯标量表达式求值中触发。列数据的向量化算术走另一条路径（见 1.3）。

### 1.3 向量算术对 NULL 的行为 [保证]

列数据的向量化算术运算 **正确传播 NULL**：当任一操作数的 validity 位为 0（NULL）时，结果的 validity 位也设为 0。

**实现**：`arithmetic.cpp` 中的 `binary_div_wrapper` 等模板在逐元素循环中检查 `is_zero` 并调用 `output.validity().set_invalid(i)`。

### 1.4 除零行为——三路分歧 [现状]

除零的处理因操作数来源不同而有三种不同行为：

| 路径 | 示例 | 行为 | 源码 |
|------|------|------|------|
| 纯标量 ÷ 标量零 | `SELECT 10/0` | **报错** `arithmetics_failure: "division by zero"` | `arithmetic_eval.cpp:420-427` |
| 向量 ÷ 标量零 | `SELECT col/0 FROM t` | **报错** `arithmetics_failure: "division by zero"` | `arithmetic_eval.cpp:398-404` |
| 向量 ÷ 向量零 | `SELECT a/b FROM t`（b 为列，某些行值为 0） | 该行结果为 **NULL** | `arithmetic.cpp:70-71, 82-83` |

`%`（取模）操作同样遵循此分歧。

### 1.5 排序中 NULL 的位置 [现状]

NULL 被视为 **最大值**（`compare_raw` 中 NULL 返回 `1`）。排序方向在 `operator()` 中反转：

| 排序方向 | NULL 位置 | 说明 |
|---------|----------|------|
| `ORDER BY col ASC` | **末尾** | 所有非 NULL 值升序排列后，NULL 排在最后 |
| `ORDER BY col DESC` | **首位** | NULL 作为"最大值"在降序中排第一 |

这与 **PostgreSQL 默认行为**一致（ASC→NULLS LAST，DESC→NULLS FIRST）。

**实现**：`sort.cpp:38-46`（`compare_raw` 的 NULL 处理）和 `sort.hpp:39`（方向反转）。

**⚠️ 注意**：SQL 语法中的 `NULLS FIRST` / `NULLS LAST` 子句虽被解析器接受（`parsenodes.h:1023`），但 **未被物理计划生成器或排序算子使用**——是死代码。

### 1.6 聚合函数中的 NULL [保证]

所有聚合函数 **跳过 NULL**：

- `SUM(col)`：跳过 NULL 行求和；全为 NULL 时返回 NULL
- `COUNT(*)`：计数所有行（含 NULL）
- `COUNT(col)`：仅计数非 NULL 行
- `MIN(col)` / `MAX(col)`：跳过 NULL；全为 NULL 时返回 NULL
- `AVG(col)`：跳过 NULL 行计算均值；除零时返回 NULL

**实现**：聚合内核（`aggregate.cpp`）在循环中调用 `v.is_null(i)` 并 `continue`。

### 1.7 ANY/ALL 数组中的 NULL [现状]

`col = ANY(ARRAY[1, NULL, 3])` 或 `col = ALL(ARRAY[1, NULL, 3])`：

数组中的 NULL 元素被 **静默跳过**（`full_scan.cpp:112-119`，`if (coerced.is_null()) continue`）。

- `ANY`：等价于 OR 组合，跳过 NULL 不影响（其余元素仍可匹配）
- `ALL`：等价于 AND 组合，跳过 NULL 等同于忽略该条件
- 如果所有元素均 coerced 为 NULL，`ANY` 产生空 OR（永假→0 行），`ALL` 产生空 AND（空虚真→全部行）

### 1.8 一元运算的 NULL 传播 [保证]

`SQRT(NULL)`, `ABS(NULL)`, `FACTORIAL(NULL)`, `BIT_NOT(NULL)` 等一元运算 **正确返回 NULL**。

**实现**：`logical_value.cpp:145new453`，每个一元方法开头检查 `value.is_null()` 并直接返回。

---

## 2. 隐式类型转换

### 2.1 WHERE 过滤中的参数自动转换 [保证]

当 WHERE 条件中参数类型与列类型不同时，引擎自动调用 `param_value.cast_as(col_type)` 进行转换：

- **字符串参数 → 整数列**：`WHERE int_col = '20'` → `'20'` 转换为 `20`，匹配 int_col=20 的行
- **整数参数 → 字符串列**：`WHERE str_col = 20` → `20` 转换为 `'20'`，匹配 str_col='20' 的行
- **不可转换的字符串 → 整数列**：`WHERE int_col = 'abc'` → `cast_as` 返回 NULL，引擎回退使用原始未转换值（结果取决于后续比较逻辑，通常不匹配任何行）

**实现**：`full_scan.cpp:147-178`，`transform_predicate` 的默认分支。

### 2.2 ENUM + 字符串字面量 [保证]

当列类型为 ENUM 且参数为 STRING_LITERAL 时，引擎在 ENUM 字典中查找字符串：
- 找到 → 转换为 INT32 序号（ENUM 物理存储为 INT32）
- 未找到 → 返回错误

**实现**：`full_scan.cpp:149-166`。

### 2.3 数值提升规则 [保证]

二元算术运算中，两个不同数值类型的提升规则（`promote_type`，`types.hpp:320-346`）：
- **同符号**：取更宽的类型（枚举值更大的）
- **混合符号**：将无符号类型提升到等价的有符号类型后取最大值
- **duration + duration**：返回 NA（尚未实现）

---

## 3. 事务与 MVCC

### 3.1 同事务自写立即可见 [保证]

在同一事务中，INSERT/UPDATE/DELETE 后立即 SELECT **可以看到刚写入的数据**。

**实现**：MVCC 可见性规则（`row_version_manager.cpp:22-37`）的第一条——`id == txn.transaction_id → visible`（自己的写入始终可见）。

### 3.2 跨事务可见性延迟 [保证]

一个事务的修改 **仅在 `publish()` 完成后** 对其他事务可见。完整的提交流水线为：

1. `commit()` 分配 `commit_id` 并加入 `in_flight_commits_`
2. `storage_publish_commits` / `storage_publish_deletes` 更新存储版本戳
3. WAL fsync 完成
4. `publish(commit_id)` 从 `in_flight_commits_` 移除并推进 `published_horizon_`

在第 4 步之前拍摄快照的事务看不到本次提交。

### 3.3 ROLLBACK 擦除写入 [保证]

- **INSERT 回滚**：`revert_append(row_start, count)` 物理清除追加的行（version info 清零）
- **DELETE 回滚**：`revert_all_deletes(txn_id)` 将 `delete_id` 恢复为 `NOT_DELETED_ID`
- **UPDATE 回滚**：组合效果——新追加的行被清除，旧行的删除标记被恢复

**实现**：`operator_abort_transaction_t` 协调 `storage_revert_appends` + `storage_revert_deletes` + 索引 `revert_insert`/`revert_delete`。

### 3.4 裸 COMMIT（无 BEGIN）[保证]

没有对应 BEGIN 的 COMMIT 是 **合法的空操作**——不分配 commit_id，不推进 GC 水位线。

**实现**：`executor_t` 的 `txn_commit_drain_msg` 处理中，当找到的事务 `!has_accumulated()` 时走 abort 路径（跳过提交）。

### 3.5 显式事务内的 DDL [保证]

`BEGIN; CREATE TABLE t(...); INSERT INTO t; SELECT FROM t; COMMIT;` 中的 DDL：

- CREATE TABLE 的 catalog 行（pg_class, pg_attribute 等）在当前事务内通过 MVCC 自写规则可见
- 发布延迟到 COMMIT
- ROLLBACK 会丢弃整个事务（包括 DDL 创建的表和索引）

---

## 4. 索引行为

### 4.1 哈希索引仅支持等值查询 [保证]

哈希索引（`hash_single_field_index_t`）的 `lower_bound_impl()` 和 `upper_bound_impl()` 抛出 "not supported" 异常。范围查询（`<`, `>`, `<=`, `>=`, `BETWEEN`）**无法使用哈希索引**，回退到全表扫描。

**实现**：`hash_single_field_index.cpp:50-51`。

### 4.2 索引选择启发式 [现状]

物理计划生成器在以下 **全部** 条件满足时选择索引扫描：
1. 谓词是单一纯比较（非 AND/OR 组合）
2. 比较类型为 `eq`, `lt`, `lte`, `gt`, `gte` 之一
3. 比较的一侧是列引用、另一侧是参数
4. 该列上存在索引
5. 对于范围查询，索引不能是哈希类型

**实现**：`create_plan_match.cpp:10new56` + `index_selection_helpers.hpp:28-74`。

### 4.3 CREATE INDEX 全量回填 [保证]

`CREATE INDEX` 执行 4 阶段回填：
1. 注册索引并在 pg_index 中标记 `indisvalid=false`
2. 全表扫描 (`storage_scan_segment`) + 批量插入 (`insert_rows`)
3. WAL 追赶循环（最多 10 轮），重放并发写入
4. 翻转 `pg_index.indisvalid = true`

如果追赶未收敛（高写入负载），CREATE INDEX 失败。

### 4.4 索引与 MVCC [保证]

索引条目携带 `insert_id` 和 `delete_id` 戳，与表的 MVCC 版本管理同步：
- `insert_txn_impl()`：`insert_id = txn_id`
- `commit_insert_impl()`：`insert_id = commit_id`
- `revert_insert_impl()`：从 multimap 中擦除
- `revert_delete_impl()`：恢复 `delete_id = NOT_DELETED_ID`

索引查找 (`search()`) 使用 `index_entry_visible()` 过滤不可见条目。

---

## 5. UPDATE 语义

### 5.1 存储层：DELETE + INSERT [保证]

UPDATE **不是原地修改**。存储层执行：
1. 旧行标删除：`delete_id = txn_id`
2. 新行追加到表末尾：`insert_id = txn_id`，获得新 row_id

**实现**：`table_storage_adapter.hpp:222-241`。

**⚠️ 全列重写**：`data_table_t::update()` 重写目标行的 **所有列**——要更新单个字段，调用方必须先读回完整行、打补丁、写回整行。

### 5.2 索引层：mark_delete + insert [保证]

UPDATE 对有索引的列执行：
1. `mark_delete`：旧索引条目的 `delete_id = txn_id`
2. `insert`：新索引条目的 `insert_id = txn_id`

**实现**：`manager_index.cpp:875-903`，`update_rows` 方法。

### 5.3 UPDATE 后立刻查询 [保证]

同一事务中 UPDATE 后 SELECT：
- 通过 MVCC 自写规则，旧行不可见（`delete_id == txn_id`），新行可见（`insert_id == txn_id`）
- 如果查询走索引路径，旧索引条目的 `delete_id == txn_id` 使其不可见，新索引条目的 `insert_id == txn_id` 使其可见

---

## 6. 动态 Schema (relkind='g')

### 6.1 创建方式 [保证]

`CREATE TABLE name();`（空列列表）创建 `relkind='g'` 表——类似 MongoDB 的无模式表。

### 6.2 缺字段返回 NULL [保证]

当 SELECT 返回的列集是所有 INSERT 形状的并集时，某行缺少某列的值为 **NULL**。

**示例**：
```sql
INSERT INTO docs (name, age) VALUES ('Alice', 30);
INSERT INTO docs (name, email) VALUES ('Bob', 'b@x');
SELECT * FROM docs;
-- Alice 的 email 为 NULL；Bob 的 age 为 NULL
```

### 6.3 Schema 自动扩展 [保证]

每次 INSERT 新列名时，`operator_computed_field_register_t` 自动在 `pg_computed_column` 中注册新列。

### 6.4 不支持列名中带引号的嵌套路径 [现状]

动态 Schema 不支持 `{city: 'NYC'}` 风格的 JSON 语法。STRUCT 值需使用 `ROW(...)` 语法。

---

## 7. 嵌套字段过滤

### 7.1 点号路径导航 [保证]

`WHERE struct_col.field = value` 通过 `table_indices` 路径向量导航 struct 层级：

1. 解析器生成 `ColumnRef` 含多段路径
2. 验证阶段将路径解析为 `key_t::path()` 中的数值索引
3. 扫描时 `row_group_t::check_predicate` 沿 `sub_columns` 链逐级下降到叶子列
4. 叶子列执行实际的值比较

**实现**：`row_group.cpp:182-236`。

### 7.2 IS NULL 检查嵌套字段 [保证]

`WHERE struct_col.field IS NULL` 沿相同路径导航到叶子列，然后检查 `column_data_t::check_validity(row_id)`。

### 7.3 NULL struct 上的比较 [保证]

当整个 struct 为 NULL 时，任何比较过滤都返回 false（拒绝该行）。

**实现**：`column_data.cpp:421-458`，STRUCT 物理类型的特殊分支先检查 validity。

---

## 附录：源文件索引

| 行为领域 | 关键源文件 |
|---------|-----------|
| NULL 比较短路 | `components/physical_plan/operators/scan/full_scan.cpp` |
| NULL 标量算术 | `components/types/logical_value.cpp` |
| NULL 向量算术 | `components/vector/arithmetic.cpp` |
| 除零错误 | `components/physical_plan/operators/arithmetic_eval.cpp` |
| 排序 NULL 位置 | `components/physical_plan/operators/sort/sort.cpp`, `sort.hpp` |
| 类型转换矩阵 | `components/types/types.hpp`, `types.cpp` |
| 过滤参数转换 | `components/physical_plan/operators/scan/full_scan.cpp` |
| MVCC 可见性 | `components/table/row_version_manager.cpp` |
| 事务管理 | `components/table/transaction_manager.cpp` |
| 哈希索引 | `components/index/hash_single_field_index.cpp` |
| 索引回填 | `components/physical_plan/operators/operator_create_index_backfill.cpp` |
| 索引选择 | `components/physical_plan_generator/impl/create_plan_match.cpp` |
| UPDATE 存储 | `components/table/table_storage_adapter.hpp` |
| 动态 Schema | `components/physical_plan/operators/operator_computed_field_register.cpp` |
| 嵌套字段过滤 | `components/table/row_group.cpp` |
