# Agent Note: 在仓库内共同维护架构与工程决策笔记

Status: implemented

## Problem

原 ADR 集中在同一页，已交付状态、待验证设计和被否方案容易随代码演进混在一起。团队交替用 Codex 和 Claude Code，需要能在相同提交中找到同一份决定、校验和维护规则。

## Decision

项目用 `.agents/vendor/write-notes-like-deepseek/` 下的 Git 子模块固定 Skill 版本。子模块指向 `Franch-Toast/write-notes-like-deepseek`，初始提交 `72573a5b179de7798bbb7c4aeacdc0df6bf62439` 与 `czm15053/write-notes-like-deepseek` 同源。Codex 从 `.agents/skills/write-notes-like-deepseek` 的相对链接加载子模块中的 Skill，Claude Code 通过 `.claude/skills` 复用 `.agents/skills`。`AGENTS.md` 维护共享规则，`CLAUDE.md` 导入它。决定按生命周期与类别存入 `.agents/notes/`，迁移条目保留原 ADR 编号和原首次记录日期。

## Alternatives considered

- **使用全局 skill** 可集中升级，但不同机器和 CI 无法从仓库检出同一版本，且项目需要仓库级安装。
- **复制 Skill 到宿主仓库** 使普通 clone 就能加载，跟进上游时要手工更新文件并核对快照来源。
- **先移植成 Python** 可减少 Node 依赖，但项目已有 Node 工具链，并已验证原 TypeScript 校验可运行。先保留同一套实现和归档格式。

## Consequences

两套客户端复用同一份上游检出，Skill 升级随子模块提交指针接受评审。本地首次检出和 CI 需要初始化子模块。新的跨会话工作从活跃笔记与专题文档恢复。GitHub Actions 与本地入口共享目录、格式和封印校验。PR 模板提示链接决策笔记和记录验证证据，由评审核对取舍和结论。

## Verification

`scripts/verify_notes.sh` 从检出的项目运行。CI 在 checkout 时拉取子模块并使用 Node 24，PR 取 base SHA、push 取前一提交，先确认基线可读。 [宿主规则](../../../../AGENTS.md) · [笔记校验工作流](../../../../.github/workflows/verify-notes.yml) · [原 ADR 入口](../../../../docs/architecture/07-decisions.md)
