#!/usr/bin/env bash
set -euo pipefail

source_dir=$(dirname "$1")
output=$(realpath -m "$2")
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

cp -RL "$source_dir/src" "$stage/"
cp -L "$source_dir"/{index.html,package.json,pnpm-lock.yaml,tsconfig.json,vite.config.ts,vitest.config.ts} "$stage/"
cd "$stage"
VITE_MOCK=0 npm_config_registry=https://registry.npmjs.org pnpm install --frozen-lockfile
VITE_MOCK=0 pnpm build
tar -C dist -cf "$output" .
