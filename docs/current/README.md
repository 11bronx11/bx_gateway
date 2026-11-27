# 当前开发资料

2026-11-27 对照源码、CMake 和 Demo 脚本整理。这里保留实现地图与操作方法；当前构建和运行结果需要在后续开发中重新建立。

| 文档 | 内容 |
| --- | --- |
| [HANDOFF.md](HANDOFF.md) | 项目边界、源码地图、请求链路、IP-ban 链路和接手注意点 |
| [DEVELOPMENT.md](DEVELOPMENT.md) | 依赖、构建、运行根、配置与重载边界 |
| [TESTING.md](TESTING.md) | 按改动选择直接执行的回归测试、隔离要求和 fuzz 入口 |
| [GW_LOGGING_GUIDE.md](GW_LOGGING_GUIDE.md) | 日志字段、trace 开关、admin 和故障定位 |
| [DEMO.md](DEMO.md) | 隔离 Demo 的组件、启动、按项演示、观测与停止 |

命令默认从仓库根目录执行，除非对应文档另有说明。测试 target 以各目录 `CMakeLists.txt` 为准。

旧方案与报告见[历史归档](../archive/README.md)。原文件路径、分类原因和搬迁前 SHA-256 见[搬迁清单](../archive/MANIFEST.json)。本地 `AGENTS.md`、`CLAUDE.md` 是工具指令文件，保留原位。
