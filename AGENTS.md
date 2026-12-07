# Illuminator 开发约定

- 从 [README](README.md) 找构建与测试入口，从[架构文档](docs/architecture/README.md) 找 ABI、运行时、控制面、WS 数据面和前端的现行契约。
- 涉及跨模块职责、用户可见行为、ABI、REST/WS 协议、配置格式、测试策略或工程流程的决策时，先读项目内的 [write-notes-like-deepseek](.agents/skills/write-notes-like-deepseek/SKILL.md)。首次检出可按 [README](README.md#开发决策笔记) 初始化 Skill 的 Git 子模块。格式、错字和行为等价的局部修改走常规开发流程。
- 动手前按模块名、机制名或 `ADR-xxx` 检索 `.agents/notes/` 的活跃记录，并对照源码和专题文档。可用 `rg --hidden -g '!**/archived/**' '关键词' .agents/notes/`。
- 新取舍在 `proposed/<class>` 起草，落实并达到约定的验收条件后移到 `implemented/<class>`。与代码和相关专题文档放进同一 PR。已有决定的路径、符号等事实就地同步。改变核心决定时另起一篇，按取代范围维护旧记录和引用。
- 笔记写清真实备选、代价和验证入口。保留已有的 `ADR-xxx` 编号以便检索。没有长期参考价值的讨论留在 PR，架构专题继续维护接口、格式和操作细节。
- 改动笔记后运行 `scripts/verify_notes.sh`。协议或数据契约变更同时运行受影响的 Bazel 测试和 `pnpm -C web test`，按需更新共享协议样本。
