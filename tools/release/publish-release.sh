#!/bin/sh
set -eu
umask 022

fail() { echo "$1" >&2; exit 1; }
valid_version() { printf '%s\n' "$1" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$'; }
verify() {
    (cd "$1" && printf '%s  release.sha256\n' "$digest" | sha256sum --strict --quiet -c - &&
        sha256sum --strict --quiet -c release.sha256) || fail 'Release files differ. Restore the original bundle or bump the version.'
}

[ "$#" = 5 ] || fail 'Expected action, web root, stage, version and checksum-list digest.'
action=$1
root=$2
stage=$3
version=$4
digest=$5
valid_version "$version" || fail 'Invalid version.'
case "$stage" in "$root"/.release-staging-*) ;; *) fail 'Invalid stage.' ;; esac
cd "$root"
exec 9>.client-release.lock
flock -n 9 || fail 'Another client release is active.'
archive=releases/v$version
current=releases/current
live=''
if [ -e version.txt ]; then
    live=$(cat version.txt)
    valid_version "$live" || fail 'Invalid live version.'
    [ "$(printf '%s\n%s\n' "$live" "$version" | sort -V | tail -1)" = "$version" ] || fail 'Refusing a downgrade.'
elif [ -e OmniStatsInstaller.msi ] || [ -e release-manifest.json ] || [ -L version.txt ]; then
    fail 'Missing live version. Recover the existing release first.'
fi
if [ -e "$archive" ]; then
    [ "$digest" != - ] || fail 'This version already exists. Restore its original bundle.'
    verify "$archive"
elif [ "$live" = "$version" ]; then
    fail 'This version is already published. Never replace it.'
fi

case "$action" in
    probe)
        if [ -d "$archive" ]; then echo reserved; else echo absent; fi
        exit 0 ;;
    reserve)
        verify "$stage/files"
        if [ ! -d "$archive" ]; then
            mkdir -p releases
            chmod 755 "$stage/files"
            chmod 644 "$stage/files"/*
            mv -T -- "$stage/files" "$archive"
        fi
        exit 0 ;;
    activate) [ -d "$archive" ] || fail 'No reserved release.' ;;
    *) fail 'Unknown action.' ;;
esac

# Migrate regular files through a snapshot of the old version. A failed migration still serves the old bytes.
files=$(awk '{print $2}' "$archive/release.sha256")
if [ ! -L "$current" ] && [ -n "$live" ]; then
    previous=releases/v$live
    if [ ! -d "$previous" ]; then
        mkdir "$stage/previous"
        for name in $files; do
            if [ -f "$name" ]; then cp -p -- "$name" "$stage/previous/$name"; fi
        done
        mv -T -- "$stage/previous" "$previous"
    fi
    for name in $files; do
        if [ -f "$name" ]; then cmp -s "$name" "$previous/$name" || fail 'Existing release snapshot differs.'; fi
    done
    ln -s "v$live" "$current"
fi
for name in $files; do
    if [ -L "$name" ]; then
        [ "$(readlink "$name")" = "$current/$name" ] || fail 'Unexpected website symlink.'
    else
        ln -s "$current/$name" "$stage/$name"
        mv -Tf -- "$stage/$name" "$name"
    fi
done
if [ "$live" != "$version" ]; then
    ln -s "v$version" "$stage/next"
    mv -Tf -- "$stage/next" "$current"
fi
sha256sum --check --strict --quiet "$archive/release.sha256" || fail 'Latest aliases do not match the archive.'
