#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Synchronize published upstream releases into the Nexus backport fork.

The script is driven by fork tags rather than mutable state files. Upstream release tags are fetched into
refs/upstream-tags/* so they never collide with tags created in the fork. Validation and publication are separate:
the read-only validation job may execute merged upstream test code, while the publish job recreates exactly the
validated trees without executing them. Pushing a fork tag starts the binary release build workflow.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime
from typing import NamedTuple

UPSTREAM_REPO = 'anxdpanic/inputstream.SABR'
UPSTREAM_URL = 'https://github.com/anxdpanic/inputstream.SABR.git'
FORK_REPO = 'ColonelPanic-42/inputstream.SABR'
UPSTREAM_REMOTE = 'upstream'
UPSTREAM_TAG_REFS = 'refs/upstream-tags'
UPSTREAM_MAIN_REF = 'refs/upstream-main'
ADDON_XML = 'inputstream.sabr/addon.xml.in'
BUILD_WORKFLOW = '.github/workflows/build.yml'
# These files are owned by the fork, not upstream. Resetting them after each true merge keeps upstream automation
# and fork-facing documentation changes out of the final tree while preserving trusted fork synchronization and
# release orchestration.
FORK_CONTROLLED_PATHS = ('.github/platforms.json', '.github/toolchains', '.github/workflows',
                         'README.md', 'scripts/patch_release.py', 'scripts/sync_upstream_release.py',
                         'tests/test_patch_release.py', 'tests/test_sync_upstream_release.py')


class SyncError(RuntimeError):
    """An expected synchronization failure, safe to show in workflow logs."""


class Release(NamedTuple):
    tag: str
    title: str
    body: str
    prerelease: bool
    published_at: datetime


class ValidatedRelease(NamedTuple):
    tag: str
    upstream_commit: str
    tree: str


def default_runner(args, cwd=None):
    return subprocess.run(args, cwd=cwd, text=True, capture_output=True, check=False)


def _describe(args):
    return ' '.join(str(part) for part in args)


def run_checked(run, args, cwd=None):
    result = run(args, cwd)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout or '').strip()
        raise SyncError('`%s` failed%s' % (_describe(args), ': ' + detail if detail else ''))
    return result.stdout


def succeeded(run, args, cwd=None):
    return run(args, cwd).returncode == 0


def parse_time(value):
    return datetime.fromisoformat(value.replace('Z', '+00:00'))


def parse_releases(payload):
    """Published (not draft) GitHub releases, oldest first."""
    releases = []
    for item in payload:
        if item.get('draft'):
            continue
        try:
            tag = item['tag_name']
            releases.append(Release(tag=tag,
                                    title=item.get('name') or tag,
                                    body=item.get('body') or '',
                                    prerelease=bool(item.get('prerelease')),
                                    published_at=parse_time(item['published_at'])))
        except (KeyError, TypeError, ValueError) as exc:
            raise SyncError('upstream release response has an invalid entry: %s' % exc) from exc
    return sorted(releases, key=lambda release: release.published_at)


def newest_ancestor(releases, is_ancestor):
    """The newest release for which `is_ancestor` is true, or None."""
    ancestors = [release for release in releases if is_ancestor(release)]
    return ancestors[-1] if ancestors else None


def releases_from_baseline(releases, baseline):
    """The baseline and every release after it.

    The baseline is retained so a missing fork tag can be bootstrapped; already-tagged releases are skipped later.
    """
    return releases[releases.index(baseline):]


def addon_metadata(xml_text):
    """Read the add-on id and version from the XML template.

    addon.xml.in contains placeholders such as library_@PLATFORM@, which are not well-formed XML attribute names.
    Read the small amount of metadata needed here without parsing the template as complete XML.
    """
    tag = re.search(r'<addon\b(?P<attributes>.*?)>', xml_text, re.DOTALL)
    if tag is None:
        return '', ''

    def attribute(name):
        match = re.search(r'\b%s\s*=\s*(["\'])(?P<value>.*?)\1' % re.escape(name),
                          tag.group('attributes'), re.DOTALL)
        return match.group('value') if match else ''

    return attribute('id'), attribute('version')


def addon_version(xml_text):
    return addon_metadata(xml_text)[1]


def addon_version_at(run, ref):
    xml_text = run_checked(run, ('git', 'show', '%s:%s' % (ref, ADDON_XML)))
    return addon_version(xml_text)


def addon_version_in_worktree():
    with open(ADDON_XML, encoding='utf-8') as handle:
        return addon_version(handle.read())



ADDON_VERSION_RE = re.compile(r'(<addon\b[^>]*?\bversion\s*=\s*)(["\'])(.*?)(\2)', re.DOTALL)
ADDON_VERSION_MASK = '@ADDON_VERSION@'


def replace_addon_version(xml_text, version):
    """Replace the root add-on version attribute without reformatting the XML template."""
    match = ADDON_VERSION_RE.search(xml_text)
    if match is None:
        raise SyncError('add-on XML is missing a root version attribute')
    return xml_text[:match.start(3)] + version + xml_text[match.end(3):]


def merge_file_text(run, ours, base, theirs):
    """Three-way-merge text with git merge-file, or None when real conflicts remain."""
    with tempfile.TemporaryDirectory() as temp_dir:
        paths = []
        for name, contents in (('ours', ours), ('base', base), ('theirs', theirs)):
            path = os.path.join(temp_dir, name)
            with open(path, 'w', encoding='utf-8') as handle:
                handle.write(contents)
            paths.append(path)
        result = run(('git', 'merge-file', '-p', paths[0], paths[1], paths[2]), None)
    if result.returncode == 0:
        return result.stdout
    if result.returncode == 1:
        return None
    detail = (result.stderr or result.stdout or '').strip()
    raise SyncError('`git merge-file` failed%s' % (': ' + detail if detail else ''))


def resolve_addon_xml_version_conflict(run):
    """Resolve an add-on XML conflict while treating the version attribute as upstream-owned."""
    try:
        base = run_checked(run, ('git', 'show', ':1:%s' % ADDON_XML))
        ours = run_checked(run, ('git', 'show', ':2:%s' % ADDON_XML))
        theirs = run_checked(run, ('git', 'show', ':3:%s' % ADDON_XML))
    except SyncError:
        return False
    merged = merge_file_text(run,
                             replace_addon_version(ours, ADDON_VERSION_MASK),
                             replace_addon_version(base, ADDON_VERSION_MASK),
                             replace_addon_version(theirs, ADDON_VERSION_MASK))
    if merged is None:
        return False
    upstream_version = addon_version(theirs)
    merged = replace_addon_version(merged, upstream_version)
    if addon_version(merged) != upstream_version:
        return False
    with open(ADDON_XML, 'w', encoding='utf-8') as handle:
        handle.write(merged)
    run_checked(run, ('git', 'add', '--', ADDON_XML))
    return True


def ensure_ready(run, branch):
    current = run_checked(run, ('git', 'branch', '--show-current')).strip()
    if current != branch:
        raise SyncError('expected to be on %s, not %s' % (branch, current or '(detached HEAD)'))
    if run_checked(run, ('git', 'status', '--porcelain')).strip():
        raise SyncError('the working tree is not clean')


def ensure_upstream_tags(run, upstream_url):
    if succeeded(run, ('git', 'remote', 'get-url', UPSTREAM_REMOTE)):
        run_checked(run, ('git', 'remote', 'set-url', UPSTREAM_REMOTE, upstream_url))
    else:
        run_checked(run, ('git', 'remote', 'add', UPSTREAM_REMOTE, upstream_url))
    run_checked(run, ('git', 'fetch', '--no-tags', UPSTREAM_REMOTE,
                      '+refs/tags/*:%s/*' % UPSTREAM_TAG_REFS,
                      '+refs/heads/main:%s' % UPSTREAM_MAIN_REF))


def upstream_commit(run, tag):
    return run_checked(run, ('git', 'rev-parse', '--verify',
                             '%s/%s^{commit}' % (UPSTREAM_TAG_REFS, tag))).strip()


def local_tag_commit(run, tag):
    result = run(('git', 'rev-parse', '--verify', 'refs/tags/%s^{commit}' % tag), None)
    return result.stdout.strip() if result.returncode == 0 else ''


def is_ancestor(run, commit, ref='HEAD'):
    result = run(('git', 'merge-base', '--is-ancestor', commit, ref), None)
    if result.returncode == 0:
        return True
    if result.returncode == 1:
        return False
    detail = (result.stderr or result.stdout or '').strip()
    raise SyncError('`git merge-base` failed%s' % (': ' + detail if detail else ''))


def fork_tag_exists(run, tag):
    return succeeded(run, ('git', 'ls-remote', '--exit-code', '--refs', 'origin', 'refs/tags/%s' % tag))


def upstream_releases(run, upstream_repo):
    output = run_checked(run, ('gh', 'api', 'repos/%s/releases?per_page=100' % upstream_repo))
    try:
        payload = json.loads(output)
    except json.JSONDecodeError as exc:
        raise SyncError('could not parse the upstream release response') from exc
    return parse_releases(payload)


def validation_commands(build_dir):
    return (
        ('cmake', '-S', '.', '-B', build_dir, '-G', 'Ninja',
         '-DBUILD_ADDON=OFF', '-DBUILD_TESTING=ON', '-DCMAKE_BUILD_TYPE=Debug'),
        ('cmake', '--build', build_dir),
        ('ctest', '--test-dir', build_dir, '--output-on-failure'),
    )


def validate(run):
    """Build and test the merged tree in a temporary directory outside the checkout."""
    # Untrusted test subprocesses must not be able to write the trusted validation output emitted after they finish.
    output_path = os.environ.pop('GITHUB_OUTPUT', None)
    try:
        with tempfile.TemporaryDirectory() as build_dir:
            for command in validation_commands(build_dir):
                run_checked(run, command)
    finally:
        if output_path is not None:
            os.environ['GITHUB_OUTPUT'] = output_path


def validate_nexus_compatibility(workflow_source):
    match = re.search(r'^\s*KODI_REF:\s*["\']?([^\s"\'#]+)', workflow_source, re.MULTILINE)
    if match is None:
        raise SyncError('the build workflow does not declare KODI_REF')
    kodi_ref = match.group(1)
    if not re.match(r'^20\.\d+-Nexus$', kodi_ref):
        raise SyncError('the build workflow does not target Kodi 20 Nexus: %s' % kodi_ref)
    if '-DCMAKE_POLICY_VERSION_MINIMUM=3.5' not in workflow_source:
        raise SyncError('the Kodi 20 CMake compatibility flag is missing from the build workflow')


def validate_nexus_compatibility_in_worktree():
    with open(BUILD_WORKFLOW, encoding='utf-8') as handle:
        validate_nexus_compatibility(handle.read())


def validate_nexus_compatibility_at(run, ref):
    workflow_source = run_checked(run, ('git', 'show', '%s:%s' % (ref, BUILD_WORKFLOW)))
    validate_nexus_compatibility(workflow_source)


def validate_static_release_state(run, commit):
    upstream_version = addon_version_at(run, commit)
    worktree_version = addon_version_in_worktree()
    if worktree_version != upstream_version:
        raise SyncError('add-on version in the merged tree (%s) does not match the upstream release (%s)' %
                        (worktree_version, upstream_version))
    validate_nexus_compatibility_in_worktree()


def validate_release_state(run, commit):
    validate_static_release_state(run, commit)
    validate(run)


def is_fork_controlled(path):
    return any(path == controlled or path.startswith(controlled.rstrip('/') + '/')
               for controlled in FORK_CONTROLLED_PATHS)


def conflicted_paths(run):
    output = run_checked(run, ('git', 'diff', '--name-only', '--diff-filter=U'))
    return [line for line in output.splitlines() if line]


def remove_filesystem_path(path):
    if os.path.islink(path) or os.path.isfile(path):
        os.unlink(path)
    elif os.path.isdir(path):
        shutil.rmtree(path)


def normalize_fork_controlled_paths(run):
    """Reset fork-owned paths to HEAD in both index and worktree after a merge.

    `git reset HEAD -- path` also removes newly-added upstream files in those paths from the index. Deleting and
    restoring the worktree then removes any such files physically while restoring files owned by the fork.
    """
    for path in FORK_CONTROLLED_PATHS:
        run_checked(run, ('git', 'reset', '-q', 'HEAD', '--', path))
        if os.path.lexists(path):
            remove_filesystem_path(path)
        head_files = run_checked(run, ('git', 'ls-tree', '-r', '--name-only', 'HEAD', '--', path))
        if head_files.strip():
            run_checked(run, ('git', 'checkout', '-q', 'HEAD', '--', path))


def abort_merge(run):
    # The workflow verifies that the repository is clean before merging, so aborting or resetting discards only
    # the failed synchronization state. The reset fallback covers errors that occurred before MERGE_HEAD existed.
    result = run(('git', 'merge', '--abort'), None)
    if result.returncode != 0:
        run(('git', 'reset', '--hard', '-q', 'HEAD'), None)


def prepare_merge(run, release, commit):
    """Merge the upstream release into the worktree, preserving true upstream ancestry.

    Fork-owned automation paths are reset to the fork version after the merge. They are excluded before conflicts
    are reported, so upstream changes to them never become manual merge noise; conflicts outside those paths abort
    because they represent real divergence between upstream and the Nexus backport.
    """
    result = run(('git', 'merge', '--no-ff', '--no-commit', commit), None)
    detail = (result.stderr or result.stdout or '').strip()
    conflicts = conflicted_paths(run)
    merge_had_conflicts = bool(conflicts)
    if ADDON_XML in conflicts:
        try:
            resolve_addon_xml_version_conflict(run)
        except Exception:
            abort_merge(run)
            raise
        conflicts = conflicted_paths(run)
    uncontrolled = [path for path in conflicts if not is_fork_controlled(path)]
    if uncontrolled:
        abort_merge(run)
        raise SyncError('upstream release %s did not merge cleanly; conflicts: %s' %
                        (release.tag, ', '.join(uncontrolled)))
    if result.returncode != 0 and not conflicts and not merge_had_conflicts:
        abort_merge(run)
        raise SyncError('upstream release %s could not be merged%s; no release was published' %
                        (release.tag, ': ' + detail if detail else ''))
    normalize_fork_controlled_paths(run)
    remaining = conflicted_paths(run)
    if remaining:
        abort_merge(run)
        raise SyncError('fork-controlled paths for %s could not be restored cleanly; conflicts: %s' %
                        (release.tag, ', '.join(remaining)))


def validate_bootstrap(run, commit):
    validate_release_state(run, commit)


def upstream_controlled_changes(run, commit):
    """Fork-owned paths upstream changed since the merge base; their content is deliberately not merged."""
    base = run_checked(run, ('git', 'merge-base', 'HEAD', commit)).strip()
    output = run_checked(run, ('git', 'diff', '--name-only', base, commit, '--') + FORK_CONTROLLED_PATHS)
    return sorted(line for line in output.splitlines() if line)


def fork_owned_review_section(paths):
    lines = '\n'.join('- `%s`' % path for path in paths)
    return ('## Fork-owned upstream files changed\n\n'
            'Upstream changed files this fork intentionally owns. Synchronization kept the fork versions; '
            'review the upstream changes for manual backports:\n\n%s' % lines)


def report_upstream_controlled_changes(release, paths):
    if not paths:
        return
    message = ('upstream changed fork-owned files in %s; review them for manual backports: %s' %
               (release.tag, ', '.join(paths)))
    if os.environ.get('GITHUB_ACTIONS') == 'true':
        print('::warning::%s' % message)
    else:
        print('warning: %s' % message)


def upstream_tag_message(tag, upstream_notes='', controlled_paths=()):
    message = 'Nexus backport of upstream %s' % tag
    if upstream_notes.strip():
        message += '\n\n## Upstream release notes\n\n%s' % upstream_notes.strip()
    if controlled_paths:
        message += '\n\n%s' % fork_owned_review_section(controlled_paths)
    return message


def tag_and_push(run, tag, branch, push_branch, upstream_notes='', controlled_paths=()):
    head = run_checked(run, ('git', 'rev-parse', 'HEAD')).strip()
    existing = local_tag_commit(run, tag)
    if existing and existing != head:
        # The fork does not yet have this remote tag, so a same-named local tag is a stale upstream tag.
        run_checked(run, ('git', 'tag', '-d', tag))
        existing = ''
    if not existing:
        run_checked(run, ('git', 'tag', '-a', '--cleanup=verbatim', tag, '-m',
                          upstream_tag_message(tag, upstream_notes, controlled_paths)))
    tag_ref = f'refs/tags/{tag}:refs/tags/{tag}'
    if push_branch:
        run_checked(run, ('git', 'push', '--atomic', 'origin', f'HEAD:refs/heads/{branch}', tag_ref))
    else:
        run_checked(run, ('git', 'push', 'origin', tag_ref))


def fetch_fork_tag(run, tag):
    """Make the authoritative fork tag available locally, replacing any same-named upstream tag."""
    run_checked(run, ('git', 'fetch', 'origin', f'+refs/tags/{tag}:refs/tags/{tag}'))


def upstream_commit_trailer(run, ref):
    output = run_checked(run, ('git', 'show', '-s', '--format=%(trailers:key=Upstream-Commit,valueonly)', ref))
    return output.strip()


def commit_records_upstream_release(run, fork_commit, upstream_release_commit):
    return (is_ancestor(run, upstream_release_commit, fork_commit) or
            upstream_commit_trailer(run, fork_commit) == upstream_release_commit)


def upstream_commit_incorporated(run, commit):
    """Whether the fork explicitly synchronized this upstream commit as a release boundary.

    True ancestry alone is not sufficient: a newer upstream merge can incidentally contain an older maintenance
    release that was never synchronized into this fork. Require a fork merge commit (outside upstream's own history)
    whose second parent is the release commit. The trailer remains useful metadata but is not required for recovery
    of manually created merges.
    """
    if not is_ancestor(run, commit):
        return False
    output = run_checked(run, ('git', 'log', '--format=%H %P', '--min-parents=2',
                               'HEAD', '--not', UPSTREAM_MAIN_REF))
    for line in output.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] == commit:
            return True
    return False


def fork_point(run):
    """The upstream commit this fork originally diverged from."""
    return run_checked(run, ('git', 'merge-base', 'HEAD', UPSTREAM_MAIN_REF)).strip()


def incorporated_or_fork_point(run, commit):
    return upstream_commit_incorporated(run, commit) or fork_point(run) == commit


def mainline_incorporated_or_fork_point(run, commit):
    """Whether a commit can anchor the upstream mainline synchronization sequence.

    Maintenance releases may be synchronized, but unless upstream merges them back into main they must not become
    the baseline: later mainline releases do not necessarily descend from their side branch.
    """
    return incorporated_or_fork_point(run, commit) and is_ancestor(run, commit, UPSTREAM_MAIN_REF)


def validate_existing_fork_tag(run, release, upstream_release_commit):
    """Reject accidental upstream tags before accepting a same-named fork tag as synchronized."""
    tag_commit = local_tag_commit(run, release.tag)
    if not tag_commit:
        raise SyncError('fork tag %s could not be resolved locally' % release.tag)
    if not commit_records_upstream_release(run, tag_commit, upstream_release_commit):
        raise SyncError('fork tag %s does not record its upstream release commit' % release.tag)
    if not is_ancestor(run, tag_commit, 'origin/main'):
        raise SyncError('fork tag %s is not part of origin/main' % release.tag)
    if not is_ancestor(run, upstream_release_commit, 'origin/main'):
        raise SyncError('upstream release %s is not true-merged into origin/main' % release.tag)
    if is_ancestor(run, tag_commit, UPSTREAM_MAIN_REF):
        raise SyncError('fork tag %s points to unbackported upstream history' % release.tag)
    if addon_version_at(run, tag_commit) != addon_version_at(run, upstream_release_commit):
        raise SyncError('fork tag %s add-on version does not match its upstream release' % release.tag)
    validate_nexus_compatibility_at(run, tag_commit)


def mainline_releases_from_baseline(run, releases, baseline):
    """The baseline plus later releases whose commits descend from it.

    Maintenance releases may be synchronized, but a pre-release published only from a side branch (for example a
    future Kodi line's beta) is not an automatic upgrade for this fork. It can still be synchronized explicitly
    once reviewed; leaving it out here prevents an untested side line from blocking later mainline releases.
    """
    selected = [baseline]
    baseline_commit = upstream_commit(run, baseline.tag)
    for candidate in releases[releases.index(baseline) + 1:]:
        candidate_commit = upstream_commit(run, candidate.tag)
        on_mainline = is_ancestor(run, candidate_commit, UPSTREAM_MAIN_REF)
        if candidate.prerelease and not on_mainline:
            print('skipping %s: it is a side-branch pre-release' % candidate.tag)
        elif is_ancestor(run, baseline_commit, candidate_commit):
            selected.append(candidate)
        else:
            print('skipping %s: it does not descend from the %s mainline' % (candidate.tag, baseline.tag))
    return selected


def choose_releases(run, upstream_repo, explicit_tag):
    releases = upstream_releases(run, upstream_repo)
    if not releases:
        raise SyncError('upstream has no published releases')
    baseline = newest_ancestor(
        releases,
        lambda release: mainline_incorporated_or_fork_point(run, upstream_commit(run, release.tag)))
    if explicit_tag:
        matching = [release for release in releases if release.tag == explicit_tag]
        if not matching:
            raise SyncError('upstream has no published release tagged %s' % explicit_tag)
        if baseline is not None:
            baseline_commit = upstream_commit(run, baseline.tag)
            candidate_commit = upstream_commit(run, matching[0].tag)
            if not is_ancestor(run, baseline_commit, candidate_commit):
                raise SyncError('upstream release %s does not descend from the %s mainline; refusing to downgrade' %
                                (matching[0].tag, baseline.tag))
        return matching, baseline
    if baseline is None:
        raise SyncError('no upstream release is recorded in this fork; cannot choose a synchronization baseline')
    return mainline_releases_from_baseline(run, releases, baseline), baseline


def tree_at(run, ref):
    return run_checked(run, ('git', 'rev-parse', '--verify', ref + '^{tree}')).strip()


def validated_entry(run, release, upstream_release_commit, ref='HEAD'):
    return ValidatedRelease(tag=release.tag, upstream_commit=upstream_release_commit, tree=tree_at(run, ref))


def write_validation_output(entries):
    payload = json.dumps([entry._asdict() for entry in entries], separators=(',', ':'))
    print('validated releases: %s' % payload)
    output_path = os.environ.get('GITHUB_OUTPUT')
    if output_path:
        with open(output_path, 'a', encoding='utf-8') as output:
            output.write('count=%d\n' % len(entries))
            output.write('releases=%s\n' % payload)


def parse_validated_releases(payload):
    try:
        raw_entries = json.loads(payload)
        entries = [ValidatedRelease(tag=item['tag'], upstream_commit=item['upstream_commit'], tree=item['tree'])
                   for item in raw_entries]
    except (KeyError, TypeError, ValueError) as exc:
        raise SyncError('validated release data is invalid') from exc
    if not all(entry.tag and entry.upstream_commit and entry.tree and
               isinstance(entry.tag, str) and isinstance(entry.upstream_commit, str) and
               isinstance(entry.tree, str) for entry in entries):
        raise SyncError('validated release data contains an incomplete entry')
    return entries


def validate_sync(run=default_runner, upstream_repo=UPSTREAM_REPO, branch='main',
                  upstream_url=UPSTREAM_URL, explicit_tag=None, dry_run=False):
    """Merge and execute untrusted validation in a read-only job, then report exact validated trees."""
    ensure_ready(run, branch)
    ensure_upstream_tags(run, upstream_url)
    targets, baseline = choose_releases(run, upstream_repo, explicit_tag)
    if baseline:
        print('upstream synchronization baseline: %s' % baseline.tag)
    print('candidate upstream releases: %s' % ', '.join(release.tag for release in targets))
    validated = []
    failure = None
    for release in targets:
        commit = upstream_commit(run, release.tag)
        if dry_run:
            print('would validate and publish %s' % release.tag)
            continue
        try:
            if fork_tag_exists(run, release.tag):
                print('%s already has a fork tag; validating it' % release.tag)
                fetch_fork_tag(run, release.tag)
                validate_existing_fork_tag(run, release, commit)
                print('%s is already synchronized; skipping' % release.tag)
            elif incorporated_or_fork_point(run, commit):
                print('%s is already incorporated; validating its bootstrap tree' % release.tag)
                validate_bootstrap(run, commit)
                validated.append(validated_entry(run, release, commit))
            elif is_ancestor(run, commit):
                # A newer synchronized merge can contain an older maintenance release incidentally. That older
                # release cannot be tagged at the current tree (its version no longer matches), so it is superseded
                # rather than merged again.
                print('%s is contained in a newer synchronized release; skipping' % release.tag)
            else:
                print('merging and validating upstream release %s' % release.tag)
                merge_release(run, release, commit)
                validated.append(validated_entry(run, release, commit))
        except Exception as exc:
            # Even an unexpected failure must not discard entries already validated: publishing those entries is
            # safer than repeatedly blocking them behind the first bad newer release.
            failure = exc
            print('validation stopped at %s; already-validated releases will still be reported' % release.tag)
            break
    write_validation_output(validated)
    if dry_run:
        print('dry run: no validation output was produced')
    elif not validated and failure is None:
        print('upstream releases are already synchronized')
    if failure is not None:
        raise failure
    return len(validated)


def commit_merge(run, release, upstream_release_commit, controlled_paths=()):
    message = ('Backport upstream release %s\n\nUpstream-Commit: %s' % (release.tag, upstream_release_commit))
    if controlled_paths:
        message += ('\n\nFork-owned upstream files changed; review for manual backports:\n' +
                    '\n'.join('- %s' % path for path in controlled_paths))
    run_checked(run, ('git', 'commit', '--allow-empty', '-m', message))


def merge_release(run, release, commit):
    controlled = upstream_controlled_changes(run, commit)
    report_upstream_controlled_changes(release, controlled)
    prepare_merge(run, release, commit)
    try:
        validate_release_state(run, commit)
    except Exception:
        abort_merge(run)
        raise
    commit_merge(run, release, commit, controlled)
    return controlled


def merge_validated_release(run, release, entry):
    """Recreate a validated merge without executing any merged code, requiring the exact validated tree."""
    controlled = upstream_controlled_changes(run, entry.upstream_commit)
    report_upstream_controlled_changes(release, controlled)
    prepare_merge(run, release, entry.upstream_commit)
    try:
        validate_static_release_state(run, entry.upstream_commit)
        actual_tree = run_checked(run, ('git', 'write-tree')).strip()
        if actual_tree != entry.tree:
            raise SyncError('merged tree for %s does not match the validated tree' % release.tag)
    except Exception:
        abort_merge(run)
        raise
    commit_merge(run, release, entry.upstream_commit, controlled)
    return controlled


def publish_validated_sync(validated_payload, run=default_runner, upstream_repo=UPSTREAM_REPO, branch='main',
                           upstream_url=UPSTREAM_URL):
    """Push exact validated trees without executing upstream-controlled code.

    Each pushed tag starts the repository's binary build workflow. That workflow owns per-platform compilation,
    packaging and GitHub release creation.
    """
    entries = parse_validated_releases(validated_payload)
    if not entries:
        print('no validated releases to publish')
        return 0
    ensure_ready(run, branch)
    ensure_upstream_tags(run, upstream_url)
    releases = {release.tag: release for release in upstream_releases(run, upstream_repo)}
    published = 0
    for entry in entries:
        release = releases.get(entry.tag)
        if release is None:
            raise SyncError('validated upstream release %s is no longer published upstream' % entry.tag)
        commit = upstream_commit(run, entry.tag)
        if commit != entry.upstream_commit:
            raise SyncError('upstream tag %s moved after validation; manual review is required' % entry.tag)
        if fork_tag_exists(run, entry.tag):
            print('%s already has a fork tag; validating it before publishing' % entry.tag)
            fetch_fork_tag(run, entry.tag)
            validate_existing_fork_tag(run, release, commit)
            if tree_at(run, 'refs/tags/%s' % entry.tag) != entry.tree:
                raise SyncError('fork tag %s does not match the validated tree' % entry.tag)
            print('%s is already synchronized; skipping' % entry.tag)
            continue
        if incorporated_or_fork_point(run, commit):
            print('%s is already incorporated; bootstrapping its fork tag' % entry.tag)
            validate_static_release_state(run, commit)
            if tree_at(run, 'HEAD') != entry.tree:
                raise SyncError('main no longer matches the validated bootstrap tree for %s' % entry.tag)
            tag_and_push(run, entry.tag, branch, push_branch=False, upstream_notes=release.body)
        else:
            print('recreating validated merge for upstream release %s' % entry.tag)
            controlled = merge_validated_release(run, release, entry)
            tag_and_push(run, entry.tag, branch, push_branch=True, upstream_notes=release.body,
                         controlled_paths=controlled)
        print('pushed %s; the tag build now owns binary packaging and release creation' % entry.tag)
        published += 1
    if not published:
        print('validated releases were already published')
    return published


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--upstream-repo', default=UPSTREAM_REPO)
    parser.add_argument('--branch', default='main')
    parser.add_argument('--tag', help='synchronize one upstream release tag instead of discovering pending releases')
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--validate-only', action='store_true',
                      help='merge and validate in a read-only job, producing validated tree metadata')
    mode.add_argument('--publish-validated',
                      help='JSON metadata from --validate-only to push without executing merged code')
    parser.add_argument('--dry-run', action='store_true',
                        help='show what would be validated without changing anything')
    args = parser.parse_args(argv)
    try:
        if args.validate_only:
            validate_sync(explicit_tag=args.tag, dry_run=args.dry_run,
                          upstream_repo=args.upstream_repo, branch=args.branch)
        else:
            if args.tag or args.dry_run:
                raise SyncError('--tag and --dry-run are only meaningful with --validate-only')
            publish_validated_sync(args.publish_validated, upstream_repo=args.upstream_repo, branch=args.branch)
    except SyncError as exc:
        print('error: %s' % exc, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
