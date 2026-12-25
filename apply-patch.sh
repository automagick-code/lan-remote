#!/usr/bin/env bash
# Usage: apply-patch.sh <source dir> <patch file>
# Applies through the index so Windows line-ending conversion can't break the patch.
set -euo pipefail
patch=$(realpath "$2")
cd "$1"
git apply --cached --whitespace=nowarn "$patch"
git checkout-index -f -a
git diff --quiet
git diff --cached --stat
