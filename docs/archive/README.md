# 历史归档

归档日期：2026-11-27。这里保存过期、重复、阶段性或不再用于当前开发的资料。旧压测、容量排名、测试通过数和缺失项判断均不作为当前 checkout 的验收依据。

[当前开发资料](../current/README.md)是接手入口。归档文件保留原文，含原来的日期、状态、命令与路径；这些内容可能互相冲突，或指向已经不存在的环境。归档中的相对源码链接也可能沿用原位置，应结合下表的原路径定位。

## 本轮处理

- 原首页完整归档为 [README_BEFORE_REORGANIZATION.md](README_BEFORE_REORGANIZATION.md)，新首页仅保留定位、构建和文档入口。
- 协程升级、共享栈、调度器原型、基础设施对比、旧交接与旧 Demo 计划统一转为历史资料。
- 历史测试报告、网关对比压测说明、调度器实验结果与配套 JSON/JSONL 统一归档；未重跑压测。
- 日志与 Demo 操作手册移到 `docs/current/`；旧测试索引由新的开发测试入口替代。
- C++、CMake、运行 YAML、数据库、压力工具和测试源码保留；仅同步覆盖统计脚本读取归档文档的路径。
- `AGENTS.md`、`CLAUDE.md` 保留原位；原 `other/` 中的本地文档移至 `docs/archive/other/`，继续由 Git 忽略。`other/fix-clangd.sh` 属于本地脚本，保留原位。

## 搬迁与核对

[MANIFEST.json](MANIFEST.json) 记录全部原路径、新路径、分类理由、原 Git 跟踪属性及搬迁前 SHA-256。归档文件均保留原始字节；当前操作手册在搬迁后补充了核查边界，因此清单中的哈希是它们的搬迁前版本。

如需撤销整理，可根据清单逐项移回；首页原副本和当前新首页应分别保留，避免覆盖。原 `other/` 资料在本地可读，但不会因为此次整理自动进入 Git 跟踪。

本轮未配置构建、未运行 C++ 回归或 sanitizer、未启动或部署服务。历史报告无法补足这些当前验证。

## 分类清单

| 原路径 | 归档文件 | 原因 |
| --- | --- | --- |
| `CORE_HARDENING_REPORT.md` | [CORE_HARDENING_REPORT.md](CORE_HARDENING_REPORT.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `COROUTINE_COMPARISON_SUMMARY.md` | [COROUTINE_COMPARISON_SUMMARY.md](COROUTINE_COMPARISON_SUMMARY.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_FCONTEXT_MIGRATION_PLAN.md` | [COROUTINE_FCONTEXT_MIGRATION_PLAN.md](COROUTINE_FCONTEXT_MIGRATION_PLAN.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_FCONTEXT_TEST_PLAN.md` | [COROUTINE_FCONTEXT_TEST_PLAN.md](COROUTINE_FCONTEXT_TEST_PLAN.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_IMPL_DEEP_DIVE.md` | [COROUTINE_IMPL_DEEP_DIVE.md](COROUTINE_IMPL_DEEP_DIVE.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_INDUSTRY_COMPARISON.md` | [COROUTINE_INDUSTRY_COMPARISON.md](COROUTINE_INDUSTRY_COMPARISON.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_KERNEL_TEST_PLAN.md` | [COROUTINE_KERNEL_TEST_PLAN.md](COROUTINE_KERNEL_TEST_PLAN.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_QUICK_REF.md` | [COROUTINE_QUICK_REF.md](COROUTINE_QUICK_REF.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_SCHEDULER_BASIC_TEST_REPORT.md` | [COROUTINE_SCHEDULER_BASIC_TEST_REPORT.md](COROUTINE_SCHEDULER_BASIC_TEST_REPORT.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_TWO_MODES_ANALYSIS.md` | [COROUTINE_TWO_MODES_ANALYSIS.md](COROUTINE_TWO_MODES_ANALYSIS.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_UPGRADE_IMPL.md` | [COROUTINE_UPGRADE_IMPL.md](COROUTINE_UPGRADE_IMPL.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `COROUTINE_UPGRADE_VISION.md` | [COROUTINE_UPGRADE_VISION.md](COROUTINE_UPGRADE_VISION.md) | 协程旧对比、迁移方案或阶段报告；ucontext/共享栈/FIFO 等描述不宜当作当前实现 |
| `ENV_INFRA_COMPARISON.md` | [ENV_INFRA_COMPARISON.md](ENV_INFRA_COMPARISON.md) | 旧基础设施差距分析；部分缺失项已存在，含未经本轮复核的对比判断 |
| `FIBER_ERRNO_TEST_REPORT.md` | [FIBER_ERRNO_TEST_REPORT.md](FIBER_ERRNO_TEST_REPORT.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `FIBER_STACK_CAPACITY_REPORT.md` | [FIBER_STACK_CAPACITY_REPORT.md](FIBER_STACK_CAPACITY_REPORT.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `FRAMEWORK_ABSTRACTION_REPORT_2026-09-20.md` | [FRAMEWORK_ABSTRACTION_REPORT_2026-09-20.md](FRAMEWORK_ABSTRACTION_REPORT_2026-09-20.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `FRAMEWORK_INFRASTRUCTURE_MODULES.md` | [FRAMEWORK_INFRASTRUCTURE_MODULES.md](FRAMEWORK_INFRASTRUCTURE_MODULES.md) | 旧基础设施差距分析；部分缺失项已存在，含未经本轮复核的对比判断 |
| `INFRASTRUCTURE_COMPARISON.md` | [INFRASTRUCTURE_COMPARISON.md](INFRASTRUCTURE_COMPARISON.md) | 旧基础设施差距分析；部分缺失项已存在，含未经本轮复核的对比判断 |
| `KERNEL_FRAMEWORK_COVERAGE_2026-09-20.md` | [KERNEL_FRAMEWORK_COVERAGE_2026-09-20.md](KERNEL_FRAMEWORK_COVERAGE_2026-09-20.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `KERNEL_FRAMEWORK_RETEST_PLAN_2026-09-20.md` | [KERNEL_FRAMEWORK_RETEST_PLAN_2026-09-20.md](KERNEL_FRAMEWORK_RETEST_PLAN_2026-09-20.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `KERNEL_FRAMEWORK_TEST_REPORT_2026-09-20.md` | [KERNEL_FRAMEWORK_TEST_REPORT_2026-09-20.md](KERNEL_FRAMEWORK_TEST_REPORT_2026-09-20.md) | 历史实现、回归或覆盖报告；不代表当前 checkout 已验证 |
| `README.md` | [README_BEFORE_REORGANIZATION.md](README_BEFORE_REORGANIZATION.md) | 整理前的完整首页；含 ucontext 旧描述、历史压测结论及旧测试索引 |
| `WORKER_STEALING_IMPLEMENTATION_REPORT.md` | [WORKER_STEALING_IMPLEMENTATION_REPORT.md](WORKER_STEALING_IMPLEMENTATION_REPORT.md) | 调度器阶段方案、实现记录或原型性能报告；现状以 exec.h/exec.cpp 为准 |
| `WORKER_STEALING_PERFORMANCE_REPORT.md` | [WORKER_STEALING_PERFORMANCE_REPORT.md](WORKER_STEALING_PERFORMANCE_REPORT.md) | 调度器阶段方案、实现记录或原型性能报告；现状以 exec.h/exec.cpp 为准 |
| `WORKER_STEALING_SCHEDULER_PLAN.md` | [WORKER_STEALING_SCHEDULER_PLAN.md](WORKER_STEALING_SCHEDULER_PLAN.md) | 调度器阶段方案、实现记录或原型性能报告；现状以 exec.h/exec.cpp 为准 |
| `FRAMEWORK_ABSTRACTION_RESULTS_2026-09-20.json` | [FRAMEWORK_ABSTRACTION_RESULTS_2026-09-20.json](FRAMEWORK_ABSTRACTION_RESULTS_2026-09-20.json) | 历史测试机器可读结果，与对应归档报告配套 |
| `KERNEL_FRAMEWORK_COVERAGE_RESULTS_2026-09-20.json` | [KERNEL_FRAMEWORK_COVERAGE_RESULTS_2026-09-20.json](KERNEL_FRAMEWORK_COVERAGE_RESULTS_2026-09-20.json) | 历史测试机器可读结果，与对应归档报告配套 |
| `other/API_GATEWAY_STUDY_GUIDE.md` | [other/API_GATEWAY_STUDY_GUIDE.md](other/API_GATEWAY_STUDY_GUIDE.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/ARC_PLAN.md` | [other/ARC_PLAN.md](other/ARC_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/AUTH_PLAN.md` | [other/AUTH_PLAN.md](other/AUTH_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/BRONX_ENHANCE_PLAN.md` | [other/BRONX_ENHANCE_PLAN.md](other/BRONX_ENHANCE_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/DEMO_PLAN.md` | [other/DEMO_PLAN.md](other/DEMO_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/GATEWAY_CHAIN_PLAN.md` | [other/GATEWAY_CHAIN_PLAN.md](other/GATEWAY_CHAIN_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/GATEWAY_PLAN.md` | [other/GATEWAY_PLAN.md](other/GATEWAY_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/GATEWAY_PLAN_ROUND2.md` | [other/GATEWAY_PLAN_ROUND2.md](other/GATEWAY_PLAN_ROUND2.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/GATEWAY_PLAN_ROUND3.md` | [other/GATEWAY_PLAN_ROUND3.md](other/GATEWAY_PLAN_ROUND3.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/HANDOFF.md` | [other/HANDOFF.md](other/HANDOFF.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/HARDENING_PLAN.md` | [other/HARDENING_PLAN.md](other/HARDENING_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/IPBAN_LINK_PLAN.md` | [other/IPBAN_LINK_PLAN.md](other/IPBAN_LINK_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/IPBAN_STUDY_GUIDE.md` | [other/IPBAN_STUDY_GUIDE.md](other/IPBAN_STUDY_GUIDE.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/METRICS_PLAN.md` | [other/METRICS_PLAN.md](other/METRICS_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/NEXT_SESSION_PROJECT_INDEX.md` | [other/NEXT_SESSION_PROJECT_INDEX.md](other/NEXT_SESSION_PROJECT_INDEX.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/POOL_DESIGN.md` | [other/POOL_DESIGN.md](other/POOL_DESIGN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/PROJECT_OVERVIEW.md` | [other/PROJECT_OVERVIEW.md](other/PROJECT_OVERVIEW.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/README.md` | [other/README.md](other/README.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/README1.md` | [other/README1.md](other/README1.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/SYLAR_TO_BRONX.md` | [other/SYLAR_TO_BRONX.md](other/SYLAR_TO_BRONX.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/TEST_DESIGN.md` | [other/TEST_DESIGN.md](other/TEST_DESIGN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/TRACE.md` | [other/TRACE.md](other/TRACE.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/UPSTREAM_PLAN.md` | [other/UPSTREAM_PLAN.md](other/UPSTREAM_PLAN.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/a.pdf` | [other/a.pdf](other/a.pdf) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/aaaa.txt` | [other/aaaa.txt](other/aaaa.txt) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/bbb.md` | [other/bbb.md](other/bbb.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/fenxi.md` | [other/fenxi.md](other/fenxi.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/goal.md` | [other/goal.md](other/goal.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/hand.md` | [other/hand.md](other/hand.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/ipban-admin-bugfix.plan.md` | [other/ipban-admin-bugfix.plan.md](other/ipban-admin-bugfix.plan.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/ipban-report-waf.plan.md` | [other/ipban-report-waf.plan.md](other/ipban-report-waf.plan.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `other/让.md` | [other/让.md](other/让.md) | 原 other/ 本地历史资料；旧入口、计划、随记或重复说明，保持原忽略属性 |
| `test/TEST_MAP.md` | [test/TEST_MAP.md](test/TEST_MAP.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/TEST_REPORT.md` | [test/TEST_REPORT.md](test/TEST_REPORT.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/TEST_REPORT_2026-07-22_FUZZ.md` | [test/TEST_REPORT_2026-07-22_FUZZ.md](test/TEST_REPORT_2026-07-22_FUZZ.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/TEST_REPORT_2026-07-22_K6.md` | [test/TEST_REPORT_2026-07-22_K6.md](test/TEST_REPORT_2026-07-22_K6.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/TEST_REPORT_2026-07-22_LOADFAULT.md` | [test/TEST_REPORT_2026-07-22_LOADFAULT.md](test/TEST_REPORT_2026-07-22_LOADFAULT.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/TEST_REPORT_2026-07-22_SOAK.md` | [test/TEST_REPORT_2026-07-22_SOAK.md](test/TEST_REPORT_2026-07-22_SOAK.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/TEST_SCOPE.md` | [test/TEST_SCOPE.md](test/TEST_SCOPE.md) | 旧测试索引、范围或结果；掺有已过期的压测/浸泡/通过数 |
| `test/bronx/LIFECYCLE_VALIDATION.md` | [test/bronx/LIFECYCLE_VALIDATION.md](test/bronx/LIFECYCLE_VALIDATION.md) | 2026-09-15 生命周期修复与执行记录；测试代码继续保留 |
| `benchmark/api_gateway_comparison/capacity_2c2g/README.md` | [benchmark/api_gateway_comparison/capacity_2c2g/README.md](benchmark/api_gateway_comparison/capacity_2c2g/README.md) | 已停用的网关对比/容量压测说明；原工具路径见文档原路径 |
| `benchmark/api_gateway_comparison/repro/README.md` | [benchmark/api_gateway_comparison/repro/README.md](benchmark/api_gateway_comparison/repro/README.md) | 已停用的网关对比/容量压测说明；原工具路径见文档原路径 |
| `test/bronx/scheduler_perf/README.md` | [test/bronx/scheduler_perf/README.md](test/bronx/scheduler_perf/README.md) | 旧调度器性能实验说明；不作为当前调度器性能结论 |
| `test/bronx/scheduler_perf/results/cancel-before.json` | [test/bronx/scheduler_perf/results/cancel-before.json](test/bronx/scheduler_perf/results/cancel-before.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/checks.json` | [test/bronx/scheduler_perf/results/checks.json](test/bronx/scheduler_perf/results/checks.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/exploratory/environment.json` | [test/bronx/scheduler_perf/results/exploratory/environment.json](test/bronx/scheduler_perf/results/exploratory/environment.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/exploratory/raw.jsonl` | [test/bronx/scheduler_perf/results/exploratory/raw.jsonl](test/bronx/scheduler_perf/results/exploratory/raw.jsonl) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/exploratory/summary.json` | [test/bronx/scheduler_perf/results/exploratory/summary.json](test/bronx/scheduler_perf/results/exploratory/summary.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/exploratory/summary.md` | [test/bronx/scheduler_perf/results/exploratory/summary.md](test/bronx/scheduler_perf/results/exploratory/summary.md) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/extended/environment.json` | [test/bronx/scheduler_perf/results/extended/environment.json](test/bronx/scheduler_perf/results/extended/environment.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/extended/raw.jsonl` | [test/bronx/scheduler_perf/results/extended/raw.jsonl](test/bronx/scheduler_perf/results/extended/raw.jsonl) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/extended/summary.json` | [test/bronx/scheduler_perf/results/extended/summary.json](test/bronx/scheduler_perf/results/extended/summary.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/extended/summary.md` | [test/bronx/scheduler_perf/results/extended/summary.md](test/bronx/scheduler_perf/results/extended/summary.md) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-checks.json` | [test/bronx/scheduler_perf/results/fixed-checks.json](test/bronx/scheduler_perf/results/fixed-checks.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-extended/environment.json` | [test/bronx/scheduler_perf/results/fixed-extended/environment.json](test/bronx/scheduler_perf/results/fixed-extended/environment.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-extended/raw.jsonl` | [test/bronx/scheduler_perf/results/fixed-extended/raw.jsonl](test/bronx/scheduler_perf/results/fixed-extended/raw.jsonl) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-extended/summary.json` | [test/bronx/scheduler_perf/results/fixed-extended/summary.json](test/bronx/scheduler_perf/results/fixed-extended/summary.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-extended/summary.md` | [test/bronx/scheduler_perf/results/fixed-extended/summary.md](test/bronx/scheduler_perf/results/fixed-extended/summary.md) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-targeted-checks.json` | [test/bronx/scheduler_perf/results/fixed-targeted-checks.json](test/bronx/scheduler_perf/results/fixed-targeted-checks.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-targeted-extended/environment.json` | [test/bronx/scheduler_perf/results/fixed-targeted-extended/environment.json](test/bronx/scheduler_perf/results/fixed-targeted-extended/environment.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-targeted-extended/raw.jsonl` | [test/bronx/scheduler_perf/results/fixed-targeted-extended/raw.jsonl](test/bronx/scheduler_perf/results/fixed-targeted-extended/raw.jsonl) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-targeted-extended/summary.json` | [test/bronx/scheduler_perf/results/fixed-targeted-extended/summary.json](test/bronx/scheduler_perf/results/fixed-targeted-extended/summary.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/fixed-targeted-extended/summary.md` | [test/bronx/scheduler_perf/results/fixed-targeted-extended/summary.md](test/bronx/scheduler_perf/results/fixed-targeted-extended/summary.md) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/lifo-fairness-control.json` | [test/bronx/scheduler_perf/results/lifo-fairness-control.json](test/bronx/scheduler_perf/results/lifo-fairness-control.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/lifo-fairness-targeted-control.json` | [test/bronx/scheduler_perf/results/lifo-fairness-targeted-control.json](test/bronx/scheduler_perf/results/lifo-fairness-targeted-control.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/migration-stages-launch-error.json` | [test/bronx/scheduler_perf/results/migration-stages-launch-error.json](test/bronx/scheduler_perf/results/migration-stages-launch-error.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |
| `test/bronx/scheduler_perf/results/migration-stages.json` | [test/bronx/scheduler_perf/results/migration-stages.json](test/bronx/scheduler_perf/results/migration-stages.json) | 旧调度器实验的摘要、原始采样或机器可读结果 |

共归档 94 个原文件，其中 62 个原来由 Git 跟踪；文档及结果按原目录层级保存。
