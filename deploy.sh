#!/usr/bin/env bash
# Releases the launcher: on GitHub, where new players download it, and on
# igwlegacy.com, where launchers update themselves from.
#
#   ./deploy.sh 0.6.0        raise the version to 0.6.0 and release it
#   ./deploy.sh              release the version in CMakeLists.txt, or go on with
#                            a release that stopped halfway
#   ./deploy.sh --dry-run    only check and build, without publishing anything
#   ./deploy.sh --with-game  also publish the game and the website if they differ
#                            from those online
#
# CI builds and tests the release and publishes it on GitHub. Then igwlegacy's
# ./dev.py deploy builds the same launcher here, compares it with the release,
# signs it and uploads it. That always uploads the game and the website of
# igwlegacy's working tree as well, so this stops if they would change, unless
# --with-game is given.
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

# Has CI build, test and publish the release of the pushed commit, and waits.
release_on_github() {
    local commit known run
    commit=$(git rev-parse HEAD)
    runs() {
        gh run list --workflow "$workflow" --event workflow_dispatch --commit "$commit" \
            --json databaseId --jq '.[].databaseId' | sort
    }
    known=$(runs)
    gh workflow run "$workflow" --ref main -f publish-release=true
    # The new run takes a moment to be listed.
    run=
    for _ in $(seq 30); do
        sleep 2
        run=$(comm -13 <(echo "$known") <(runs) | tail -n 1)
        [ -z "$run" ] || break
    done
    [ -n "$run" ] || fail "CI didn't start a run for $commit"
    gh run watch "$run" --exit-status --interval 30 ||
        fail "CI failed, so nothing was released. See: gh run view $run --log-failed"
}

new_version=
dry_run=false
with_game=false
for argument in "$@"; do
    case $argument in
        --dry-run) dry_run=true ;;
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

if $dry_run; then
    step "Dry run: nothing was changed or published"
    exit 0
fi

step "Releasing v$version on GitHub"
git push origin main
if gh release view "v$version" >/dev/null 2>&1; then
    echo "v$version is released already"
else
    release_on_github
fi
# deploy compares them too, but not if this version is online already.
gh release download "v$version" --pattern SHA256SUMS --dir "$scratch"
cmp "$scratch/SHA256SUMS" dist/SHA256SUMS ||
    fail "v$version on GitHub differs from the build of this commit"

step "Deploying to $site"
# Again, as the release takes a while in which igwlegacy may have changed.
check_game
(cd "$igwlegacy" && ./dev.py deploy --launcher "$launcher")

step "Checking what is online"
# The new files can take a moment to arrive everywhere.
for _ in $(seq 12); do
    read_online
    if [ "$online_version" = "$version" ] && [ "$online_sums" = "$(built_sums)" ]; then
        echo "launcher $version is released, and launchers update to it"
        exit 0
    fi
    sleep 5
done
fail "$site has ${online_version:-no launcher} and not the launcher $version that was just deployed"
