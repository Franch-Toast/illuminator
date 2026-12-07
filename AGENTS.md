# Illuminator 开发约定

## 重要改动必须留笔记

1. 改动行为、架构、跨模块契约、工程流程、测试策略、协议或配置格式前，按 [.agents/skills/write-notes-like-deepseek/SKILL.md](.agents/skills/write-notes-like-deepseek/SKILL.md) 写或更新笔记。错字、格式化等机械性小改走常规流程。
2. 写之前先查 `.agents/notes/` 中的同主题笔记。已有决定的事实就地更新；新决定先写入 `proposed/`，实现并验收后转入 `implemented/`，与代码进同一 PR。旧决定被取代时，按 Skill 处理引用和归档。
3. 只记录真实考虑过的备选方案。先写它最有说服力的理由，再说明为什么放弃。
4. 新增或修改笔记后，提交前运行 `scripts/verify_notes.sh`。
