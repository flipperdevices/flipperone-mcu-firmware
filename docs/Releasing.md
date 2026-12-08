# Releasing

Work lands on `dev`. Release candidates are cut on `release-candidate`, releases on `release`; nothing else is ever tagged. How a version reaches the image: [Building.md](Building.md#versions).

## Branches

- `release-candidate` takes merges from `dev`, and in urgent cases a cherry-pick of a `dev` commit.
- `release` takes merges from `release-candidate` only.
- Both take changes only through pull requests merged with a merge commit; no direct or force pushes. A repository ruleset on the two branches enforces this.
- CI builds pull requests into either branch like any other, and builds and publishes their tags. Pushes to the branches themselves build nothing.

## Release candidate

1. Open a pull request from `dev` into `release-candidate` and merge it with **Create a merge commit**.
2. Tag the merge commit `X.Y.Z-rcN` and push the tag: `git tag 0.2.0-rc1 <merge commit> && git push origin 0.2.0-rc1`.

An urgent fix goes through a pull request too, so the tag still lands on a merge commit:

```shell
git switch -c fix/rc-<topic> origin/release-candidate
git cherry-pick -x <dev commit>
git push -u origin fix/rc-<topic>
gh pr create --base release-candidate
```

## Release

1. Open a pull request from `release-candidate` into `release` while its tip is the tested `X.Y.Z-rcN`, and merge it with **Create a merge commit**.
2. Tag the merge commit `X.Y.Z` and push the tag.

## What CI checks on a tag

`scripts/release_tag_check.py` runs before anything is built; a tag that fails it builds nothing.

- The tag is `X.Y.Z` or `X.Y.Z-rcN` and fits the image's version item: major, minor and patch 0–255, N 1–254, not `0.0.x`.
- The tagged commit is a merge commit on the first-parent history of `release-candidate` (for `-rcN`) or `release` (for a release).
- It is higher than every version tag in its history.
- A release candidate's version is not released yet without it.
- A release merges in a commit tagged as one of its release candidates and keeps that commit's tree.

The build itself then takes the tag as the version, and fails on a tag outside the version item's range.

## Slots after an update

Untagged builds have image version 0, below every release. Installing one over a release erases the release from the other slot when it accepts itself; installing a release over an untagged build keeps that build as the fallback. The erase rules: [Flashing.md](Flashing.md#slots).
