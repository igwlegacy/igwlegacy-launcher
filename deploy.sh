#!/usr/bin/env bash
# Releases the launcher: on igwlegacy.com, where launchers update themselves
# from, and then on GitHub, where new players download it.
#
#   ./deploy.sh 0.6.0        raise the version to 0.6.0 and release it
#   ./deploy.sh              release the version in CMakeLists.txt, or go on with
#                            a release that stopped halfway
#   ./deploy.sh --dry-run    only check, build and test, without publishing
#   ./deploy.sh --no-github  only igwlegacy.com
#   ./deploy.sh --with-game  also publish the game and the website if they differ
#                            from those online
#
# The launcher is built and tested here, and igwlegacy's ./dev.py deploy signs
# and uploads it. That always uploads the game and the website of igwlegacy's
# working tree as well, so this stops if they would change, unless --with-game
# is given. CI then builds the same launcher for the release on GitHub. This
# doesn't wait for it, so CI's tests on Windows only finish once players have
# the launcher.
#
# IGWLEGACY_DIR is igwlegacy's checkout, by default the one next to this one.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")"

igwlegacy=${IGWLEGACY_DIR:-../igwlegacy}
site=https://igwlegacy.com
workflow=ci.yml

fail() {
    echo "deploy.sh: $*" >&2
    exit 1
}

step() {
    printf '\n== %s ==\n' "$*"
}

# Whether version $1 is higher than $2.
higher() {
    [ "$1" != "$2" ] && [ "$(printf '%s\n' "$1" "$2" | sort -V | tail -n 1)" = "$1" ]
}

# Reads the launcher.json online into online_version and online_sums, the
# sorted checksums of its binaries. Both are empty if there is none.
read_online() {
    local status
    status=$(curl -sS -o "$scratch/launcher.json" -w '%{http_code}' "$site/latest/launcher.json")
    online_version=
    online_sums=
    case $status in
        200) ;;
        404) return ;;
        *) fail "$site/latest/launcher.json: HTTP status $status" ;;
    esac
    online_version=$(python3 -c 'import json, sys
print(json.load(open(sys.argv[1]))["version"])' "$scratch/launcher.json")
    online_sums=$(python3 -c 'import json, sys
print(*sorted(f["sha256"] for f in json.load(open(sys.argv[1]))["files"].values()), sep="\n")' \
        "$scratch/launcher.json")
}

# The sorted checksums of the binaries in dist/.
built_sums() {
    cut -d ' ' -f 1 dist/SHA256SUMS | LC_ALL=C sort
}

# Assembles what igwlegacy would upload, and stops if anything but the launcher
# differs from what is online.
check_game() {
    local publish=$igwlegacy/build/publish file url changed=()
    (cd "$igwlegacy" && ./dev.py deploy --launcher "$launcher" --keep-launcher --no-upload)
    # The chunks are named after their content and listed in manifest.json.
    while IFS= read -r file; do
        url=$file
        # Served at the directory itself.
        [ "${file##*/}" != index.html ] || url=${file%index.html}
        if ! curl -sSf -o "$scratch/live" "$site/$url" || ! cmp -s "$scratch/live" "$publish/$file"; then
            changed+=("$file")
        fi
    done < <(cd "$publish" && find . -type f ! -path './latest/chunks/*' ! -name .assetsignore \
                 ! -path './latest/launcher.json*' -printf '%P\n' | sort)
    [ ${#changed[@]} -gt 0 ] || return 0

    printf 'differs from what is online: %s\n' "${changed[@]}"
    if ! $with_game; then
        fail "this would also publish the game or the website of $igwlegacy as they are now." \
             "Pass --with-game if that is what you want, after igwlegacy's ./dev.py test --full."
    fi
}

# Has CI build, test and publish the release of the pushed commit, without
# waiting for it.
release_on_github() {
    local commit running
    if gh release view "v$version" >/dev/null 2>&1; then
        gh release download "v$version" --pattern SHA256SUMS --dir "$scratch"
        cmp "$scratch/SHA256SUMS" dist/SHA256SUMS ||
            fail "v$version on GitHub differs from the build of this commit"
        echo "v$version is released already, with the same binaries"
        return
    fi
    commit=$(git rev-parse HEAD)
    running=$(gh run list --workflow "$workflow" --event workflow_dispatch --commit "$commit" \
        --json status,url --jq '[.[] | select(.status != "completed")][0].url // empty')
    if [ -n "$running" ]; then
        echo "CI is still working on it: $running"
        return
    fi
    gh workflow run "$workflow" --ref main -f publish-release=true
    echo "CI publishes v$version in a while, if its tests pass"
}

new_version=
dry_run=false
github=true
with_game=false
for argument in "$@"; do
    case $argument in
        --dry-run) dry_run=true ;;
        --no-github) github=false ;;
        --with-game) with_game=true ;;
        -h | --help)
            sed -n '2,/^set /{/^set /d;s/^# \{0,1\}//;p}' "${BASH_SOURCE[0]}"
            exit 0
            ;;
        *)
            [ -z "$new_version" ] || fail "more than one version given"
            [[ $argument =~ ^(0|[1-9][0-9]*)(\.(0|[1-9][0-9]*)){2}$ ]] ||
                fail "$argument is neither an option nor a version like 0.6.0"
            new_version=$argument
            ;;
    esac
done

launcher=$PWD
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

step "Checking"
for tool in cmp curl gh git pixi python3; do
    command -v "$tool" >/dev/null || fail "$tool is missing"
done
[ -x "$igwlegacy/dev.py" ] || fail "$igwlegacy is no igwlegacy checkout, set IGWLEGACY_DIR"
[ "$(git branch --show-current)" = main ] || fail "releases are made from main"
[ -z "$(git status --porcelain)" ] || fail "there are uncommitted changes"
git fetch --quiet origin main
git merge-base --is-ancestor origin/main HEAD || fail "main is behind origin/main, pull first"

current=$(sed -nE 's/^project\([^)]*VERSION ([0-9.]+).*/\1/p' CMakeLists.txt)
version=${new_version:-$current}
[ "$version" = "$current" ] || higher "$version" "$current" ||
    fail "$version is lower than $current in CMakeLists.txt"
read_online
echo "releasing $version, online is ${online_version:-no launcher}"
if [ -n "$online_version" ] && higher "$online_version" "$version"; then
    fail "launcher $online_version is online already, so no launcher would update to $version"
fi
check_game

if [ "$version" != "$current" ] && ! $dry_run; then
    step "Raising the version to $version"
    sed -i -E "s/^(project\([^)]*VERSION )[0-9.]+/\1$version/" CMakeLists.txt
    git commit --quiet --message "Bump version to $version" CMakeLists.txt
fi

step "Building"
./dev.py dist
# A version is always the same bytes for everyone.
if [ "$online_version" = "$version" ] && [ "$online_sums" != "$(built_sums)" ]; then
    fail "a different launcher $version is online already, release this one as a higher version"
fi

step "Testing"
python3 -I tools/e2e-test.py dist/igwlegacy-launcher

if $dry_run; then
    step "Dry run: nothing was changed or published"
    exit 0
fi

# Whoever gets the binaries can also get their sources.
step "Pushing main"
git push origin main

step "Deploying to $site"
# Again, as igwlegacy may have changed since.
check_game
(cd "$igwlegacy" && ./dev.py deploy --launcher "$launcher" --local-launcher)

step "Checking what is online"
# The new files can take a moment to arrive everywhere.
for attempt in $(seq 12); do
    read_online
    if [ "$online_version" = "$version" ] && [ "$online_sums" = "$(built_sums)" ]; then
        break
    fi
    [ "$attempt" -lt 12 ] ||
        fail "$site has ${online_version:-no launcher} and not the launcher $version that was just deployed"
    sleep 5
done
echo "launcher $version is online, and launchers update to it"

if $github; then
    step "Releasing v$version on GitHub"
    release_on_github
fi
