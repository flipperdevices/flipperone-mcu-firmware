# Releasing

Work lands on `dev`. Release candidates are cut on `release-candidate`, releases on `release`; nothing else is ever tagged. How a version reaches the image: [Building.md](Building.md#versions).

## Branches

- `release-candidate` takes merges from `dev`, and in urgent cases a cherry-pick of a `dev` commit.
- `release` takes merges from `release-candidate` only.
- Only maintainers and admins can push to `release*` branches and create, move or delete version tags (`[0-9]*`), and nobody can force-push the branches: three repository rulesets enforce this. Maintainers merge in a local checkout and push.
- CI builds and publishes the tags. Pushes to the branches themselves build nothing.

## Release candidate

```shell
git fetch origin
git switch release-candidate && git merge --ff-only origin/release-candidate
git merge --no-ff origin/dev
git tag 0.2.0-rc1
git push origin release-candidate 0.2.0-rc1
```

Always `--no-ff`: the tag must land on a merge commit. An urgent fix is cherry-picked onto a side branch and merged the same way:

```shell
git switch -c fix/rc-<topic> release-candidate
git cherry-pick -x <dev commit>
git switch release-candidate && git merge --no-ff fix/rc-<topic>
```

To tag the latest release candidate again with a new version, for example to match a Linux release, merge an empty commit: a commit carries one version tag, and the old tag has to keep building.

```shell
git switch release-candidate && git merge --ff-only origin/release-candidate
git switch -c sync/<version>
git commit --allow-empty -m "release: <version>"
git switch release-candidate && git merge --no-ff sync/<version>
git tag <version>
git push origin release-candidate <version>
```

## Release

Merge the tag of the tested release candidate, whatever has landed on `release-candidate` since:

```shell
git switch release && git merge --ff-only origin/release
git merge --no-ff 0.2.0-rc1
git tag 0.2.0
git push origin release 0.2.0
```

## What CI checks on a tag

`scripts/release_tag_check.py` runs before anything is built; a tag that fails it builds nothing. Delete a refused tag (`git push origin :refs/tags/<tag>`): left in place, it can fail the checks of later tags.

- The tag is `X.Y.Z` or `X.Y.Z-rcN` and fits the image's version item: major, minor and patch 0–255, N 1–254, not `0.0.x`.
- The tagged commit is a merge commit on the first-parent history of `release-candidate` (for `-rcN`) or `release` (for a release).
- It is the only version tag on its commit, higher than every version tag in its history, and lower than every version tag on a later commit of that first-parent history.
- No release candidate of a version follows its release.
- A release merges in the latest release candidate of its version, a commit of `release-candidate` whose tag passes these checks too, and keeps that commit's tree.

The build itself then takes the tag as the version, and fails on a tag outside the version item's range, on a tag that only starts like a version, and on a tag build whose tree differs from the tag.

Untagged builds rank below every release, which decides what the other slot keeps after an update: [Building.md](Building.md#versions), [Flashing.md](Flashing.md#slots).
