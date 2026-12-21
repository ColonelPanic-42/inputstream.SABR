# Nexus fork maintenance

This is the fork-specific maintenance guide. [BUILDING.md](BUILDING.md) intentionally tracks upstream's build
documentation; substitute Kodi `20.5-Nexus` wherever it names upstream's Kodi/Omega reference. This fork targets
Kodi 20 (Nexus), InputStream API 3.2.0, while intentionally keeping upstream's `21.x` add-on versions: that version
identifies the inputstream.sabr release lineage, while the Kodi version it loads on is determined by the Kodi
add-on API dependencies generated at build time.

## Fork-owned build definition and entry point

The binary build definition and fork-facing entry point are one fork-owned unit:

- `.github/workflows/`
- `.github/platforms.json`
- `.github/toolchains/`
- `README.md`
- `scripts/patch_release.py`
- `scripts/sync_upstream_release.py`
- `tests/test_patch_release.py`
- `tests/test_sync_upstream_release.py`

Upstream changes to these paths are deliberately not merged: the synchronization merge keeps the fork versions.
That avoids partial combinations such as an upstream platform appearing in the matrix without the workflow support
it needs. When upstream does change one of these paths, synchronization emits a workflow warning and records the
paths in the merge commit and release tag message so they can be reviewed for manual backporting.

The fork's build workflow differs from upstream's by using Kodi `20.5-Nexus`, passing
`-DCMAKE_POLICY_VERSION_MINIMUM=3.5` for Kodi 20's add-on build system, running the synchronization/patch-release
pytest suites, and creating GitHub releases with `--notes-from-tag` so the curated annotated tag message is used.

## Upstream release synchronization

`.github/workflows/sync-upstream-release.yml` runs after pushes to `main`, polls upstream once per hour, and can
be run manually, optionally for one tag or as a dry run. Its validation job true-merges each unpublished upstream
release in a read-only job, keeps this fork's owned files rather than upstream's, builds and runs the unit tests,
and records the exact validated tree. Its publish job recreates those exact trees without executing merged upstream code, then pushes
`main` and the release tag atomically. The pushed tag starts the build workflow, which owns the per-platform binary
builds, zips and GitHub release.

A pre-release published only from an upstream side branch, such as a beta for a future Kodi line, is skipped by
automatic polling. It can still be synchronized explicitly after review, but it should not block the mainline
release series or create conflict resolution work before upstream has committed that line to `main`.

Conflicts outside the fork-owned paths stop synchronization for manual resolution: they are real divergence between
upstream and the Nexus backport. When `inputstream.sabr/addon.xml.in` conflicts, synchronization three-way-merges
the rest of the template but treats the add-on `version` as upstream-owned, so a synchronized upstream release
resets any fork patch suffix. Fork tags, not a state file, record what has been synchronized. Upstream release tags
are fetched only into `refs/upstream-tags/*`, so they cannot collide with the fork's tags.

Publishing needs an `UPSTREAM_SYNC_TOKEN` repository secret: a personal access token with contents and workflows
write permission for this repository. `GITHUB_TOKEN` is deliberately not a fallback. True upstream merges can carry
workflow-file changes in their history, which `GITHUB_TOKEN` cannot push, and pushes made with `GITHUB_TOKEN` do not
trigger the tag build that creates binary releases. If a tag is pushed but its build fails, re-run that build after
fixing the cause; the synchronization script does not move or recreate an existing tag.

## Intermediate fork patch releases

`.github/workflows/patch-release.yml` runs after pushes to `main` (and can be run manually). When `main` contains
unreleased changes to the compiled add-on or its packaged metadata (`src/`, `inputstream.sabr/`, `cmake/`,
`depends/`, or the root `CMakeLists.txt`), it adds a resetting `+cpN` suffix to the current upstream base version
in `inputstream.sabr/addon.xml.in`: `21.1.1+cp1` is newer than `21.1.1` for Kodi but older than the next upstream
`21.1.2`. Automation, documentation, research, tooling and test-only changes do not create a user-facing patch
release. The first patch after a new upstream synchronization restarts at `cp1`. When that upstream base tag is
missing after a manual conflict-resolution merge, patch release skips it: upstream synchronization runs on the
same push and owns bootstrapping the base tag.

Like upstream synchronization, validation and publication are separate. The read-only validation job builds and
tests the exact patch tree; the write-capable publish job recreates and compares that tree without running the
tests, commits only the version bump, creates an annotated tag, and pushes `main` and the tag atomically. The tag
message combines GitHub-generated pull-request notes for the fork patch with the corresponding upstream release
notes. The pushed tag starts the build workflow, which owns the platform binary builds and GitHub release. A patch
tag has no hyphenated suffix unless its upstream base version already has one, so a stable base produces a normal
release rather than a pre-release.

Publication uses the same `UPSTREAM_SYNC_TOKEN` secret as upstream synchronization, because tags pushed with
`GITHUB_TOKEN` do not trigger the build workflow. If the tag is pushed but the binary build fails, re-run that
build after fixing the cause; the patch workflow does not move or recreate an existing tag. Re-running a failed
patch publish job is safe: it recognizes an already-pushed tag after verifying that its tree exactly matches the
validated tree.

To release manually instead, set the version in `inputstream.sabr/addon.xml.in`, commit, then tag and push the tag:
`git tag -a --cleanup=verbatim v<version> -m <notes>` and `git push origin v<version>`.
