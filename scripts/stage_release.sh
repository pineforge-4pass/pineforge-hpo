#!/usr/bin/env bash
# Run from a full checkout with release tags, before creating the version tag.
set -euo pipefail

commit=$(git rev-parse --verify "${1:?usage: bash scripts/stage_release.sh COMMIT}^{commit}")
stage="hpo-stage-$commit"
git worktree add --detach "out/$stage" "$commit"
cd "out/$stage"

version=$(<VERSION)
if git show-ref --verify --quiet "refs/tags/v$version"; then
    echo "Cannot stage v$version: the release tag already exists" >&2
    exit 1
fi
python scripts/gen_catalog_diff.py --release-version "$version"
python scripts/gen_catalog_diff.py --check --release-version "$version"
python -m pip install build
python -m build

cd dist
packages=("pineforge_hpo-$version-py3-none-any.whl" "pineforge_hpo-$version.tar.gz")
sha256sum "${packages[@]}" > SHA256SUMS
gh release create "$stage" --draft --prerelease --target "$commit" \
    --title "Stage v$version at $commit" --notes "Staged distributions for v$version." \
    "${packages[@]}" SHA256SUMS
