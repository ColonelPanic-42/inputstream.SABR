import importlib.util
import json
import os
import subprocess
import xml.etree.ElementTree as ET

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location('sync_upstream_release',
                                               os.path.join(ROOT, 'scripts', 'sync_upstream_release.py'))
sync = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sync)


@pytest.fixture(autouse=True)
def git_identity(monkeypatch):
    monkeypatch.setenv('GIT_AUTHOR_NAME', 'Test')
    monkeypatch.setenv('GIT_AUTHOR_EMAIL', 'test@example.invalid')
    monkeypatch.setenv('GIT_COMMITTER_NAME', 'Test')
    monkeypatch.setenv('GIT_COMMITTER_EMAIL', 'test@example.invalid')


def completed(args, returncode=0, stdout='', stderr=''):
    return subprocess.CompletedProcess(args, returncode, stdout=stdout, stderr=stderr)


def release(tag, published_at='2026-01-01T00:00:00Z', **overrides):
    return sync.Release(tag=tag,
                        title=overrides.pop('title', tag),
                        body=overrides.pop('body', ''),
                        prerelease=overrides.pop('prerelease', False),
                        published_at=sync.parse_time(published_at),
                        **overrides)


def runner_for(responses=None):
    responses = responses or {}
    calls = []

    def run(args, cwd=None):
        key = tuple(args)
        calls.append((key, cwd))
        return responses.get(key, completed(args))

    run.calls = calls
    return run


def init_repo(path, branch='main'):
    subprocess.run(('git', 'init', '-q', '-b', branch), cwd=path, check=True, capture_output=True)

    def git(*args, check=True):
        result = subprocess.run(('git', '-c', 'user.email=test@example.invalid', '-c', 'user.name=Test') + args,
                                cwd=path, text=True, capture_output=True)
        if check and result.returncode:
            raise AssertionError('git %s failed: %s' % (args, result.stderr))
        return result

    return git


def test_parse_releases_filters_drafts_and_sorts_oldest_first():
    payload = [
        {'tag_name': 'v2', 'name': '', 'body': None, 'prerelease': True,
         'draft': False, 'published_at': '2026-01-02T00:00:00Z'},
        {'tag_name': 'draft', 'name': 'draft', 'body': '', 'prerelease': False,
         'draft': True, 'published_at': '2026-01-03T00:00:00Z'},
        {'tag_name': 'v1', 'name': 'One', 'body': 'notes', 'prerelease': False,
         'draft': False, 'published_at': '2026-01-01T00:00:00Z'},
    ]

    releases = sync.parse_releases(payload)

    assert [item.tag for item in releases] == ['v1', 'v2']
    assert releases[1].title == 'v2'
    assert releases[1].body == ''
    assert releases[1].prerelease is True


def test_parse_releases_rejects_invalid_upstream_entry():
    with pytest.raises(sync.SyncError, match='invalid entry'):
        sync.parse_releases([{'tag_name': 'v1', 'draft': False, 'published_at': 'not-a-date'}])


def test_newest_ancestor_uses_release_order_not_first_match():
    releases = [release('v1'), release('v2', '2026-01-02T00:00:00Z'), release('v3', '2026-01-03T00:00:00Z')]

    baseline = sync.newest_ancestor(releases, lambda item: item.tag in {'v1', 'v2'})

    assert baseline.tag == 'v2'
    assert [item.tag for item in sync.releases_from_baseline(releases, baseline)] == ['v2', 'v3']


def test_addon_metadata_requires_xml_attributes():
    xml = '<addon id="inputstream.sabr" version="21.1.1"/>'

    assert sync.addon_metadata(xml) == ('inputstream.sabr', '21.1.1')
    assert sync.addon_version('<addon/>') == ''


def test_addon_metadata_accepts_template_placeholders_that_are_not_xml_names():
    with open(os.path.join(ROOT, 'inputstream.sabr', 'addon.xml.in'), encoding='utf-8') as handle:
        template = handle.read()

    assert 'library_@PLATFORM@' in template
    parsable_template = template.replace('library_@PLATFORM@', 'library')
    root = ET.fromstring(parsable_template)
    assert sync.addon_metadata(template) == (root.get('id'), root.get('version'))


def test_run_checked_includes_command_and_error_detail():
    def failing(args, cwd=None):
        return completed(args, 2, stderr='denied')

    with pytest.raises(sync.SyncError, match='git push.*denied'):
        sync.run_checked(failing, ('git', 'push'))


def test_validate_nexus_compatibility_accepts_kodi_20_workflow():
    with open(os.path.join(ROOT, '.github', 'workflows', 'build.yml'), encoding='utf-8') as handle:
        sync.validate_nexus_compatibility(handle.read())


@pytest.mark.parametrize('workflow,message', [
    ('env:\n  OTHER: value\n', 'does not declare KODI_REF'),
    ('env:\n  KODI_REF: 21.3-Omega\n  X: -DCMAKE_POLICY_VERSION_MINIMUM=3.5\n', 'does not target Kodi 20'),
    ('env:\n  KODI_REF: 20.5-Nexus\n', 'CMake compatibility flag'),
])
def test_validate_nexus_compatibility_rejects_non_nexus_workflow(workflow, message):
    with pytest.raises(sync.SyncError, match=message):
        sync.validate_nexus_compatibility(workflow)


def test_replace_addon_version_preserves_template_formatting():
    xml_text = ('<?xml version="1.0"?>\n<addon\n  id="inputstream.sabr"\n  version="21.1.1"\n'
                '  name="InputStream SABR">\n  <extension library_@PLATFORM@="@LIBRARY_FILENAME@"/>\n</addon>\n')

    replaced = sync.replace_addon_version(xml_text, '21.1.1+cp1')

    assert replaced == xml_text.replace('21.1.1', '21.1.1+cp1', 1)
    assert 'library_@PLATFORM@' in replaced
    with pytest.raises(sync.SyncError, match='root version'):
        sync.replace_addon_version('<addon id="inputstream.sabr"/>', '21.1.1+cp1')


def test_upstream_tag_message_includes_upstream_notes_when_available():
    assert sync.upstream_tag_message('v21.1.1') == 'Nexus backport of upstream v21.1.1'

    message = sync.upstream_tag_message('v21.1.1', '\n## What changed\n\n* upstream fix\n')

    assert message == ('Nexus backport of upstream v21.1.1\n\n## Upstream release notes\n\n'
                       '## What changed\n\n* upstream fix')


def test_upstream_controlled_changes_scopes_diff_to_fork_owned_paths():
    diff = ('git', 'diff', '--name-only', 'base', 'upstream-commit', '--') + sync.FORK_CONTROLLED_PATHS
    run = runner_for({
        ('git', 'merge-base', 'HEAD', 'upstream-commit'): completed('merge-base', stdout='base\n'),
        diff: completed('diff', stdout='.github/workflows/build.yml\n.github/platforms.json\n'),
    })

    assert sync.upstream_controlled_changes(run, 'upstream-commit') == [
        '.github/platforms.json', '.github/workflows/build.yml']
    assert [call[0] for call in run.calls] == [('git', 'merge-base', 'HEAD', 'upstream-commit'), diff]


def test_upstream_tag_message_lists_fork_owned_changes_for_review():
    message = sync.upstream_tag_message('v21.1.1', controlled_paths=['.github/workflows/build.yml'])

    assert '## Fork-owned upstream files changed' in message
    assert 'review the upstream changes for manual backports' in message
    assert '- `.github/workflows/build.yml`' in message


def test_report_upstream_controlled_changes_warns_without_failing(capsys, monkeypatch):
    monkeypatch.delenv('GITHUB_ACTIONS', raising=False)
    sync.report_upstream_controlled_changes(release('v1'), ['.github/platforms.json'])

    assert 'warning: upstream changed fork-owned files in v1' in capsys.readouterr().out


def test_report_upstream_controlled_changes_uses_github_actions_warning(capsys, monkeypatch):
    monkeypatch.setenv('GITHUB_ACTIONS', 'true')
    sync.report_upstream_controlled_changes(release('v1'), ['.github/platforms.json'])

    assert '::warning::upstream changed fork-owned files in v1' in capsys.readouterr().out


def test_build_release_uses_curated_annotated_tag_notes():
    with open(os.path.join(ROOT, '.github', 'workflows', 'build.yml'), encoding='utf-8') as handle:
        workflow = handle.read()

    assert '--notes-from-tag' in workflow
    assert '--repo ' not in workflow
    assert '--generate-notes' not in workflow


def test_prepare_merge_lets_upstream_win_only_the_addon_version(monkeypatch, tmp_path):
    repo = tmp_path / 'repo'
    repo.mkdir()
    git = init_repo(repo)

    def write_addon(version, depends, extra=''):
        (repo / 'inputstream.sabr').mkdir(exist_ok=True)
        (repo / 'inputstream.sabr' / 'addon.xml.in').write_text(
            '<addon\n  id="inputstream.sabr"\n  version="%s"\n  name="InputStream SABR">\n'
            '  <requires>%s</requires>\n'
            '%s'
            '</addon>\n' % (version, depends, extra), encoding='utf-8')

    write_addon('21.1.1', '@ADDON_DEPENDS@')
    git('add', 'inputstream.sabr/addon.xml.in')
    git('commit', '-qm', 'base upstream')
    git('checkout', '-q', '-b', 'upstream')
    write_addon('21.1.2', '@ADDON_DEPENDS@')
    git('commit', '-qam', 'upstream release')
    upstream_commit = git('rev-parse', 'HEAD').stdout.strip()
    git('checkout', '-q', 'main')
    write_addon('21.1.1+cp1', '@ADDON_DEPENDS@', '  <!-- fork compatibility change -->\n')
    git('commit', '-qam', 'fork patch release')

    def run(args, cwd=None):
        return subprocess.run(args, cwd=cwd or repo, text=True, capture_output=True, check=False)

    monkeypatch.chdir(repo)
    sync.prepare_merge(run, release('v21.1.2'), upstream_commit)

    merged = (repo / 'inputstream.sabr' / 'addon.xml.in').read_text(encoding='utf-8')
    assert 'version="21.1.2"' in merged
    assert 'fork compatibility change' in merged
    assert '<<<<<<<' not in merged
    assert sync.conflicted_paths(run) == []


def test_merge_conflict_aborts_without_commit_or_validation(monkeypatch):
    merge = ('git', 'merge', '--no-ff', '--no-commit', 'upstream-commit')
    run = runner_for({
        merge: completed('merge', 1, stderr='conflict'),
        ('git', 'diff', '--name-only', '--diff-filter=U'): completed('diff', stdout='content.txt\n'),
    })
    monkeypatch.setattr(sync, 'validate_release_state',
                        lambda *_: pytest.fail('validation must not run after a conflict'))

    with pytest.raises(sync.SyncError, match='did not merge cleanly'):
        sync.merge_release(run, release('v1'), 'upstream-commit')

    commands = [call[0] for call in run.calls]
    assert ('git', 'merge', '--abort') in commands
    assert not any(command[:2] == ('git', 'commit') for command in commands)


def test_controlled_conflict_is_not_reported_or_normalized_when_real_conflict_aborts(monkeypatch):
    run = runner_for({
        ('git', 'merge', '--no-ff', '--no-commit', 'upstream-commit'): completed('merge', 1, stderr='conflict'),
        ('git', 'diff', '--name-only', '--diff-filter=U'): completed(
            'diff', stdout='content.txt\n.github/workflows/build.yml\n'),
    })
    normalized = []
    monkeypatch.setattr(sync, 'normalize_fork_controlled_paths', lambda *_: normalized.append(True))

    with pytest.raises(sync.SyncError) as error:
        sync.prepare_merge(run, release('v1'), 'upstream-commit')

    assert 'content.txt' in str(error.value)
    assert '.github/workflows/build.yml' not in str(error.value)
    assert normalized == []
    assert ('git', 'merge', '--abort') in [call[0] for call in run.calls]


def test_validation_failure_aborts_merge_before_commit(monkeypatch):
    run = runner_for({
        ('git', 'merge-base', 'HEAD', 'upstream-commit'): completed('merge-base', stdout='base\n'),
    })

    def fail_validation(*_):
        raise sync.SyncError('tests failed')

    monkeypatch.setattr(sync, 'validate_release_state', fail_validation)
    monkeypatch.setattr(sync, 'normalize_fork_controlled_paths', lambda *_: None)

    with pytest.raises(sync.SyncError, match='tests failed'):
        sync.merge_release(run, release('v1'), 'upstream-commit')

    commands = [call[0] for call in run.calls]
    assert commands == [
        ('git', 'merge-base', 'HEAD', 'upstream-commit'),
        ('git', 'diff', '--name-only', 'base', 'upstream-commit', '--') + sync.FORK_CONTROLLED_PATHS,
        ('git', 'merge', '--no-ff', '--no-commit', 'upstream-commit'),
        ('git', 'diff', '--name-only', '--diff-filter=U'),
        ('git', 'diff', '--name-only', '--diff-filter=U'),
        ('git', 'merge', '--abort'),
    ]


def test_successful_merge_commits_after_validation(monkeypatch):
    run = runner_for()
    events = []
    monkeypatch.setattr(sync, 'validate_release_state', lambda *_: events.append('validate'))
    monkeypatch.setattr(sync, 'normalize_fork_controlled_paths', lambda *_: None)

    sync.merge_release(run, release('v1'), 'upstream-commit')

    assert events == ['validate']
    assert run.calls[-1][0] == (
        'git', 'commit', '--allow-empty', '-m', 'Backport upstream release v1\n\nUpstream-Commit: upstream-commit')


def test_tag_and_push_replaces_stale_local_upstream_tag_and_pushes_atomically():
    run = runner_for({
        ('git', 'rev-parse', 'HEAD'): completed('revparse', stdout='head\n'),
        ('git', 'rev-parse', '--verify', 'refs/tags/v1^{commit}'): completed('tag', stdout='stale\n'),
    })

    sync.tag_and_push(run, 'v1', 'main', push_branch=True)

    commands = [call[0] for call in run.calls]
    assert ('git', 'tag', '-d', 'v1') in commands
    assert ('git', 'tag', '-a', '--cleanup=verbatim', 'v1', '-m', 'Nexus backport of upstream v1') in commands
    assert ('git', 'push', '--atomic', 'origin', 'HEAD:refs/heads/main',
            'refs/tags/v1:refs/tags/v1') in commands


def test_bootstrap_tag_push_does_not_push_the_branch():
    run = runner_for({('git', 'rev-parse', 'HEAD'): completed('revparse', stdout='head\n')})

    sync.tag_and_push(run, 'v1', 'main', push_branch=False)

    assert run.calls[-1][0] == ('git', 'push', 'origin', 'refs/tags/v1:refs/tags/v1')


def test_upstream_tags_fetch_disables_tag_autofollowing_and_uses_main():
    run = runner_for({('git', 'remote', 'get-url', 'upstream'): completed('remote', 128)})

    sync.ensure_upstream_tags(run, 'https://example.invalid/upstream.git')

    assert ('git', 'fetch', '--no-tags', 'upstream', '+refs/tags/*:refs/upstream-tags/*',
            '+refs/heads/main:refs/upstream-main') in [call[0] for call in run.calls]


def test_validate_release_state_compares_the_merged_worktree_not_head(monkeypatch, tmp_path):
    addon_dir = tmp_path / 'inputstream.sabr'
    addon_dir.mkdir()
    (addon_dir / 'addon.xml.in').write_text('<addon version="21.2.0"/>', encoding='utf-8')
    monkeypatch.chdir(tmp_path)
    validated = []

    def run(args, cwd=None):
        if args[0:2] == ('git', 'show'):
            return completed(args, stdout='<addon version="21.2.0"/>')
        return completed(args)

    monkeypatch.setattr(sync, 'validate', lambda *_: validated.append(True))
    monkeypatch.setattr(sync, 'validate_nexus_compatibility_in_worktree', lambda: None)
    sync.validate_release_state(run, 'upstream-commit')

    assert validated == [True]
    (addon_dir / 'addon.xml.in').write_text('<addon version="21.1.0"/>', encoding='utf-8')
    with pytest.raises(sync.SyncError, match='merged tree'):
        sync.validate_release_state(run, 'upstream-commit')


def test_mainline_selection_skips_later_old_line_releases(monkeypatch):
    releases = [release('v1'), release('v1-hotfix', '2026-01-02T00:00:00Z'),
                release('v2', '2026-01-03T00:00:00Z')]
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)

    def ancestors(_run, commit, ref='HEAD'):
        if ref == sync.UPSTREAM_MAIN_REF:
            return commit in {'v1', 'v2'}
        return (commit, ref) == ('v1', 'v2')

    monkeypatch.setattr(sync, 'is_ancestor', ancestors)

    selected = sync.mainline_releases_from_baseline(lambda args, cwd=None: completed(args), releases, releases[0])

    assert [item.tag for item in selected] == ['v1', 'v2']


def test_mainline_selection_skips_a_side_branch_prerelease(monkeypatch):
    beta = release('v22-beta', '2026-01-02T00:00:00Z', prerelease=True)
    releases = [release('v1'), beta, release('v2', '2026-01-03T00:00:00Z')]
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)

    def ancestors(_run, commit, ref='HEAD'):
        if ref == sync.UPSTREAM_MAIN_REF:
            return commit in {'v1', 'v2'}
        return (commit, ref) in {('v1', 'v22-beta'), ('v1', 'v2')}

    monkeypatch.setattr(sync, 'is_ancestor', ancestors)

    selected = sync.mainline_releases_from_baseline(lambda args, cwd=None: completed(args), releases, releases[0])

    assert [item.tag for item in selected] == ['v1', 'v2']


def test_existing_fork_tag_rejects_unbackported_upstream_history(monkeypatch):
    item = release('v1')
    monkeypatch.setattr(sync, 'local_tag_commit', lambda *_: 'tag-commit')
    monkeypatch.setattr(sync, 'is_ancestor', lambda _run, commit, ref='HEAD': True)
    monkeypatch.setattr(sync, 'addon_version_at', lambda *_: '21.1.1')

    with pytest.raises(sync.SyncError, match='unbackported upstream history'):
        sync.validate_existing_fork_tag(lambda args, cwd=None: completed(args), item, 'upstream-commit')


def test_existing_fork_tag_accepts_fork_only_backport_commit(monkeypatch):
    item = release('v1')
    validated = []
    run = runner_for({('git', 'show', '-s', '--format=%(trailers:key=Upstream-Commit,valueonly)', 'tag-commit'):
                      completed('show', stdout='upstream-commit\n')})

    def ancestors(_run, commit, ref='HEAD'):
        return (commit, ref) in {('tag-commit', 'origin/main'), ('upstream-commit', 'origin/main')}

    monkeypatch.setattr(sync, 'local_tag_commit', lambda *_: 'tag-commit')
    monkeypatch.setattr(sync, 'is_ancestor', ancestors)
    monkeypatch.setattr(sync, 'addon_version_at', lambda *_: '21.1.1')
    monkeypatch.setattr(sync, 'validate_nexus_compatibility_at', lambda *_: validated.append(True))

    sync.validate_existing_fork_tag(run, item, 'upstream-commit')

    assert validated == [True]


def test_prepare_merge_resolves_controlled_conflicts_and_removes_upstream_workflows(monkeypatch, tmp_path):
    repo = tmp_path / 'repo'
    workflow = repo / '.github' / 'workflows'
    toolchains = repo / '.github' / 'toolchains'
    platforms = repo / '.github' / 'platforms.json'
    scripts = repo / 'scripts'
    workflow.mkdir(parents=True)
    toolchains.mkdir(parents=True)
    scripts.mkdir(parents=True)
    (workflow / 'build.yml').write_text('base workflow\n', encoding='utf-8')
    (toolchains / 'android.cmake').write_text('base toolchain\n', encoding='utf-8')
    platforms.write_text('base platforms\n', encoding='utf-8')
    (scripts / 'sync_upstream_release.py').write_text('base sync\n', encoding='utf-8')
    (repo / 'content.txt').write_text('base\n', encoding='utf-8')
    git = init_repo(repo)
    git('add', 'content.txt', 'scripts/sync_upstream_release.py', '.github')
    git('commit', '-qm', 'base')
    git('checkout', '-q', '-b', 'upstream')
    (workflow / 'build.yml').write_text('upstream workflow\n', encoding='utf-8')
    (workflow / 'upstream-only.yml').write_text('upstream only\n', encoding='utf-8')
    (toolchains / 'android.cmake').write_text('upstream toolchain\n', encoding='utf-8')
    (toolchains / 'webos.cmake').write_text('upstream webOS toolchain\n', encoding='utf-8')
    platforms.write_text('upstream platforms\n', encoding='utf-8')
    (scripts / 'sync_upstream_release.py').write_text('upstream sync\n', encoding='utf-8')
    (repo / 'content.txt').write_text('upstream\n', encoding='utf-8')
    git('add', 'content.txt', 'scripts/sync_upstream_release.py', '.github')
    git('commit', '-qm', 'upstream changes')
    upstream_commit = git('rev-parse', 'HEAD').stdout.strip()
    git('checkout', '-q', 'main')
    (workflow / 'build.yml').write_text('fork workflow\n', encoding='utf-8')
    platforms.write_text('fork platforms\n', encoding='utf-8')
    git('add', '.github/workflows/build.yml', '.github/platforms.json')
    git('commit', '-qm', 'fork controls files')

    def run(args, cwd=None):
        return subprocess.run(args, cwd=cwd or repo, text=True, capture_output=True, check=False)

    monkeypatch.chdir(repo)
    sync.prepare_merge(run, release('v1'), upstream_commit)

    assert (workflow / 'build.yml').read_text(encoding='utf-8') == 'fork workflow\n'
    assert not (workflow / 'upstream-only.yml').exists()
    assert (toolchains / 'android.cmake').read_text(encoding='utf-8') == 'base toolchain\n'
    assert not (toolchains / 'webos.cmake').exists()
    assert platforms.read_text(encoding='utf-8') == 'fork platforms\n'
    assert (scripts / 'sync_upstream_release.py').read_text(encoding='utf-8') == 'base sync\n'
    assert (repo / 'content.txt').read_text(encoding='utf-8') == 'upstream\n'
    assert sync.conflicted_paths(run) == []


def test_parse_validated_releases_round_trip_and_rejects_invalid():
    entries = [sync.ValidatedRelease('v1', 'commit', 'tree')]
    payload = json.dumps([entry._asdict() for entry in entries])

    assert sync.parse_validated_releases(payload) == entries
    with pytest.raises(sync.SyncError, match='invalid'):
        sync.parse_validated_releases('not json')
    with pytest.raises(sync.SyncError, match='incomplete'):
        sync.parse_validated_releases('[{"tag":"","upstream_commit":"commit","tree":"tree"}]')


def test_merge_validated_release_recreates_exact_tree(monkeypatch):
    run = runner_for({('git', 'write-tree'): completed('write-tree', stdout='validated-tree\n')})
    events = []
    monkeypatch.setattr(sync, 'validate_static_release_state', lambda *_: events.append('static'))
    monkeypatch.setattr(sync, 'normalize_fork_controlled_paths', lambda *_: events.append('normalize'))
    entry = sync.ValidatedRelease('v1', 'upstream-commit', 'validated-tree')

    sync.merge_validated_release(run, release('v1'), entry)

    assert events == ['normalize', 'static']
    assert ('git', 'merge', '--no-ff', '--no-commit', 'upstream-commit') in [call[0] for call in run.calls]
    assert run.calls[-1][0] == (
        'git', 'commit', '--allow-empty', '-m', 'Backport upstream release v1\n\nUpstream-Commit: upstream-commit')


def test_merge_validated_release_rejects_tree_mismatch_before_commit(monkeypatch):
    run = runner_for({('git', 'write-tree'): completed('write-tree', stdout='other-tree\n')})
    monkeypatch.setattr(sync, 'validate_static_release_state', lambda *_: None)
    monkeypatch.setattr(sync, 'normalize_fork_controlled_paths', lambda *_: None)
    entry = sync.ValidatedRelease('v1', 'upstream-commit', 'validated-tree')

    with pytest.raises(sync.SyncError, match='does not match the validated tree'):
        sync.merge_validated_release(run, release('v1'), entry)

    commands = [call[0] for call in run.calls]
    assert ('git', 'merge', '--abort') in commands
    assert not any(command[:2] == ('git', 'commit') for command in commands)


def test_true_merge_chain_handles_sequential_upstream_edits(monkeypatch, tmp_path):
    repo = tmp_path / 'repo'
    repo.mkdir()
    git = init_repo(repo)
    (repo / 'changed.txt').write_text('one\n', encoding='utf-8')
    git('add', 'changed.txt')
    git('commit', '-qm', 'upstream v1')
    v1 = git('rev-parse', 'HEAD').stdout.strip()
    (repo / 'fork.txt').write_text('fork\n', encoding='utf-8')
    git('add', 'fork.txt')
    git('commit', '-qm', 'fork Nexus patch')
    git('checkout', '-q', '-b', 'upstream', v1)
    (repo / 'changed.txt').write_text('two\n', encoding='utf-8')
    git('commit', '-qam', 'upstream v2')
    v2 = git('rev-parse', 'HEAD').stdout.strip()
    (repo / 'changed.txt').write_text('three\n', encoding='utf-8')
    git('commit', '-qam', 'upstream v3')
    v3 = git('rev-parse', 'HEAD').stdout.strip()
    git('update-ref', 'refs/upstream-main', v3)
    git('checkout', '-q', 'main')

    def run(args, cwd=None):
        return subprocess.run(args, cwd=cwd or repo, text=True, capture_output=True, check=False)

    monkeypatch.chdir(repo)
    sync.prepare_merge(run, release('v2'), v2)
    git('commit', '-qm', 'Backport upstream release v2\n\nUpstream-Commit: ' + v2)
    sync.prepare_merge(run, release('v3'), v3)
    git('commit', '-qm', 'Backport upstream release v3\n\nUpstream-Commit: ' + v3)

    assert (repo / 'changed.txt').read_text(encoding='utf-8') == 'three\n'
    assert (repo / 'fork.txt').read_text(encoding='utf-8') == 'fork\n'
    assert sync.upstream_commit_trailer(run, 'HEAD') == v3
    assert sync.upstream_commit_incorporated(run, v2)
    assert not sync.upstream_commit_incorporated(run, v1)
    assert len(git('rev-list', '--parents', '-n', '1', 'HEAD').stdout.split()) == 3


def test_fork_point_bootstraps_the_original_upstream_fork_commit(monkeypatch, tmp_path):
    repo = tmp_path / 'repo'
    repo.mkdir()
    git = init_repo(repo)
    (repo / 'changed.txt').write_text('upstream\n', encoding='utf-8')
    git('add', 'changed.txt')
    git('commit', '-qm', 'upstream release')
    upstream_release = git('rev-parse', 'HEAD').stdout.strip()
    (repo / 'fork.txt').write_text('fork\n', encoding='utf-8')
    git('add', 'fork.txt')
    git('commit', '-qm', 'fork Nexus patch')
    git('checkout', '-q', '-b', 'upstream', upstream_release)
    (repo / 'later.txt').write_text('later\n', encoding='utf-8')
    git('add', 'later.txt')
    git('commit', '-qm', 'later upstream work')
    upstream_main = git('rev-parse', 'HEAD').stdout.strip()
    git('update-ref', 'refs/upstream-main', upstream_main)
    git('checkout', '-q', 'main')

    def run(args, cwd=None):
        return subprocess.run(args, cwd=cwd or repo, text=True, capture_output=True, check=False)

    monkeypatch.chdir(repo)

    assert sync.fork_point(run) == upstream_release
    assert sync.incorporated_or_fork_point(run, upstream_release)
    assert not sync.incorporated_or_fork_point(run, upstream_main)


def test_merge_tree_uncontrolled_conflict_leaves_worktree_unchanged(monkeypatch, tmp_path):
    repo = tmp_path / 'repo'
    repo.mkdir()
    git = init_repo(repo)
    (repo / 'conflicted.txt').write_text('base\n', encoding='utf-8')
    git('add', 'conflicted.txt')
    git('commit', '-qm', 'base')
    git('checkout', '-q', '-b', 'upstream')
    (repo / 'conflicted.txt').write_text('upstream\n', encoding='utf-8')
    git('commit', '-qam', 'upstream')
    upstream = git('rev-parse', 'HEAD').stdout.strip()
    git('checkout', '-q', 'main')
    (repo / 'conflicted.txt').write_text('fork\n', encoding='utf-8')
    git('commit', '-qam', 'fork')
    before_status = git('status', '--porcelain').stdout

    def run(args, cwd=None):
        return subprocess.run(args, cwd=cwd or repo, text=True, capture_output=True, check=False)

    monkeypatch.chdir(repo)
    with pytest.raises(sync.SyncError, match='conflicts: conflicted.txt'):
        sync.prepare_merge(run, release('v1'), upstream)

    assert (repo / 'conflicted.txt').read_text(encoding='utf-8') == 'fork\n'
    assert git('status', '--porcelain').stdout == before_status


def test_validate_sync_bootstraps_an_already_merged_baseline(monkeypatch):
    item = release('v1')
    events = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: events.append('ready'))
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: events.append('fetch'))
    monkeypatch.setattr(sync, 'choose_releases', lambda *_: ([item], item))
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'upstream-commit')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: True)
    monkeypatch.setattr(sync, 'validate_bootstrap', lambda *_: events.append('validate'))

    def entry(_run, item, commit, ref='HEAD'):
        events.append('entry')
        return sync.ValidatedRelease(item.tag, commit, 'tree')

    monkeypatch.setattr(sync, 'validated_entry', entry)

    assert sync.validate_sync(run=lambda args, cwd=None: completed(args)) == 1
    assert events == ['ready', 'fetch', 'validate', 'entry']


def test_validate_sync_merges_new_releases_after_skipping_tagged_baseline(monkeypatch):
    old = release('v1')
    new = release('v2', '2026-01-02T00:00:00Z')
    events = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'choose_releases', lambda *_: ([old, new], old))
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda _run, tag: tag == 'v1')
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda _run, commit: commit == 'v1')
    monkeypatch.setattr(sync, 'is_ancestor', lambda *_args, **_kwargs: False)
    monkeypatch.setattr(sync, 'fetch_fork_tag', lambda _run, tag: events.append(('fetch-tag', tag)))
    monkeypatch.setattr(sync, 'validate_existing_fork_tag', lambda *_: events.append('validate-tag'))
    monkeypatch.setattr(sync, 'merge_release', lambda *_: events.append('merge'))

    def entry(_run, item, commit, ref='HEAD'):
        events.append(('entry', item.tag))
        return sync.ValidatedRelease(item.tag, commit, 'tree')

    monkeypatch.setattr(sync, 'validated_entry', entry)

    assert sync.validate_sync(run=lambda args, cwd=None: completed(args)) == 1
    assert ('fetch-tag', 'v1') in events
    assert 'validate-tag' in events
    assert 'merge' in events
    assert events.index('merge') < events.index(('entry', 'v2'))
    assert ('entry', 'v1') not in events


def test_validate_sync_skips_release_already_contained_in_a_newer_merge(monkeypatch):
    superseded = release('v1-hotfix')
    new = release('v2', '2026-01-02T00:00:00Z')
    merges = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'choose_releases', lambda *_: ([superseded, new], None))
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: False)
    monkeypatch.setattr(sync, 'is_ancestor', lambda _run, commit, ref='HEAD': commit == 'v1-hotfix')
    monkeypatch.setattr(sync, 'merge_release', lambda _run, item, _commit: merges.append(item.tag))
    monkeypatch.setattr(sync, 'validated_entry',
                        lambda _run, item, commit, ref='HEAD':
                        sync.ValidatedRelease(item.tag, commit, 'tree-' + item.tag))

    assert sync.validate_sync(run=lambda args, cwd=None: completed(args)) == 1
    assert merges == ['v2']


def test_validate_sync_reports_releases_validated_before_a_later_failure(monkeypatch, tmp_path):
    good = release('v2', '2026-01-02T00:00:00Z')
    bad = release('v3', '2026-01-03T00:00:00Z')
    output_path = tmp_path / 'github-output'
    monkeypatch.setenv('GITHUB_OUTPUT', str(output_path))
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'choose_releases', lambda *_: ([good, bad], None))
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: False)
    monkeypatch.setattr(sync, 'is_ancestor', lambda *_args, **_kwargs: False)

    def merge(_run, item, _commit):
        if item.tag == 'v3':
            raise sync.SyncError('bad release')

    monkeypatch.setattr(sync, 'merge_release', merge)
    monkeypatch.setattr(sync, 'validated_entry',
                        lambda _run, item, commit, ref='HEAD':
                        sync.ValidatedRelease(item.tag, commit, 'tree-' + item.tag))

    with pytest.raises(sync.SyncError, match='bad release'):
        sync.validate_sync(run=lambda args, cwd=None: completed(args))

    lines = output_path.read_text(encoding='utf-8').splitlines()
    assert 'count=1' in lines
    payload = next(line.removeprefix('releases=') for line in lines if line.startswith('releases='))
    entries = json.loads(payload)
    assert [entry['tag'] for entry in entries] == ['v2']


def test_maintenance_release_does_not_become_the_mainline_baseline(monkeypatch):
    releases = [release('v1'), release('v1-hotfix', '2026-01-02T00:00:00Z'),
                release('v2', '2026-01-03T00:00:00Z')]
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: releases)
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda _run, commit: commit in {'v1', 'v1-hotfix'})

    def ancestors(_run, commit, ref='HEAD'):
        if ref == sync.UPSTREAM_MAIN_REF:
            return commit in {'v1', 'v2'}
        return (commit, ref) in {('v1', 'v1-hotfix'), ('v1', 'v2')}

    monkeypatch.setattr(sync, 'is_ancestor', ancestors)

    selected, baseline = sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', None)

    assert baseline.tag == 'v1'
    assert [item.tag for item in selected] == ['v1', 'v1-hotfix', 'v2']
    explicit, explicit_baseline = sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', 'v2')
    assert [item.tag for item in explicit] == ['v2']
    assert explicit_baseline.tag == 'v1'


def test_explicit_tag_must_descend_from_incorporated_baseline(monkeypatch):
    releases = [release('v1'), release('v2', '2026-01-02T00:00:00Z')]
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: releases)
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda _run, commit: commit == 'v1')
    def ancestors(_run, commit, ref='HEAD'):
        if ref == sync.UPSTREAM_MAIN_REF:
            return commit in {'v1', 'v2'}
        return (commit, ref) in {('v1', 'v2'), ('v1', 'v1')}

    monkeypatch.setattr(sync, 'is_ancestor', ancestors)

    selected, baseline = sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', 'v2')

    assert [item.tag for item in selected] == ['v2']
    assert baseline.tag == 'v1'


def test_explicit_old_line_tag_is_rejected(monkeypatch):
    releases = [release('v1'), release('v2', '2026-01-02T00:00:00Z')]
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: releases)
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda _run, commit: commit == 'v2')
    monkeypatch.setattr(sync, 'is_ancestor',
                        lambda _run, commit, ref='HEAD': ref == sync.UPSTREAM_MAIN_REF and commit == 'v2')

    with pytest.raises(sync.SyncError, match='refusing to downgrade'):
        sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', 'v1')


def test_publish_validated_sync_uses_exact_validated_entry(monkeypatch):
    item = release('v1', body='upstream release notes')
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    events = []
    payload = json.dumps([entry._asdict()])
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: 'commit-' + tag)
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: False)
    monkeypatch.setattr(sync, 'merge_validated_release', lambda _run, _item, actual: events.append(('merge', actual)))
    monkeypatch.setattr(sync, 'tag_and_push',
                        lambda *_args, **kwargs: events.append(('push', kwargs.get('upstream_notes'))))
    monkeypatch.setattr(sync, 'validate', lambda *_: pytest.fail('publish must not execute merged validation code'))

    assert sync.publish_validated_sync(payload, run=lambda args, cwd=None: completed(args)) == 1
    assert events == [('merge', entry), ('push', 'upstream release notes')]


def test_publish_validated_sync_bootstraps_fork_point_without_rebuilding_merge(monkeypatch):
    item = release('v1')
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    payload = json.dumps([entry._asdict()])
    events = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'commit-v1')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: True)
    monkeypatch.setattr(sync, 'validate_static_release_state', lambda *_: events.append('static'))
    monkeypatch.setattr(sync, 'tree_at', lambda *_: 'tree')
    monkeypatch.setattr(sync, 'tag_and_push', lambda *_args, **kwargs: events.append('push'))
    monkeypatch.setattr(sync, 'merge_validated_release', lambda *_: pytest.fail('must not recreate a merge'))

    assert sync.publish_validated_sync(payload, run=lambda args, cwd=None: completed(args)) == 1
    assert events == ['static', 'push']


def test_publish_validated_sync_rejects_a_moved_upstream_tag(monkeypatch):
    item = release('v1')
    entry = sync.ValidatedRelease('v1', 'validated-commit', 'tree')
    payload = json.dumps([entry._asdict()])
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'moved-commit')

    with pytest.raises(sync.SyncError, match='moved after validation'):
        sync.publish_validated_sync(payload, run=lambda args, cwd=None: completed(args))


def test_publish_validated_sync_stops_when_push_is_rejected(monkeypatch):
    item = release('v1')
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    payload = json.dumps([entry._asdict()])
    push = ('git', 'push', '--atomic', 'origin', 'HEAD:refs/heads/main', 'refs/tags/v1:refs/tags/v1')
    run = runner_for({('git', 'rev-parse', 'HEAD'): completed('rev-parse', stdout='head\n'),
                      ('git', 'rev-parse', '--verify', 'refs/tags/v1^{commit}'): completed('tag', 1),
                      push: completed('push', 1, stderr='denied')})
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'commit-v1')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: False)
    monkeypatch.setattr(sync, 'merge_validated_release', lambda *_: None)

    with pytest.raises(sync.SyncError, match='denied'):
        sync.publish_validated_sync(payload, run=run)

    assert push in [call[0] for call in run.calls]


def test_end_to_end_bootstrap_then_true_merge_publish(monkeypatch, tmp_path):
    upstream = tmp_path / 'upstream'
    fork = tmp_path / 'fork'
    remote = tmp_path / 'fork-remote.git'
    upstream.mkdir()
    fork.mkdir()
    subprocess.run(('git', 'init', '--bare', '-q', str(remote)), check=True, capture_output=True)
    upstream_git = init_repo(upstream)
    fork_git = init_repo(fork)

    def write_release(root, version, kodi_ref, content):
        addon = root / 'inputstream.sabr'
        workflow = root / '.github' / 'workflows'
        addon.mkdir(parents=True, exist_ok=True)
        workflow.mkdir(parents=True, exist_ok=True)
        (addon / 'addon.xml.in').write_text(
            '<addon id="inputstream.sabr" version="%s" library_@PLATFORM@="x"/>\n' % version, encoding='utf-8')
        (workflow / 'build.yml').write_text('KODI_REF: %s\n' % kodi_ref, encoding='utf-8')
        (root / 'content.txt').write_text(content, encoding='utf-8')

    write_release(upstream, '21.1.0', '21.3-Omega', 'one\n')
    upstream_git('add', '.')
    upstream_git('commit', '-qm', 'upstream v1')
    upstream_git('tag', 'v1')

    # The fork starts at upstream v1, then carries the Nexus backport as its own commit.
    fork_git('pull', '-q', str(upstream), 'main')
    write_release(fork, '21.1.0', '20.5-Nexus', 'one\n')
    (fork / '.github' / 'workflows' / 'build.yml').write_text(
        'KODI_REF: 20.5-Nexus\nX: -DCMAKE_POLICY_VERSION_MINIMUM=3.5\n', encoding='utf-8')
    fork_git('add', '.')
    fork_git('commit', '-qm', 'Nexus backport')
    fork_git('remote', 'add', 'origin', str(remote))
    fork_git('push', '-q', 'origin', 'main')

    def run(args, cwd=None):
        return subprocess.run(args, cwd=cwd or fork, text=True, capture_output=True, check=False)

    releases = [release('v1')]
    monkeypatch.setattr(sync, 'validate', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: releases)
    monkeypatch.chdir(fork)

    output_path = tmp_path / 'github-output'
    monkeypatch.setenv('GITHUB_OUTPUT', str(output_path))
    assert sync.validate_sync(run=run, upstream_url=str(upstream)) == 1
    payload = next(line.removeprefix('releases=') for line in output_path.read_text(encoding='utf-8').splitlines()
                   if line.startswith('releases='))

    assert sync.publish_validated_sync(payload, run=run, upstream_url=str(upstream)) == 1
    fork_head = fork_git('rev-parse', 'HEAD').stdout.strip()
    remote_tag = subprocess.run(('git', '--git-dir', str(remote), 'rev-parse', 'refs/tags/v1^{commit}'),
                                text=True, capture_output=True, check=True).stdout.strip()
    assert remote_tag == fork_head

    # A later upstream release is validated, then recreated exactly and true-merged by the publish phase.
    write_release(upstream, '21.2.0', '21.3-Omega', 'two\n')
    upstream_git('add', '.')
    upstream_git('commit', '-qm', 'upstream v2')
    upstream_v2 = upstream_git('rev-parse', 'HEAD').stdout.strip()
    upstream_git('tag', 'v2')
    releases.append(release('v2', '2026-01-02T00:00:00Z'))
    output_path.write_text('', encoding='utf-8')

    assert sync.validate_sync(run=run, upstream_url=str(upstream)) == 1
    payload = next(line.removeprefix('releases=') for line in output_path.read_text(encoding='utf-8').splitlines()
                   if line.startswith('releases='))
    fork_git('reset', '--hard', '-q', 'origin/main')

    assert sync.publish_validated_sync(payload, run=run, upstream_url=str(upstream)) == 1
    merge_line = fork_git('rev-list', '--parents', '-n', '1', 'HEAD').stdout.split()
    assert len(merge_line) == 3
    assert merge_line[2] == upstream_v2
    assert (fork / 'content.txt').read_text(encoding='utf-8') == 'two\n'
    assert '20.5-Nexus' in (fork / '.github' / 'workflows' / 'build.yml').read_text(encoding='utf-8')
    remote_tag = subprocess.run(('git', '--git-dir', str(remote), 'rev-parse', 'refs/tags/v2^{commit}'),
                                text=True, capture_output=True, check=True).stdout.strip()
    assert remote_tag == merge_line[0]


def test_addon_metadata_without_addon_tag_is_empty():
    assert sync.addon_metadata('not xml') == ('', '')


def test_ensure_ready_rejects_wrong_branch_and_dirty_tree():
    wrong_branch = runner_for({('git', 'branch', '--show-current'): completed('branch', stdout='dev\n')})
    with pytest.raises(sync.SyncError, match='expected to be on main'):
        sync.ensure_ready(wrong_branch, 'main')

    dirty = runner_for({('git', 'branch', '--show-current'): completed('branch', stdout='main\n'),
                        ('git', 'status', '--porcelain'): completed('status', stdout=' M file\n')})
    with pytest.raises(sync.SyncError, match='not clean'):
        sync.ensure_ready(dirty, 'main')


def test_existing_upstream_remote_is_updated_before_fetch():
    run = runner_for({('git', 'remote', 'get-url', 'upstream'): completed('remote')})

    sync.ensure_upstream_tags(run, 'https://example.invalid/upstream.git')

    assert ('git', 'remote', 'set-url', 'upstream', 'https://example.invalid/upstream.git') in [
        call[0] for call in run.calls]


def test_upstream_releases_parses_and_rejects_bad_json():
    payload = [{'tag_name': 'v1', 'draft': False, 'published_at': '2026-01-01T00:00:00Z'}]
    good = runner_for({('gh', 'api', 'repos/upstream/releases?per_page=100'):
                       completed('gh', stdout=json.dumps(payload))})
    assert [item.tag for item in sync.upstream_releases(good, 'upstream')] == ['v1']

    bad = runner_for({('gh', 'api', 'repos/upstream/releases?per_page=100'):
                      completed('gh', stdout='not json')})
    with pytest.raises(sync.SyncError, match='could not parse'):
        sync.upstream_releases(bad, 'upstream')


def test_validate_runs_configure_build_and_tests_in_temporary_directory(monkeypatch):
    calls = []

    def run(args, cwd=None):
        calls.append(tuple(args))
        return completed(args)

    sync.validate(run)

    assert len(calls) == 3
    assert calls[0][:2] == ('cmake', '-S')
    assert '-DBUILD_TESTING=ON' in calls[0]
    assert calls[1][:2] == ('cmake', '--build')
    assert calls[2][0] == 'ctest'
    assert calls[0][4] == calls[1][2]


def test_is_ancestor_rejects_git_errors_other_than_non_ancestry():
    def failing(args, cwd=None):
        return completed(args, 128, stderr='bad object')

    with pytest.raises(sync.SyncError, match='bad object'):
        sync.is_ancestor(failing, 'commit')


def test_abort_merge_resets_when_merge_abort_is_unavailable():
    run = runner_for({('git', 'merge', '--abort'): completed('abort', 1)})

    sync.abort_merge(run)

    assert ('git', 'reset', '--hard', '-q', 'HEAD') in [call[0] for call in run.calls]


def test_prepare_merge_rejects_merge_failure_without_conflicts(monkeypatch):
    merge = ('git', 'merge', '--no-ff', '--no-commit', 'upstream-commit')
    run = runner_for({merge: completed('merge', 1, stderr='fatal')})

    with pytest.raises(sync.SyncError, match='could not be merged'):
        sync.prepare_merge(run, release('v1'), 'upstream-commit')

    assert ('git', 'merge', '--abort') in [call[0] for call in run.calls]


def test_prepare_merge_rejects_unresolved_controlled_conflicts(monkeypatch):
    run = runner_for()
    conflicts = iter([[], ['.github/workflows/build.yml']])
    monkeypatch.setattr(sync, 'conflicted_paths', lambda *_: next(conflicts))
    monkeypatch.setattr(sync, 'normalize_fork_controlled_paths', lambda *_: None)

    with pytest.raises(sync.SyncError, match='could not be restored cleanly'):
        sync.prepare_merge(run, release('v1'), 'upstream-commit')

    assert ('git', 'merge', '--abort') in [call[0] for call in run.calls]


def test_existing_fork_tag_requires_a_resolvable_tag(monkeypatch):
    monkeypatch.setattr(sync, 'local_tag_commit', lambda *_: '')

    with pytest.raises(sync.SyncError, match='could not be resolved'):
        sync.validate_existing_fork_tag(lambda args, cwd=None: completed(args), release('v1'), 'upstream-commit')


def test_existing_fork_tag_rejects_version_mismatch(monkeypatch):
    monkeypatch.setattr(sync, 'local_tag_commit', lambda *_: 'tag-commit')
    monkeypatch.setattr(sync, 'commit_records_upstream_release', lambda *_: True)

    def ancestors(_run, commit, ref='HEAD'):
        return ref == 'origin/main'

    monkeypatch.setattr(sync, 'is_ancestor', ancestors)
    monkeypatch.setattr(sync, 'addon_version_at',
                        lambda _run, ref: '21.1.1' if ref == 'tag-commit' else '21.2.0')

    with pytest.raises(sync.SyncError, match='version does not match'):
        sync.validate_existing_fork_tag(lambda args, cwd=None: completed(args), release('v1'), 'upstream-commit')


def test_choose_releases_rejects_empty_unknown_and_unbased_inputs(monkeypatch):
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [])
    with pytest.raises(sync.SyncError, match='no published releases'):
        sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', None)

    items = [release('v1')]
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: items)
    monkeypatch.setattr(sync, 'upstream_commit', lambda _run, tag: tag)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: False)
    with pytest.raises(sync.SyncError, match='no published release tagged'):
        sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', 'missing')
    with pytest.raises(sync.SyncError, match='cannot choose a synchronization baseline'):
        sync.choose_releases(lambda args, cwd=None: completed(args), 'upstream', None)


def test_validate_sync_dry_run_produces_no_entries(monkeypatch, capsys):
    item = release('v1')
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'choose_releases', lambda *_: ([item], item))
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'commit')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: pytest.fail('dry run must not inspect fork tags'))

    assert sync.validate_sync(run=lambda args, cwd=None: completed(args), dry_run=True) == 0
    assert 'would validate and publish v1' in capsys.readouterr().out


def test_publish_validated_sync_accepts_empty_entries():
    assert sync.publish_validated_sync('[]', run=lambda args, cwd=None: completed(args)) == 0


def test_publish_validated_sync_rejects_release_unpublished_after_validation(monkeypatch):
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [])

    with pytest.raises(sync.SyncError, match='no longer published upstream'):
        sync.publish_validated_sync(json.dumps([entry._asdict()]),
                                    run=lambda args, cwd=None: completed(args))


def test_publish_validated_sync_validates_and_skips_existing_tag(monkeypatch):
    item = release('v1')
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    events = []
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'commit-v1')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: True)
    monkeypatch.setattr(sync, 'fetch_fork_tag', lambda *_: events.append('fetch'))
    monkeypatch.setattr(sync, 'validate_existing_fork_tag', lambda *_: events.append('validate'))
    monkeypatch.setattr(sync, 'tree_at', lambda *_: 'tree')

    assert sync.publish_validated_sync(json.dumps([entry._asdict()]),
                                       run=lambda args, cwd=None: completed(args)) == 0
    assert events == ['fetch', 'validate']


def test_publish_validated_sync_rejects_existing_tag_tree_mismatch(monkeypatch):
    item = release('v1')
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'commit-v1')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: True)
    monkeypatch.setattr(sync, 'fetch_fork_tag', lambda *_: None)
    monkeypatch.setattr(sync, 'validate_existing_fork_tag', lambda *_: None)
    monkeypatch.setattr(sync, 'tree_at', lambda *_: 'other-tree')

    with pytest.raises(sync.SyncError, match='does not match the validated tree'):
        sync.publish_validated_sync(json.dumps([entry._asdict()]),
                                    run=lambda args, cwd=None: completed(args))


def test_publish_validated_sync_rejects_bootstrap_tree_mismatch(monkeypatch):
    item = release('v1')
    entry = sync.ValidatedRelease('v1', 'commit-v1', 'tree')
    monkeypatch.setattr(sync, 'ensure_ready', lambda *_: None)
    monkeypatch.setattr(sync, 'ensure_upstream_tags', lambda *_: None)
    monkeypatch.setattr(sync, 'upstream_releases', lambda *_: [item])
    monkeypatch.setattr(sync, 'upstream_commit', lambda *_: 'commit-v1')
    monkeypatch.setattr(sync, 'fork_tag_exists', lambda *_: False)
    monkeypatch.setattr(sync, 'incorporated_or_fork_point', lambda *_: True)
    monkeypatch.setattr(sync, 'validate_static_release_state', lambda *_: None)
    monkeypatch.setattr(sync, 'tree_at', lambda *_: 'other-tree')

    with pytest.raises(sync.SyncError, match='no longer matches'):
        sync.publish_validated_sync(json.dumps([entry._asdict()]),
                                    run=lambda args, cwd=None: completed(args))


def test_main_dispatches_validate_and_publish_modes(monkeypatch):
    events = []
    monkeypatch.setattr(sync, 'validate_sync', lambda **kwargs: events.append(('validate', kwargs)) or 0)
    monkeypatch.setattr(sync, 'publish_validated_sync', lambda *args, **kwargs: events.append(('publish', args)) or 0)

    assert sync.main(['--validate-only', '--tag', 'v1', '--dry-run']) == 0
    assert events[0][1]['explicit_tag'] == 'v1'
    assert events[0][1]['dry_run'] is True
    assert sync.main(['--publish-validated', '[]']) == 0
    assert events[1] == ('publish', ('[]',))


def test_main_rejects_publish_only_options(capsys):
    assert sync.main(['--publish-validated', '[]', '--dry-run']) == 1
    assert 'only meaningful with --validate-only' in capsys.readouterr().err


def test_fork_release_documentation_is_separate_from_upstream_building_doc():
    with open(os.path.join(ROOT, 'docs', 'BUILDING.md'), encoding='utf-8') as handle:
        upstream_building = handle.read()
    with open(os.path.join(ROOT, 'docs', 'FORK.md'), encoding='utf-8') as handle:
        fork_doc = handle.read()
    with open(os.path.join(ROOT, 'README.md'), encoding='utf-8') as handle:
        readme = handle.read()

    assert 'Upstream release synchronization' not in upstream_building
    assert 'Intermediate fork patch releases' not in upstream_building
    assert '## Upstream release synchronization' in fork_doc
    assert '## Intermediate fork patch releases' in fork_doc
    assert 'docs/FORK.md' in readme
    assert 'README.md' in sync.FORK_CONTROLLED_PATHS


def test_webos_platform_has_matching_workflow_and_toolchain_support():
    platforms_path = os.path.join(ROOT, '.github', 'platforms.json')
    with open(platforms_path, encoding='utf-8') as handle:
        platforms = json.load(handle)
    webos = [platform for platform in platforms if platform.get('webos_sdk')]
    with open(os.path.join(ROOT, '.github', 'workflows', 'build.yml'), encoding='utf-8') as handle:
        workflow = handle.read()

    assert [platform['platform'] for platform in webos] == ['webos-armv7']
    assert 'Install the webOS toolchain' in workflow
    assert 'WEBOS_SDK_SHA256' in workflow
    assert os.path.exists(os.path.join(ROOT, '.github', 'toolchains', webos[0]['toolchain']))
    assert '.github/platforms.json' in sync.FORK_CONTROLLED_PATHS
    assert '.github/toolchains' in sync.FORK_CONTROLLED_PATHS


def test_build_release_depends_on_sync_script_tests():
    workflow_path = os.path.join(ROOT, '.github', 'workflows', 'build.yml')
    with open(workflow_path, encoding='utf-8') as handle:
        workflow = handle.read()

    assert 'sync-script-tests:' in workflow
    assert 'needs: [format, tests, sync-script-tests, addon]' in workflow


def test_sync_workflow_runs_after_main_pushes_and_on_schedule():
    workflow_path = os.path.join(ROOT, '.github', 'workflows', 'sync-upstream-release.yml')
    with open(workflow_path, encoding='utf-8') as handle:
        workflow = handle.read()

    assert '  push:\n    branches: [main]\n' in workflow
    assert '  schedule:\n' in workflow
    assert '  workflow_dispatch:\n' in workflow


def test_workflow_publish_job_can_use_outputs_from_a_failed_validation_job():
    workflow_path = os.path.join(ROOT, '.github', 'workflows', 'sync-upstream-release.yml')
    with open(workflow_path, encoding='utf-8') as handle:
        workflow = handle.read()

    publish_condition = next(line.split('if:', 1)[1].strip() for line in workflow.splitlines()
                             if line.strip().startswith('if:') and 'needs.validate.outputs.count' in line)
    assert '!cancelled()' in publish_condition
    assert "needs.validate.outputs.count != ''" in publish_condition
    assert "needs.validate.outputs.count != '0'" in publish_condition


def test_publish_requires_a_workflow_capable_token():
    workflow_path = os.path.join(ROOT, '.github', 'workflows', 'sync-upstream-release.yml')
    with open(workflow_path, encoding='utf-8') as handle:
        workflow = handle.read()

    assert 'UPSTREAM_SYNC_TOKEN is required' in workflow
    assert 'token: ${{ secrets.UPSTREAM_SYNC_TOKEN }}' in workflow
    assert 'secrets.UPSTREAM_SYNC_TOKEN || secrets.GITHUB_TOKEN' not in workflow
