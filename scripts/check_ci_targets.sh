#!/usr/bin/env bash
# Fail when a workflow references a missing Bazel target or local shell script.
# Requires Python 3 + PyYAML and Bazel; missing tools never count as success.
set -euo pipefail
cd "$(dirname "$0")/.."

python3 - "$@" <<'PY'
import pathlib
import re
import shutil
import subprocess
import sys

try:
    import yaml
except ImportError:
    sys.exit("check_ci_targets: install python3-yaml (PyYAML)")

if not shutil.which("bazel"):
    sys.exit("check_ci_targets: bazel must be on PATH")

root = pathlib.Path.cwd()
workflows = [pathlib.Path(p) for p in sys.argv[1:]] or sorted(root.glob(".github/workflows/*.yml"))
targets = set()
scripts = set()
errors = []
for workflow in workflows:
    try:
        data = yaml.safe_load(workflow.read_text())
        for job in data["jobs"].values():
            for step in job.get("steps", []):
                # Comments, action URLs and display names are not executable references.
                commands = "\n".join(line.split(" #", 1)[0] for line in step.get("run", "").splitlines()
                                     if not line.lstrip().startswith("#"))
                targets.update(re.findall(r"(?<![\w:/])//[\w/.*:+-]+", commands))
                working_dir = step.get("working-directory", job.get("defaults", {}).get("run", {}).get(
                    "working-directory", data.get("defaults", {}).get("run", {}).get("working-directory", ".")))
                for script in re.findall(r"(?<![\w/])(?:\./)?(?:[\w.-]+/)+[\w.-]+\.sh\b", commands):
                    scripts.add((working_dir, script))
    except (OSError, KeyError, TypeError, yaml.YAMLError) as error:
        errors.append(f"{workflow}: {error}")

for working_dir, script in sorted(scripts):
    path = root / working_dir / script
    if not path.is_file():
        errors.append(f"missing script: {working_dir}/{script}")
    else:
        print(f"script OK: {path.relative_to(root)}", flush=True)

for target in sorted(targets):
    result = subprocess.run(["bazel", "query", target, "--output=label"], text=True, capture_output=True)
    if result.returncode or not result.stdout.strip():
        errors.append(f"missing or unqueryable Bazel target: {target}\n{result.stderr.strip()}")
    else:
        print(f"target OK: {target}", flush=True)

if errors:
    sys.exit("check_ci_targets: FAILED\n" + "\n".join(errors))
print(f"check_ci_targets: {len(workflows)} workflows, {len(targets)} targets, {len(scripts)} scripts OK")
PY
