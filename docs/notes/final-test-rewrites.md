# final-test 的 rewrite 集（2026-11-29）

实验文档 `final-test` 分支（cc974059）的 baseline 交给 CICO 改写；查询集合在文档仓库本地分支 `rewrite`
（`<System>/queries/rewrite/`，各自 README 有逐条结果）。只改写、不执行。

检查：`CICO_DOCS=<docs> python3 tests/rewrite_set_check.py --system neug|kuzu|neo4j --output r.json`

- 索引 catalog：Exp-1 manifest 的 `setup.neug.<workload>` 加各查询的 `parameter_setup`（`catalog_files`）；
  索引目录里 `index.cypher`/`parameter.cypher` 之外的脚本（如 `bi4/forum-country.cypher`）也注册。TPC-H 用
  `NeuG/queries/index/tpch/q*/`。
- manifest 给 BI 查询钉的索引（`rewrite_targets`）：在只含这些索引的 catalog 中单独检查（`pinned_catalog`），
  读不全时附整套 catalog 的结果。

结果：NeuG 68/71（输出全部可编译）、Kuzu 68/68、Neo4j 70/71；TPC-H 三个系统都是 15/15，18 个索引全部读到。
未改写：NeuG bi-15/19/20（WSHORTEST，编译器没有）、Neo4j bi-20（关系 FILL 上对隐藏边的 MIN 表达式）。
钉住索引没读全：bi-4（BI4_MESSAGE_COUNT，两级 FILL）、bi-11（BI11_SAME_COUNTRY_KNOWS）、bi-17（ROOT_FORUM）、
Neo4j bi-15（windowInteractionSum）；bi-14 的 case2/4 与 case1/3 反向列定义相同，读的是后者。
这些在上游 NeuG（TianshuoQi/IncGQ develop，11-26..28，改写器约 +6000 行）中已有，CICO 编译器尚未同步。

## 改动

- 编译器（`compiler/upstream/patches/cico-tpch-fill.patch`，取自文档 `NeuG/patches/tpch-fill-fixes.patch`
  中能用于本编译器的部分）：FILL 表达式里的 DATE 字面量/类型、CONTAINS/STARTS WITH/ENDS WITH（NeuG 按正则求值）、
  CAST 成 DOUBLE 的 SUM 源视为非空；节点 FILL 的 SUM/MIN/MAX 在必选 MATCH 中读取时加组存在性测试
  （行数状态 > 0），否则没有匹配的锚点会以默认值留下（TPC-H Q14/Q15/Q20 等）。
- 方言：Kuzu/NeuG 把 DATE 字面量打印成 `CAST('…' AS DATE)`（绑定后就是该字面量，`date('…')` 是函数调用）；
  Neo4j 前端 `date(x)` → `CAST(x AS DATE)`；Kuzu/Neo4j 的 `=~ '.*P.*'` → 内部 `CONTAINS 'P'`，打印时反向，
  `=~ $p` 在参数特化时内联，带正则元字符的 `CONTAINS '…'` 拒绝（`normalize.regex_contains`）。
- 中间件：部分 QueryPart 没选到索引时也尝试参数特化；未起别名的 RETURN 属性项被改写替换后，打印成原列名的别名
  （`printer.print(output_columns=…)`，校验时按同名比较）。
- 新增 `schemas/tpch.yaml`、`profiles/tpch-neo4j.yaml`、`tests/workloads.py` 的 tpch、`tests/test_tpch_rewrites.py`。

回归：旧的 jcloud-exp rewrite 集结果不变（NeuG 60/60、Kuzu 63/63、Neo4j 63/63）；单测 199/199（5 跳过）。

## GDS 投影前后的 QueryPart（f5bbb32 之后）

带内嵌查询的过程调用（`gds.graph.project.cypher`）原来只改写字符串里的查询，调用前能转换的 QueryPart 不改写。
现在内嵌查询改写并拼回后，整条语句再走普通的 QueryPart 流程：过程调用所在的 part 原样保留，之前的 part 照常改写、校验。
调用之后的 part 仍然无法改写（YIELD 的列没有 stub）。final-test 的 Neo4j bi-15/19/20 调用之后只有端点查找，结果不变；
旧 jcloud-exp Neo4j rewrite 集 63/63 不变；单测 201/201（5 跳过）。
