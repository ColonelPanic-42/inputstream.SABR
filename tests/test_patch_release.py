import importlib.util
import json
import os
import subprocess

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location('patch_release', os.path.join(ROOT, 'scripts', 'patch_release.py'))
patch = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(patch)
sync = patch.sync


def completed(stdout='', returncode=0, stderr=''):
    return subprocess.CompletedProcess((), returncode, stdout=stdout, stderr=stderr)


def write_addon_xml(path, version):
    addon_dir = path / 'inputstream.sabr'
    addon_dir.mkdir(exist_ok=True)
    addon_xml = addon_dir / 'addon.xml.in'
    addon_xml.write_text('<addon\n  id="inputstream.sabr"\n  version="%s"\n  name="InputStream SABR">\n'
                         '  <extension library_@PLATFORM@="@LIBRARY_FILENAME@"/>\n'
                         '</addon>\n' % version, encoding='utf-8')
    return addon_xml


def validated_payload(plan, head='a' * 40, tree='b' * 40):
    return json.dumps(patch.ValidatedPatchRelease(plan.action, plan.base_version, plan.version, plan.tag,
                                                  plan.previous_tag, head, tree)._asdict(),
                      separators=(',', ':'))


def test_patch_version_parsing_and_tag_encoding_boundaries():
    assert patch.split_patch_version('21.1.1') == ('21.1.1', 0)
    assert patch.split_patch_version('21.1.1+cp12') == ('21.1.1', 12)
    assert patch.patched_version('21.1.1', 1) == '21.1.1+cp1'
    assert patch.tag_for_version('21.1.1~beta1+cp1') == 'v21.1.1-beta1+cp1'
    assert patch.previous_patch_tag('21.1.1', 1) == 'v21.1.1'
    assert patch.previous_patch_tag('21.1.1', 3) == 'v21.1.1+cp2'
    with pytest.raises(sync.SyncError, match='malformed patch suffix'):
        patch.split_patch_version('21.1.1+cp0')
    with pytest.raises(sync.SyncError, match='malformed patch suffix'):
        patch.split_patch_version('21.1.1+cp1+cp2')
    with pytest.raises(sync.SyncError, match='start at 1'):
        patch.patched_version('21.1.1', 0)


def configure_plan(monkeypatch, version, head, tags, has_changes=True):
    monkeypatch.setattr(sync, 'addon_version_in_worktree', lambda: version)
    monkeypatch.setattr(sync, 'local_tag_commit', lambda run, tag: tags.get(tag, ''))
    monkeypatch.setattr(patch, 'head_commit', lambda run: head)
    monkeypatch.setattr(patch, 'has_patch_release_changes', lambda run, tag: has_changes)


def test_plan_bumps_to_cp1_after_user_commits_on_an_upstream_release(monkeypatch):
    configure_plan(monkeypatch, '21.1.1', 'new-head', {'v21.1.1': 'base-head'})

    plan = patch.plan_patch_release(lambda *args: completed())

    assert plan == patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')


def test_plan_increments_an_existing_patch_after_further_user_commits(monkeypatch):
    configure_plan(monkeypatch, '21.1.1+cp1', 'new-head', {'v21.1.1+cp1': 'patch-head'})

    plan = patch.plan_patch_release(lambda *args: completed())

    assert plan == patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp2', 'v21.1.1+cp2', 'v21.1.1+cp1')


def test_plan_recovers_an_untagged_patch_version_without_incrementing(monkeypatch):
    configure_plan(monkeypatch, '21.1.1+cp3', 'batched-head', {})

    plan = patch.plan_patch_release(lambda *args: completed())

    assert plan == patch.PatchReleasePlan('publish-current', '21.1.1', '21.1.1+cp3',
                                          'v21.1.1+cp3', 'v21.1.1+cp2')


def test_plan_skips_a_tagged_patch_head_and_a_missing_upstream_base(monkeypatch):
    configure_plan(monkeypatch, '21.1.1+cp1', 'patch-head', {'v21.1.1+cp1': 'patch-head'})
    assert patch.plan_patch_release(lambda *args: completed()) is None

    configure_plan(monkeypatch, '21.1.1', 'new-head', {})
    assert patch.plan_patch_release(lambda *args: completed()) is None  # upstream synchronization owns that tag


@pytest.mark.parametrize(('paths', 'expected'), [
    ('docs/FORK.md\nscripts/patch_release.py\ntests/test_patch_release.py\n', False),
    ('src/player/Downloader.cpp\n', True),
    ('inputstream.sabr/resources/ejs/core.min.js\n', True),
    ('cmake/QuickJS.cmake\n', True),
    ('depends/windows/zlib/01-zlib.patch\n', True),
    ('CMakeLists.txt\n', True),
])
def test_patch_release_change_detection_only_counts_packaged_addon_inputs(paths, expected):
    commands = []

    def runner(args, cwd=None):
        commands.append(tuple(args))
        return completed(stdout=paths)

    assert patch.has_patch_release_changes(runner, 'v21.1.1') is expected
    assert commands == [('git', 'diff', '--name-only', 'v21.1.1..HEAD')]


def test_plan_skips_automation_only_commits_after_a_release(monkeypatch):
    boundaries = []
    configure_plan(monkeypatch, '21.1.1', 'new-head', {'v21.1.1': 'base-head'})
    monkeypatch.setattr(patch, 'has_patch_release_changes',
                        lambda run, tag: boundaries.append(tag) or False)

    assert patch.plan_patch_release(lambda *args: completed()) is None
    assert boundaries == ['v21.1.1']


def test_plan_compares_automation_only_commits_against_the_latest_patch_tag(monkeypatch):
    boundaries = []
    configure_plan(monkeypatch, '21.1.1+cp1', 'new-head', {'v21.1.1+cp1': 'patch-head'})
    monkeypatch.setattr(patch, 'has_patch_release_changes',
                        lambda run, tag: boundaries.append(tag) or False)

    assert patch.plan_patch_release(lambda *args: completed()) is None
    assert boundaries == ['v21.1.1+cp1']


def test_patch_release_notes_combine_generated_prs_and_upstream_notes():
    commands = {
        ('gh', 'api', 'repos/fork/repo/releases/generate-notes',
         '-f', 'tag_name=v21.1.1+cp1', '-f', 'previous_tag_name=v21.1.1'):
        completed(stdout=json.dumps({'body': '## What\'s Changed\n\n* Fix playback by @user'})),
        ('gh', 'release', 'view', 'v21.1.1', '--repo', 'upstream/repo', '--json', 'body'):
        completed(stdout=json.dumps({'body': 'Upstream release notes'})),
    }

    def runner(args, cwd):
        assert cwd is None
        return commands[tuple(args)]

    plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    notes = patch.patch_release_notes(runner, plan, 'fork/repo', 'upstream/repo')

    assert notes.startswith('Patch release `21.1.1+cp1`')
    assert notes.index('## Fork patch `+cp1`') < notes.index('* Fix playback by @user')
    assert notes.index('* Fix playback by @user') < notes.index('## Upstream `v21.1.1`')
    assert notes.endswith('Upstream release notes')


def test_patch_release_notes_reject_malformed_github_payloads():
    def generated_bad(args, cwd):
        return completed(stdout='{}')

    plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    with pytest.raises(sync.SyncError, match='generated release notes'):
        patch.patch_release_notes(generated_bad, plan, 'fork/repo', 'upstream/repo')

    def upstream_bad(args, cwd):
        if args[1] == 'api':
            return completed(stdout=json.dumps({'body': 'notes'}))
        return completed(stdout=json.dumps({'body': 12}))

    with pytest.raises(sync.SyncError, match='upstream release notes'):
        patch.patch_release_notes(upstream_bad, plan, 'fork/repo', 'upstream/repo')


def test_validate_hides_github_output_from_untrusted_validation(monkeypatch):
    monkeypatch.setenv('GITHUB_OUTPUT', '/tmp/github-output')
    visible = []

    def runner(args, cwd):
        visible.append('GITHUB_OUTPUT' not in os.environ)
        return completed()

    sync.validate(runner)

    assert visible
    assert all(visible)
    assert os.environ['GITHUB_OUTPUT'] == '/tmp/github-output'


def test_validate_patch_release_reports_the_exact_version_bump_tree(tmp_path, monkeypatch):
    addon_xml = write_addon_xml(tmp_path, '21.1.1')
    output_path = tmp_path / 'github-output'
    monkeypatch.setenv('GITHUB_OUTPUT', str(output_path))
    monkeypatch.chdir(tmp_path)
    plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    events = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda run, branch: events.append('ready'))
    monkeypatch.setattr(patch, 'plan_patch_release', lambda run: plan)
    monkeypatch.setattr(patch, 'validate_patch_tree', lambda run: events.append('validate'))
    monkeypatch.setattr(patch, 'head_commit', lambda run: 'a' * 40)
    calls = []

    def runner(args, cwd):
        calls.append(tuple(args))
        if tuple(args) == ('git', 'write-tree'):
            return completed(stdout='b' * 40 + '\n')
        return completed()

    assert patch.validate_patch_release(runner) is True

    assert 'version="21.1.1+cp1"' in addon_xml.read_text(encoding='utf-8')
    assert 'library_@PLATFORM@' in addon_xml.read_text(encoding='utf-8')
    assert events == ['ready', 'validate']
    assert ('git', 'add', '--', sync.ADDON_XML) in calls
    output = output_path.read_text(encoding='utf-8')
    assert 'count=1\n' in output
    payload_line = next(line for line in output.splitlines() if line.startswith('patch='))
    validated = patch.parse_validated_patch_release(payload_line[len('patch='):])
    assert validated.plan == plan
    assert validated.head == 'a' * 40
    assert validated.tree == 'b' * 40


def test_validate_patch_release_is_idempotent_for_an_already_tagged_head(tmp_path, monkeypatch):
    output_path = tmp_path / 'github-output'
    monkeypatch.setenv('GITHUB_OUTPUT', str(output_path))
    monkeypatch.setattr(sync, 'ensure_ready', lambda run, branch: None)
    monkeypatch.setattr(patch, 'plan_patch_release', lambda run: None)
    calls = []

    def runner(args, cwd):
        calls.append(tuple(args))
        return completed()

    assert patch.validate_patch_release(runner) is False
    assert calls == [('git', 'fetch', 'origin', '+refs/tags/*:refs/tags/*')]
    assert output_path.read_text(encoding='utf-8') == 'count=0\n'


def test_parse_validated_patch_release_rejects_incomplete_or_unsafe_entries():
    plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    valid = json.loads(validated_payload(plan))
    assert patch.parse_validated_patch_release(json.dumps(valid)).plan == plan

    for mutation in (
        lambda item: item.pop('tree'),
        lambda item: item.update(action='execute'),
        lambda item: item.update(head='z' * 40),
        lambda item: item.update(tag='bad tag'),
    ):
        broken = dict(valid)
        mutation(broken)
        with pytest.raises(sync.SyncError, match='validated patch release'):
            patch.parse_validated_patch_release(json.dumps(broken))


def test_publish_validated_patch_recreates_tree_then_commits_tags_and_pushes(tmp_path, monkeypatch):
    addon_xml = write_addon_xml(tmp_path, '21.1.1')
    monkeypatch.chdir(tmp_path)
    plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    payload = validated_payload(plan)
    events = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda run, branch: events.append('ready'))
    monkeypatch.setattr(patch, 'plan_patch_release', lambda run: plan)
    monkeypatch.setattr(patch, 'head_commit', lambda run: 'a' * 40)
    monkeypatch.setattr(patch, 'write_tree', lambda run: 'b' * 40)
    monkeypatch.setattr(patch, 'validate_patch_tree',
                        lambda run: pytest.fail('write-capable publication must not execute validation'))
    monkeypatch.setattr(patch, 'patch_release_notes', lambda run, plan, fork, upstream: 'notes')
    calls = []

    def runner(args, cwd):
        calls.append(tuple(args))
        return completed()

    assert patch.publish_validated_patch_release(payload, runner, 'fork/repo', 'upstream/repo') is True

    assert 'version="21.1.1+cp1"' in addon_xml.read_text(encoding='utf-8')
    assert events == ['ready']
    command_names = [call[:2] for call in calls]
    assert ('git', 'fetch') in command_names
    assert ('git', 'commit') in command_names
    assert ('git', 'tag') in command_names
    assert any(call[:4] == ('git', 'tag', '-a', '--cleanup=verbatim') for call in calls)
    push_index = next(index for index, call in enumerate(calls) if call[:2] == ('git', 'push'))
    assert '--atomic' in calls[push_index]
    assert 'HEAD:refs/heads/main' in calls[push_index]
    assert 'refs/tags/v21.1.1+cp1:refs/tags/v21.1.1+cp1' in calls[push_index]


def test_publish_validated_patch_accepts_a_completed_pushed_tag_retry(tmp_path, monkeypatch):
    write_addon_xml(tmp_path, '21.1.1+cp1')
    monkeypatch.chdir(tmp_path)
    original_plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    payload = validated_payload(original_plan, head='c' * 40, tree='b' * 40)
    monkeypatch.setattr(sync, 'ensure_ready', lambda run, branch: None)
    monkeypatch.setattr(patch, 'head_commit', lambda run: 'c' * 40)
    monkeypatch.setattr(sync, 'local_tag_commit', lambda run, tag: 'c' * 40)
    monkeypatch.setattr(patch, 'write_tree', lambda run: 'b' * 40)
    monkeypatch.setattr(patch, 'plan_patch_release',
                        lambda *_: pytest.fail('a pushed-tag retry must not compare the pre-push plan'))
    monkeypatch.setattr(patch, 'patch_release_notes',
                        lambda *_: pytest.fail('a pushed-tag retry must not recreate its notes'))
    calls = []

    def runner(args, cwd):
        calls.append(tuple(args))
        return completed()

    assert patch.publish_validated_patch_release(payload, runner, 'fork/repo', 'upstream/repo') is True

    assert calls == [('git', 'fetch', 'origin', '+refs/tags/*:refs/tags/*')]


def test_publish_validated_patch_rejects_a_tree_or_head_mismatch(tmp_path, monkeypatch):
    write_addon_xml(tmp_path, '21.1.1')
    monkeypatch.chdir(tmp_path)
    plan = patch.PatchReleasePlan('bump', '21.1.1', '21.1.1+cp1', 'v21.1.1+cp1', 'v21.1.1')
    monkeypatch.setattr(sync, 'ensure_ready', lambda run, branch: None)
    monkeypatch.setattr(patch, 'plan_patch_release', lambda run: plan)
    monkeypatch.setattr(patch, 'head_commit', lambda run: 'c' * 40)

    with pytest.raises(sync.SyncError, match='changed between patch validation'):
        patch.publish_validated_patch_release(validated_payload(plan), lambda *args: completed())

    monkeypatch.setattr(patch, 'head_commit', lambda run: 'a' * 40)
    monkeypatch.setattr(patch, 'write_tree', lambda run: 'd' * 40)
    with pytest.raises(sync.SyncError, match='does not match the validated tree'):
        patch.publish_validated_patch_release(validated_payload(plan), lambda *args: completed())


def test_patch_workflow_separates_read_only_validation_from_token_publication():
    with open(os.path.join(ROOT, '.github', 'workflows', 'patch-release.yml'), encoding='utf-8') as handle:
        workflow = handle.read()

    assert 'branches: [main]' in workflow
    assert 'workflow_dispatch:' in workflow
    assert 'group: patch-release' in workflow
    assert 'cancel-in-progress: false' in workflow
    validate_job = workflow.split('  validate:', 1)[1].split('  publish:', 1)[0]
    publish_job = workflow.split('  publish:', 1)[1]
    assert 'contents: read' in validate_job
    assert 'persist-credentials: false' in validate_job
    assert 'contents: write' in publish_job
    assert '--validate-only' in validate_job
    assert '--publish-validated' in publish_job
    assert 'libgtest-dev' not in publish_job
    assert 'secrets.UPSTREAM_SYNC_TOKEN' in publish_job
    assert 'secrets.GITHUB_TOKEN' not in publish_job


def test_build_workflow_uses_least_privilege_and_annotated_tag_notes():
    with open(os.path.join(ROOT, '.github', 'workflows', 'build.yml'), encoding='utf-8') as handle:
        workflow = handle.read()

    assert 'permissions:\n  contents: read' in workflow
    assert '--notes-from-tag' in workflow
    assert '--repo ' not in workflow
    assert '--generate-notes' not in workflow

