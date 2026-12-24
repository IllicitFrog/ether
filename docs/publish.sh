#!/usr/bin/env bash
# Publish the built site to a specific repo + branch.
#
#   ./publish.sh [repo-url] [branch]
#
# Defaults publish dist/ to the `gh-pages` branch of the ether repo, which
# GitHub Pages serves (enable Pages → deploy from branch → gh-pages).
#
# Env:
#   DRY_RUN=1   sync into a temp worktree and show what would change,
#               without committing or pushing.
set -euo pipefail

REPO="${1:-git@github.com:IllicitFrog/ether.git}"
BRANCH="${2:-gh-pages}"

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Build from a clean tree: the builder writes generated Markdown into dist/,
# which would be picked up as source pages on the next build otherwise.
rm -rf "$here/dist"
docmd build > /dev/null

if ! git config user.email > /dev/null 2>&1 &&
   [ -z "${GIT_AUTHOR_EMAIL:-}" ]; then
  echo "error: no git identity (set user.email or export GIT_AUTHOR_EMAIL)" >&2
  exit 1
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

if git ls-remote --heads --exit-code "$REPO" "$BRANCH" > /dev/null 2>&1; then
  git clone --quiet --depth 1 --branch "$BRANCH" "$REPO" "$work/site"
else
  echo "publish: branch '$BRANCH' does not exist in $REPO — creating it"
  git init --quiet -b "$BRANCH" "$work/site"
fi

# Mirror dist/ exactly, keeping git metadata and the branch .gitignore.
rsync -a --delete --exclude=.git --exclude=.gitignore "$here/dist/" "$work/site/"

cd "$work/site"
git add -A
if git diff --cached --quiet; then
  echo "publish: no changes on $BRANCH, nothing to do"
  exit 0
fi

echo "publish: changes to push ($REPO $BRANCH):"
git diff --cached --stat | tail -3

if [ "${DRY_RUN:-0}" = "1" ]; then
  echo "publish: DRY_RUN=1, stopping before commit"
  exit 0
fi

git commit --quiet -m "docs: rebuild site ($(date -u +%Y-%m-%d))"
git push --quiet origin "$BRANCH"
echo "publish: pushed to $REPO $BRANCH"
