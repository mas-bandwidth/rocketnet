#!/bin/sh
#
# tools/framework_vendor_main.sh -- clone the framework read-only and vendor
# rocketnet main into it with the framework's own re-vendor script.
#
#   tools/framework_vendor_main.sh <framework ref> <directory>
#   tools/framework_vendor_main.sh --bundle <framework ref> <file>
#
#   tools/framework_vendor_main.sh main "$RUNNER_TEMP/framework"
#       clone robotgamedevelopers/framework at main into <directory>, fetch
#       rocketnet main, and run the framework's scripts/revendor_rocketnet.sh
#       at that commit, which archives sdk/, sodium/, the XDP program and the
#       cmake recipes into game/ThirdParty/rocketnet/, rewrites its VENDOR.md
#       and checks the copy with scripts/check_vendored_rocketnet.sh
#
#   tools/framework_vendor_main.sh --bundle main "$RUNNER_TEMP/framework.bundle"
#       clone the framework and write <ref> (with HEAD) to a git bundle, and
#       nothing else: the nightly's source job, on a runner that holds the
#       deploy key, hands the bundle to legs that do not (FRAMEWORK_URL=<file>)
#
# Building the framework and running its smoke test are the caller's next
# steps, with the framework's own commands for each OS
# (.github/workflows/nightly-framework.yml). This script stops at a vendored,
# checked tree, because that is the part that is the same on every OS.
#
# The framework is never pushed to: the clone's push URL is "no-push", and
# the vendored tree is only ever built where it lies.
#
# The last line printed is the verdict, one line:
#
#   framework vendor: pass|fail framework=<sha> previous=<sha> pin=<sha> \
#     changed=<files> reason=<word>
#
# previous is the rocketnet commit the framework had vendored; changed is how
# many files under game/ThirdParty/rocketnet/ the re-vendor touched (0 when
# the framework already pins rocketnet main). A --bundle run's verdict has
# reason=bundled and changed=-.
#
# THE FRAMEWORK'S KEY. The framework is private and in another organisation;
# no token reads it. A runner (or bench) that clones it holds a READ-ONLY
# deploy key for robotgamedevelopers/framework, one repository per key,
# installed for the runner's login by the fleet's deploy-keys play
# (nova-fleet github-runners --tags deploy-keys; nova-tools
# cmd/nova-fleet/README.md, "Deploy keys"). The play rewrites exactly the
# https clone URL to its ssh alias in the login's ~/.gitconfig, so the clone
# below is a plain https clone that git sends through the key. A runner
# without that rewrite is refused before any network, naming the play; a
# credential is never asked for and never read from the environment.
# FRAMEWORK_URL overrides the clone URL: a local path or bundle (the source
# job's bundle, a planted fake) is cloned as it is.
#
# ROCKETNET_READ_TOKEN (CI: the job's own github.token) lets the re-vendor
# script fetch rocketnet main from https://github.com/mas-bandwidth/rocketnet.git.
# It reaches git as an http.extraHeader through git's GIT_CONFIG_* environment,
# scoped to that organisation's URL prefix, so it is never on a command line,
# in a clone's config or in a log. This script never runs under `set -x`.
# Without it the re-vendor fetch uses whatever git credentials the machine
# has, which is what a bench wants.
#
# Environment:
#   FRAMEWORK_URL          clone URL (default https://github.com/robotgamedevelopers/framework.git)
#   ROCKETNET_READ_TOKEN   read token for rocketnet's https fetch (CI: github.token)
#   ROCKETNET_PIN          the rocketnet commit to vendor (default: origin/main
#                          after a fetch); the framework's script refuses one
#                          that is not on main

set -u

usage()
{
    echo "usage: tools/framework_vendor_main.sh [--bundle] <framework ref> <directory|bundle file>"
}

bundle_mode=0
if [ "${1:-}" = "--bundle" ]; then
    bundle_mode=1
    shift
fi

if [ $# -ne 2 ]; then
    usage
    exit 1
fi

framework_ref=$1
if [ $bundle_mode -eq 1 ]; then
    bundle_file=$2
    framework_dir=
else
    framework_dir=$2
fi

repo_root=$( cd "$( dirname "$0" )/.." && pwd )
framework_url=${FRAMEWORK_URL:-https://github.com/robotgamedevelopers/framework.git}

framework_sha=-
previous=-
pin=-
changed=-

verdict()
{
    # $1 pass|fail, $2 reason
    echo "framework vendor: $1 framework=$framework_sha previous=$previous pin=$pin changed=$changed reason=$2"
}

log_dir=$( mktemp -d "${TMPDIR:-/tmp}/framework-vendor.XXXXXX" ) || {
    echo "framework_vendor_main: FAIL -- could not make a log directory"
    verdict fail no-log-directory
    exit 1
}

if [ $bundle_mode -eq 1 ]; then
    if [ -e "$bundle_file" ]; then
        echo "framework_vendor_main: FAIL -- $bundle_file already exists; give a file that does not"
        verdict fail no-fresh-file
        exit 1
    fi
    framework_dir="$log_dir/framework"
elif [ -e "$framework_dir" ]; then
    echo "framework_vendor_main: FAIL -- $framework_dir already exists; give a directory that does not"
    verdict fail no-fresh-directory
    exit 1
fi

# ---- 1. clone the framework, read-only -----------------------------------

case "$framework_url" in
    https://github.com/*)
        # git ls-remote --get-url applies the url.*.insteadOf rewrites and
        # touches no network: through the deploy key, the URL comes back as
        # the play's alias (git@deploy-key-<owner>-<repo>:...)
        via=$( git ls-remote --get-url "$framework_url" 2> "$log_dir/get-url.log" ) || via=
        case "$via" in
            git@deploy-key-*) ;;
            *)
                echo "framework_vendor_main: FAIL -- no deploy key for $framework_url on this runner ($( hostname 2>/dev/null || echo '?' ) as $( id -un 2>/dev/null || echo '?' )): git does not rewrite it to a deploy-key alias (it stays '${via:-$framework_url}')"
                sed 's/^/  git: /' "$log_dir/get-url.log"
                echo "  the fleet installs one with its deploy-keys play, for the login the runner runs as:"
                echo "  nova-fleet github-runners -- -l <machine> --tags deploy-keys -e '{\"github_runner_user\": \"<login>\", \"github_runner_deploy_keys\": [{\"url\": \"$framework_url\", \"secret\": \"GITHUB_DEPLOY_KEY_FRAMEWORK_<MACHINE>\"}]}'"
                verdict fail no-deploy-key
                exit 1
                ;;
        esac
        echo "framework_vendor_main: cloning $framework_url through $via"
        ;;
esac

GIT_TERMINAL_PROMPT=0 git clone --quiet --no-checkout "$framework_url" "$framework_dir" > "$log_dir/clone.log" 2>&1
clone_status=$?

if [ $clone_status -ne 0 ]; then
    echo "framework_vendor_main: FAIL -- could not clone $framework_url"
    sed 's/^/  /' "$log_dir/clone.log"
    verdict fail clone
    exit 1
fi

git -C "$framework_dir" remote set-url --push origin no-push

target=$( git -C "$framework_dir" rev-parse --verify -q "origin/$framework_ref^{commit}" \
       || git -C "$framework_dir" rev-parse --verify -q "$framework_ref^{commit}" )
if [ -z "$target" ] || { [ $bundle_mode -eq 0 ] && ! git -C "$framework_dir" checkout --quiet --detach "$target" > "$log_dir/checkout.log" 2>&1; }; then
    echo "framework_vendor_main: FAIL -- '$framework_ref' is not a branch or commit of $framework_url"
    verdict fail ref
    exit 1
fi
framework_sha=$target

# ---- the source job's bundle ---------------------------------------------

if [ $bundle_mode -eq 1 ]; then
    # one branch, named as the legs ask for it, and HEAD on it, so a clone of
    # the bundle has origin/<ref> and checks nothing out it was not given
    git -C "$framework_dir" update-ref "refs/heads/$framework_ref" "$target" &&
    git -C "$framework_dir" symbolic-ref HEAD "refs/heads/$framework_ref" &&
    git -C "$framework_dir" bundle create "$bundle_file" HEAD "refs/heads/$framework_ref" > "$log_dir/bundle.log" 2>&1
    bundle_status=$?
    if [ $bundle_status -ne 0 ] || ! git -C "$framework_dir" bundle verify "$bundle_file" > "$log_dir/verify.log" 2>&1; then
        echo "framework_vendor_main: FAIL -- could not write a bundle of $framework_ref ($target) to $bundle_file"
        sed 's/^/  /' "$log_dir/bundle.log" "$log_dir/verify.log" 2>/dev/null
        verdict fail bundle
        exit 1
    fi
    echo "framework_vendor_main: bundled framework $framework_ref ($target) into $bundle_file ($( wc -c < "$bundle_file" | tr -d ' ' ) bytes)"
    rm -rf "$log_dir"
    verdict pass bundled
    exit 0
fi

manifest="$framework_dir/game/ThirdParty/rocketnet/VENDOR.md"
if [ -f "$manifest" ]; then
    previous=$( sed -nE 's/^\| commit \| \*\*([0-9a-f]{40})\*\* \|$/\1/p' "$manifest" )
    [ -n "$previous" ] || previous=-
fi

# ---- 2. rocketnet main ---------------------------------------------------

if [ -n "${ROCKETNET_PIN:-}" ]; then
    pin=$( git -C "$repo_root" rev-parse --verify -q "$ROCKETNET_PIN^{commit}" ) || pin=
else
    if ! git -C "$repo_root" fetch --quiet origin main > "$log_dir/fetch.log" 2>&1; then
        echo "framework_vendor_main: FAIL -- could not fetch rocketnet main into $repo_root"
        sed 's/^/  /' "$log_dir/fetch.log"
        pin=-
        verdict fail fetch
        exit 1
    fi
    pin=$( git -C "$repo_root" rev-parse --verify -q "refs/remotes/origin/main^{commit}" ) || pin=
fi
if [ -z "$pin" ]; then
    pin=-
    echo "framework_vendor_main: FAIL -- no rocketnet commit to vendor"
    verdict fail pin
    exit 1
fi
echo "framework_vendor_main: framework $framework_ref is $framework_sha, vendoring rocketnet $pin over $previous"

# ---- 3. the framework's own re-vendor ------------------------------------

revendor="$framework_dir/scripts/revendor_rocketnet.sh"
if [ ! -f "$revendor" ]; then
    echo "framework_vendor_main: FAIL -- the framework has no scripts/revendor_rocketnet.sh"
    verdict fail no-revendor-script
    exit 1
fi

# The re-vendor script clones from ROCKETNET_REPO (this checkout, read
# locally), then fetches main from GitHub itself to prove the pin is on main.
if [ -n "${ROCKETNET_READ_TOKEN:-}" ]; then
    auth=$( printf 'x-access-token:%s' "$ROCKETNET_READ_TOKEN" | base64 | tr -d '\n' )
    GIT_CONFIG_COUNT=1 \
    GIT_CONFIG_KEY_0=http.https://github.com/mas-bandwidth/.extraheader \
    GIT_CONFIG_VALUE_0="AUTHORIZATION: basic $auth" \
    GIT_TERMINAL_PROMPT=0 \
    ROCKETNET_REPO="$repo_root" \
        bash "$revendor" "$pin" > "$log_dir/revendor.log" 2>&1
    revendor_status=$?
    auth=
else
    GIT_TERMINAL_PROMPT=0 ROCKETNET_REPO="$repo_root" \
        bash "$revendor" "$pin" > "$log_dir/revendor.log" 2>&1
    revendor_status=$?
fi
sed 's/^/  revendor: /' "$log_dir/revendor.log"

if [ $revendor_status -ne 0 ]; then
    echo "framework_vendor_main: FAIL -- the framework's re-vendor script refused rocketnet $pin"
    verdict fail revendor
    exit 1
fi

changed=$( git -C "$framework_dir" status --porcelain -- game/ThirdParty/rocketnet | grep -vc ' game/ThirdParty/rocketnet/VENDOR.md$' )
echo "framework_vendor_main: files under game/ThirdParty/rocketnet changed by the re-vendor (VENDOR.md aside):"
git -C "$framework_dir" status --porcelain -- game/ThirdParty/rocketnet | sed 's/^/  /'

rm -rf "$log_dir"
verdict pass vendored
exit 0
