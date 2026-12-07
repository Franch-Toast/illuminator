#!/usr/bin/env bash
set -euo pipefail

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."

# Note:.agents/notes/implemented/process/2026-12-07-project-decision-notes.md
export AGENT_NOTE_ROOT=.agents/notes
if [[ ! -d "$AGENT_NOTE_ROOT" ]]; then
    echo "Agent Note directory missing: $AGENT_NOTE_ROOT" >&2
    exit 1
fi

archive_base=${AGENT_NOTE_ARCHIVE_BASE_REF:-HEAD}
if [[ "$archive_base" =~ ^0{40}$ ]]; then
    # GitHub sends this value for a newly created branch with no previous tip.
    archive_base=HEAD
fi
if ! git cat-file -e "${archive_base}^{commit}" 2>/dev/null; then
    echo "Agent Note archive baseline is unavailable: $archive_base" >&2
    exit 1
fi
export AGENT_NOTE_ARCHIVE_BASE_REF="$archive_base"

skill_dir=.agents/skills/write-notes-like-deepseek
if [[ ! -f "$skill_dir/SKILL.md" ]]; then
    echo "Agent Note skill is unavailable. Run: git submodule update --init -- .agents/vendor/write-notes-like-deepseek" >&2
    exit 1
fi

node_major=$(node -p 'process.versions.node.split(".")[0]')
if (( node_major >= 24 )); then
    runner=(node)
else
    runner=(npx --yes --package=tsx@4.21.0 tsx)
fi

"${runner[@]}" "$skill_dir/scripts/verify-agent-note-tree.ts"
"${runner[@]}" "$skill_dir/scripts/verify-agent-note-format.ts"
"${runner[@]}" "$skill_dir/scripts/verify-archived-agent-notes.ts"
