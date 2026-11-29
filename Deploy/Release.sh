#!/bin/bash
# リリースを開始する。
#   1. CMakeLists.txt のバージョンを更新してコミット(既に同じバージョンなら省略)
#   2. develop と vX.Y.Z タグを push
# タグの push を契機に GitHub Actions(.github/workflows/release.yml)が
# 両サービスのイメージをビルド・テストして GHCR に push し、GitHub Release を作成する。

set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 <version>"
    echo "Example: $0 0.1.6"
    exit 1
fi

VERSION="$1"
GIT_TAG="v${VERSION}"
RELEASE_BRANCH="develop"

if ! [[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "Error: Version must be in the form X.Y.Z (got '${VERSION}')." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$PROJECT_DIR"

# リリースはdevelopブランチから行う
CURRENT_BRANCH="$(git rev-parse --abbrev-ref HEAD)"
if [ "$CURRENT_BRANCH" != "$RELEASE_BRANCH" ]; then
    echo "Error: Releases must be made from '${RELEASE_BRANCH}' (current: '${CURRENT_BRANCH}')." >&2
    exit 1
fi

# 作業ツリーがクリーンであることを確認する(コミットし忘れの変更を含めないため)
if [ -n "$(git status --porcelain)" ]; then
    echo "Error: Working tree is not clean. Commit or stash your changes before releasing." >&2
    git status --short >&2
    exit 1
fi

# リモートと同期していることを確認する(push済みの内容からリリースするため)
git fetch --quiet origin "$RELEASE_BRANCH" --tags
if [ "$(git rev-parse HEAD)" != "$(git rev-parse "origin/${RELEASE_BRANCH}")" ]; then
    echo "Error: Local '${RELEASE_BRANCH}' is not in sync with 'origin/${RELEASE_BRANCH}'. Pull or push first." >&2
    exit 1
fi

# 同じタグが既にあればリリースしない
if git rev-parse --verify --quiet "refs/tags/${GIT_TAG}" > /dev/null; then
    echo "Error: Tag '${GIT_TAG}' already exists." >&2
    exit 1
fi

CMAKE_VERSION=$(grep -oP 'project\(TalkLink VERSION \K[0-9]+\.[0-9]+\.[0-9]+' CMakeLists.txt || true)
if [ -z "$CMAKE_VERSION" ]; then
    echo "Error: Failed to read version from CMakeLists.txt." >&2
    exit 1
fi

# バージョンを下げるリリースを防ぐ(同じバージョンは、手動で更新済みの場合として許可する)
if [ "$VERSION" != "$CMAKE_VERSION" ] &&
   [ "$(printf '%s\n%s\n' "$CMAKE_VERSION" "$VERSION" | sort -V | tail -n 1)" != "$VERSION" ]; then
    echo "Error: ${VERSION} is lower than the current version ${CMAKE_VERSION}." >&2
    exit 1
fi

echo "=== Release ${GIT_TAG} ==="
echo "  branch : ${RELEASE_BRANCH} ($(git rev-parse --short HEAD))"
if [ "$VERSION" != "$CMAKE_VERSION" ]; then
    echo "  version: ${CMAKE_VERSION} -> ${VERSION} (CMakeLists.txt を更新してコミットします)"
else
    echo "  version: ${VERSION} (CMakeLists.txt は更新済み)"
fi
echo "  push   : origin ${RELEASE_BRANCH}, ${GIT_TAG}"
read -r -p "続行しますか? [y/N] " answer
if [ "$answer" != "y" ] && [ "$answer" != "Y" ]; then
    echo "Canceled."
    exit 1
fi

if [ "$VERSION" != "$CMAKE_VERSION" ]; then
    sed -i -E "s/(project\(TalkLink VERSION )[0-9]+\.[0-9]+\.[0-9]+/\1${VERSION}/" CMakeLists.txt
    git add CMakeLists.txt
    git commit -m "Update:バージョンを${VERSION}に更新"
fi

git tag -a "$GIT_TAG" -m "Release ${GIT_TAG}"
git push origin "$RELEASE_BRANCH"
git push origin "$GIT_TAG"

REPO_PATH=$(git remote get-url origin | sed -E 's#(git@github.com:|https://github.com/)##; s#\.git$##')
echo "=== ${GIT_TAG} pushed ==="
echo "GitHub Actions がイメージをビルドして GHCR に push します:"
echo "  https://github.com/${REPO_PATH}/actions/workflows/release.yml"
echo "完了後、本番サーバーで TALKLINK_VERSION=${VERSION} に変更して反映してください。"
