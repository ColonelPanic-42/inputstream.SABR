#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tag an intermediate fork patch release for unreleased commits on main.

Validation and publication are separate because validating a merge can execute upstream test code. The read-only
validation job may execute that code; the write-capable publish job recreates only the exact validated version-bump
tree and never runs the tests. Pushing the annotated tag starts the binary build workflow, which owns platform
packaging and GitHub release creation. Release versions use a resetting ``+cpN`` suffix; git tags encode ``~`` as
``-`` because git refs cannot contain tilde.
"""

import argparse
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
from typing import NamedTuple

_scripts_dir = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location('sync_upstream_release',
                                               os.path.join(_scripts_dir, 'sync_upstream_release.py'))
sync = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sync)

FORK_REPO = 'ColonelPanic-42/inputstream.SABR'
UPSTREAM_REPO = 'anxdpanic/inputstream.SABR'
BRANCH = 'main'
PATCH_VERSION_RE = re.compile(r'^(?P<base>.+)\+cp(?P<number>[1-9][0-9]*)$')
HEX40_RE = re.compile(r'^[0-9a-f]{40}$')
# Inputs to the compiled add-on or its packaged metadata. Automation, documentation and tests do not need a
# user-facing patch release on their own.
PATCH_AFFECTED_PATHS = ('CMakeLists.txt', 'cmake/', 'depends/', 'inputstream.sabr/', 'src/')


class PatchReleasePlan(NamedTuple):
    action: str  # 'bump' or 'publish-current'
    base_version: str
    version: str
    tag: str
    previous_tag: str


class ValidatedPatchRelease(NamedTuple):
    action: str
    base_version: str
    version: str
    tag: str
    previous_tag: str
    head: str
    tree: str

    @property
    def plan(self):
        return PatchReleasePlan(self.action, self.base_version, self.version, self.tag, self.previous_tag)


def default_runner(args, cwd=None):
    return subprocess.run(args, cwd=cwd, text=True, capture_output=True, check=False)


def split_patch_version(version):
    """(upstream base version, patch number); number zero means no patch suffix."""
    match = PATCH_VERSION_RE.match(version)
    if match:
        base = match.group('base')
        if '+cp' in base:
            raise sync.SyncError('add-on version has a malformed patch suffix: %s' % version)
        return base, int(match.group('number'))
    if '+cp' in version:
        raise sync.SyncError('add-on version has a malformed patch suffix: %s' % version)
    return version, 0


def patched_version(base, number):
    if number < 1:
        raise sync.SyncError('patch numbers start at 1')
    return '%s+cp%d' % (base, number)


def tag_for_version(version):
    """The git-safe tag for an add-on version ('~' is not allowed in git refs)."""
    return 'v' + version.replace('~', '-')


def previous_patch_tag(base_version, number):
    if number <= 1:
        return tag_for_version(base_version)
    return tag_for_version(patched_version(base_version, number - 1))


def head_commit(run):
    return sync.run_checked(run, ('git', 'rev-parse', 'HEAD')).strip()


def write_tree(run):
    return sync.run_checked(run, ('git', 'write-tree')).strip()


def affects_patch_release(path):
    return path == 'CMakeLists.txt' or any(path.startswith(affected) for affected in PATCH_AFFECTED_PATHS
                                           if affected.endswith('/'))


def has_patch_release_changes(run, boundary_tag):
    diff = sync.run_checked(run, ('git', 'diff', '--name-only', '%s..HEAD' % boundary_tag))
    return any(affects_patch_release(path) for path in diff.splitlines())


def plan_patch_release(run):
    """Return the tag required at HEAD, or None when HEAD already has its patch tag."""
    version = sync.addon_version_in_worktree()
    base_version, number = split_patch_version(version)
    current_tag = tag_for_version(version)
    current_tag_commit = sync.local_tag_commit(run, current_tag)
    head = head_commit(run)

    if number and current_tag_commit == head:
        return None
    if number and not current_tag_commit:
        # This both recovers an interrupted release commit and batches any commits made since that interruption.
        return PatchReleasePlan('publish-current', base_version, version, current_tag,
                                previous_patch_tag(base_version, number))
    if not current_tag_commit:
        # Upstream synchronization owns bootstrapping this missing base tag and runs on the same main push.
        return None
    if not number and head == current_tag_commit:
        return None

    if not has_patch_release_changes(run, current_tag):
        return None

    next_number = number + 1
    next_version = patched_version(base_version, next_number)
    return PatchReleasePlan('bump', base_version, next_version, tag_for_version(next_version), current_tag)


def generated_notes(run, fork_repo, tag, previous_tag):
    command = ('gh', 'api', 'repos/%s/releases/generate-notes' % fork_repo,
               '-f', 'tag_name=%s' % tag, '-f', 'previous_tag_name=%s' % previous_tag)
    payload = json.loads(sync.run_checked(run, command))
    body = payload.get('body')
    if not isinstance(body, str):
        raise sync.SyncError('GitHub generated release notes were malformed')
    return body.strip()


def upstream_notes(run, upstream_repo, base_version):
    base_tag = tag_for_version(base_version)
    output = sync.run_checked(run, ('gh', 'release', 'view', base_tag, '--repo', upstream_repo,
                                    '--json', 'body'))
    payload = json.loads(output)
    body = payload.get('body')
    if not isinstance(body, str):
        raise sync.SyncError('upstream release notes for %s were malformed' % base_tag)
    return body.strip()


def patch_release_notes(run, plan, fork_repo=FORK_REPO, upstream_repo=UPSTREAM_REPO):
    generated = generated_notes(run, fork_repo, plan.tag, plan.previous_tag)
    upstream_body = upstream_notes(run, upstream_repo, plan.base_version)
    base_tag = tag_for_version(plan.base_version)
    patch_label = plan.version[len(plan.base_version):]
    return ('Patch release `%s`\n\n## Fork patch `%s`\n\n%s\n\n---\n\n## Upstream `%s`\n\n%s' %
            (plan.version, patch_label, generated or '_No pull requests found._', base_tag,
             upstream_body or '_No upstream release notes._'))


def write_patch_version(version):
    with open(sync.ADDON_XML, encoding='utf-8') as handle:
        xml_text = handle.read()
    with open(sync.ADDON_XML, 'w', encoding='utf-8') as handle:
        handle.write(sync.replace_addon_version(xml_text, version))


def validate_patch_tree(run):
    sync.validate_nexus_compatibility_in_worktree()
    sync.validate(run)


def write_patch_validation_output(validated):
    output_path = os.environ.get('GITHUB_OUTPUT')
    if validated is None:
        print('no patch release is needed')
        if output_path:
            with open(output_path, 'a', encoding='utf-8') as output:
                output.write('count=0\n')
        return
    payload = json.dumps(validated._asdict(), separators=(',', ':'))
    print('validated patch release: %s' % payload)
    if output_path:
        with open(output_path, 'a', encoding='utf-8') as output:
            output.write('count=1\n')
            output.write('patch=%s\n' % payload)


def validate_patch_release(run=default_runner, branch=BRANCH):
    """Validate the patch tree in a read-only job and report the exact tree to publish."""
    sync.ensure_ready(run, branch)
    sync.run_checked(run, ('git', 'fetch', 'origin', '+refs/tags/*:refs/tags/*'))
    plan = plan_patch_release(run)
    if plan is None:
        write_patch_validation_output(None)
        return False
    print('patch release plan: %s %s (%s)' % (plan.action, plan.version, plan.tag))
    head = head_commit(run)
    if plan.action == 'bump':
        write_patch_version(plan.version)
        sync.run_checked(run, ('git', 'add', '--', sync.ADDON_XML))
    tree = write_tree(run)
    validate_patch_tree(run)
    validated = ValidatedPatchRelease(plan.action, plan.base_version, plan.version, plan.tag,
                                      plan.previous_tag, head, tree)
    write_patch_validation_output(validated)
    return True


def parse_validated_patch_release(payload):
    try:
        raw = json.loads(payload)
    except json.JSONDecodeError as exc:
        raise sync.SyncError('validated patch release data is invalid') from exc
    fields = ('action', 'base_version', 'version', 'tag', 'previous_tag', 'head', 'tree')
    if not isinstance(raw, dict) or set(raw) != set(fields):
        raise sync.SyncError('validated patch release data contains an incomplete entry')
    values = {name: raw[name] for name in fields}
    if any(not isinstance(value, str) or not value for value in values.values()):
        raise sync.SyncError('validated patch release data contains an incomplete entry')
    if values['action'] not in {'bump', 'publish-current'}:
        raise sync.SyncError('validated patch release action is invalid')
    if not HEX40_RE.match(values['head']) or not HEX40_RE.match(values['tree']):
        raise sync.SyncError('validated patch release commit or tree is invalid')
    for name in ('base_version', 'version', 'tag', 'previous_tag'):
        if any(character.isspace() for character in values[name]):
            raise sync.SyncError('validated patch release %s is invalid' % name)
    return ValidatedPatchRelease(**values)


def publish_validated_patch_release(validated_payload, run=default_runner, fork_repo=FORK_REPO,
                                    upstream_repo=UPSTREAM_REPO, branch=BRANCH):
    """Push the exact validated patch tag without executing untrusted validation code."""
    validated = parse_validated_patch_release(validated_payload)
    sync.ensure_ready(run, branch)
    sync.run_checked(run, ('git', 'fetch', 'origin', '+refs/tags/*:refs/tags/*'))
    head = head_commit(run)
    if sync.local_tag_commit(run, validated.tag) == head:
        # A retry after the atomic push has nothing left to publish: the pushed annotated tag already started
        # the binary build. Verify that the commit has the validated tree before accepting that state.
        if write_tree(run) != validated.tree:
            raise sync.SyncError('pushed patch tag does not match the validated tree; manual review is required')
        print('%s is already pushed; the tag build owns binary packaging and release creation' % validated.tag)
        return True
    if head != validated.head:
        raise sync.SyncError('main changed between patch validation and publication; manual rerun required')
    current_plan = plan_patch_release(run)
    if current_plan != validated.plan:
        raise sync.SyncError('the patch release plan changed after validation; manual rerun required')

    if validated.action == 'bump':
        write_patch_version(validated.version)
        sync.run_checked(run, ('git', 'add', '--', sync.ADDON_XML))
    if write_tree(run) != validated.tree:
        raise sync.SyncError('recreated patch tree does not match the validated tree')

    notes = patch_release_notes(run, validated.plan, fork_repo, upstream_repo)
    with tempfile.NamedTemporaryFile('w', encoding='utf-8', delete=False) as notes_file:
        notes_file.write(notes)
        notes_path = notes_file.name
    try:
        if validated.action == 'bump':
            sync.run_checked(run, ('git', 'commit', '-m', 'Release patch %s' % validated.version,
                                   '-m', 'Patch-Base: %s' % validated.base_version))
            sync.run_checked(run, ('git', 'tag', '-a', '--cleanup=verbatim', validated.tag, '-F', notes_path))
            sync.run_checked(run, ('git', 'push', '--atomic', 'origin', 'HEAD:refs/heads/%s' % branch,
                                   'refs/tags/%s:refs/tags/%s' % (validated.tag, validated.tag)))
        elif not sync.local_tag_commit(run, validated.tag):
            sync.run_checked(run, ('git', 'tag', '-a', '--cleanup=verbatim', validated.tag, '-F', notes_path))
            sync.run_checked(run, ('git', 'push', 'origin',
                                   'refs/tags/%s:refs/tags/%s' % (validated.tag, validated.tag)))
    finally:
        os.unlink(notes_path)
    print('pushed %s; the tag build now owns binary packaging and release creation' % validated.tag)
    return True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--fork-repo', default=FORK_REPO)
    parser.add_argument('--upstream-repo', default=UPSTREAM_REPO)
    parser.add_argument('--branch', default=BRANCH)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--validate-only', action='store_true',
                      help='validate in a read-only job and report the exact patch tree')
    mode.add_argument('--publish-validated',
                      help='JSON metadata from --validate-only to publish without executing validation code')
    args = parser.parse_args(argv)
    try:
        if args.validate_only:
            validate_patch_release(branch=args.branch)
        else:
            publish_validated_patch_release(args.publish_validated, fork_repo=args.fork_repo,
                                            upstream_repo=args.upstream_repo, branch=args.branch)
    except sync.SyncError as exc:
        print('error: %s' % exc, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
