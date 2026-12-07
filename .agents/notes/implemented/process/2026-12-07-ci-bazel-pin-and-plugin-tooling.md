# Agent Note: CI 显式钉 Bazel 版本，schema 工具改为 python3 调用，sanitizer 下关闭插件 `--no-undefined`

Status: implemented

## Problem

自 `db0694f` 引入 `tools/BUILD` 的原生 `py_binary` 与 `cpu_proc` 插件后，CI 的 `build-test`、`sanitizers`、`deps-policy` 全部在 Bazel 加载/分析阶段秒级失败（退出码 1/1/7），只有 `frontend` 与 eBPF 保持绿色。

三个根因相互独立：

- workflow 的 `env: BAZEL_VERSION: "7.6.1"` 只用于 Actions 缓存 key，bazelisk 不读该变量；bazelisk 只认 `USE_BAZEL_VERSION` 或工作目录的 `.bazelversion`。后者一旦在 CI checkout 中不生效，bazelisk 静默回退到 latest（9.x）。
- 原生 `py_binary` 在 Bazel 9 中被移除，`tools/BUILD` 加载即报 `name 'py_binary' is not defined`，`deps()` 查询退出 7，构建报 `no such target '//tools:json_to_c_header'`。
- `build/plugin.bzl` 对所有 Linux 插件目标加 `-Wl,--no-undefined`，而 ASan/TSan 运行时的 `__asan_report_*`/TSan 符号由宿主可执行文件提供，`linkshared` 的 `.so` 无法解析，sanitizer job 即使越过前两关也会链接失败。

钉住 Bazel 后，GCC 任务的版本断言仍出现误报。Bazelisk v1.22.0 执行 `bazel version --gnu_format` 时，会在 `bazel 7.6.1` 前额外输出自己的版本行。依赖策略任务在最小 Ubuntu 20.04 容器中查询插件的传递依赖，Bazel 因缺少 GCC 无法初始化 C++ 工具链并退出 7。TSan 在预留影子内存时失败，排查依赖测试日志。 [最初的 CI 失败](https://github.com/Franch-Toast/illuminator/actions/runs/47829653203) · [Bazelisk 断言失败](https://github.com/Franch-Toast/illuminator/actions/runs/47868876244/job/146802552211) · [TSan 运行器决策](2026-12-07-tsan-runner-address-layout.md)

## Decision

1. **显式钉版本**。`.github/workflows/{ci,ebpf,release}.yml` 顶层设置 `USE_BAZEL_VERSION: "7.6.1"`。`ci.yml` 用 `bazel --version` 取得 Bazel 版本行并与 `bazel ${USE_BAZEL_VERSION}` 比较，失败时打印期望值和实际值。`BAZEL_VERSION` 用于缓存 key。
2. **去掉原生 `py_binary`**：`tools/BUILD` 用 `exports_files(["json_to_c_header.py"])` 暴露脚本，`src/plugins/cpu_proc/BUILD` 的 genrule 改为 `python3 $(location //tools:json_to_c_header.py) ...`，`tools` 属性引用该文件。构建期工具不再依赖 Bazel 的 Python 规则，7/8/9 均可用。
3. **sanitizer 下关闭符号完整性检查**：根 `BUILD` 新增 `//:linux` 与 `//:il_san_linux` 两个 `config_setting`（后者是前者的严格特化）；`.bazelrc` 的 `build:asan`/`build:tsan` 追加 `--define=il_san=1`；`plugin_so` 的 select 在 `//:il_san_linux` 下传空 linkopts，非 sanitizer 构建仍保留 `-Wl,--no-undefined`。
4. **依赖策略任务安装编译工具链**。两项依赖校验在安装 `build-essential` 后执行。Bazel 的 `deps()` 会加载工具链目标以计算传递依赖。
5. **保留 sanitizer 失败日志**。测试步骤使用 Bash 的 `pipefail` 记录 Bazel 输出并传播退出码，失败时按 sanitizer 分别上传控制台输出和测试日志。

同时修复 lint：buildifier 重排 `src/data/BUILD`、`src/plugins/cpu_proc/BUILD`；`web/BUILD` 把字面量文件移出 `glob`（`*.html` + 显式文件列表）；`plugin_so` 补 `Args:` 文档。buildifier 检查范围加入 `build/plugin.bzl` 与 `tools/BUILD`。 [CI workflow](../../../../.github/workflows/ci.yml) · [plugin 宏](../../../../build/plugin.bzl) · [根 BUILD](../../../../BUILD)

## Alternatives considered

- **只加 `rules_python` 并 `load` 其 `py_binary`**：规则本身可用，但引入新的 BCR 模块、lockfile 变更和 CI 网络拉取，收益只是保留一个构建期脚本的 Bazel 包装；改为 `python3` 调用依赖与 CI 基线（Ubuntu 20.04 + python3）一致。
- **只靠 `.bazelversion` 钉版本**：这正是本次失效点。bazelisk 找不到文件时静默回退 latest，没有断言时失败信息指向 `py_binary` 而非版本漂移。
- **只钉版本、不迁移 `py_binary`**：版本断言能救当下，但 Bazel 9 起该规则不存在，升级即复发。
- **全局删除 `--no-undefined`**：sanitizer 能过，但非 sanitizer 构建失去插件 `.so` 的链接期未定义符号检查，与 ABI 边界校验的目标冲突。
- **用 `grep -Fxq` 从 GNU 版本输出中匹配 Bazel 版本行**可以忽略 Bazelisk 横幅。使用 `bazel --version` 可直接得到单行版本，保留期望值与实际值对照，也省去筛选横幅的步骤。

## Consequences

- 插件 `.so` 在 ASan/TSan 下可正常链接，常规构建仍强制符号完整；代价是 sanitizer 构建不再检查插件对外部符号的意外引用。
- schema 生成依赖宿主 `python3`（CI 已安装），与 `check_ci_targets.sh`、`check_format.sh` 等脚本同一前提。
- Bazel 版本漂移从“静默回退”变为“安装阶段断言失败”，排障指向明确。
- buildifier 需覆盖新增/调整的 Starlark 文件；已在 lint 步骤显式列出 `build/plugin.bzl`、`tools/BUILD`，避免漏检。
- 依赖策略任务增加一次工具链安装，换来与 GCC 构建任务一致的 Bazel 工具链探测条件。Sanitizer 日志仅在对应测试步骤失败时上传，保留七天。

## Verification

本地（Bazel 7.6.1）：

- buildifier 7.3.1（CI 同版本）对 `MODULE.bazel BUILD build/plugin.bzl tools/BUILD web/BUILD src/**/BUILD src/**/*.bzl` `--mode=check --lint=warn` 退出 0。
- `bazel test //src/... --config=ci --test_output=errors`：24/24 通过。
- `bazel test //src/... --config=asan --config=clang`、`--config=tsan --config=clang`：各 24/24 通过。
- `bazel aquery //src/plugins/cpu_proc:cpu_proc.so`：asan/tsan 链接参数含 `-fsanitize=...` 且不含 `--no-undefined`；`--config=ci` 仍含 `-Wl,--no-undefined`。
- `scripts/check_plugin_deps.sh`、`scripts/check_architecture_deps.sh`、`scripts/check_ci_targets.sh` 均通过。 [工程文档](../../../../docs/architecture/06-engineering.md)
- 在与 CI 相同的最小 Ubuntu 20.04 容器里，插件依赖校验先复现缺失 GCC 的退出码 7。补装 `build-essential` 后，插件和架构依赖校验均通过。
- 使用 CI 下载的 Bazelisk v1.22.0 执行版本断言，确认 `bazel --version` 只输出 `bazel 7.6.1`，断言通过。期望版本设为 7.6.2 时，断言打印实际版本并退出 1。模拟 Bazel 测试退出 3 时，测试步骤记录输出并以 3 退出。
