#!/usr/bin/env python3
"""Unit tests for scripts/ci/classify_changes.py changed-path classification modes."""

from __future__ import annotations


import json
import os
import re
import stat
import subprocess
import tempfile
import textwrap
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    os.chdir(REPO_ROOT)
    def classify(mode, paths):
        out = subprocess.check_output(
            ['python3', 'scripts/ci/classify_changes.py', '--mode', mode, '--from-stdin'],
            input=('\n'.join(paths) + ('\n' if paths else '')).encode('utf-8'),
        ).decode('utf-8').strip()
        return out

    # --mode validate / code / bench (build-and-test.yml)
    docs_only = [
        'README.md', 'AGENTS.md', 'RELEASING.md', 'CONTRIBUTING.md',
        'documentations/mainpage.md', 'tests/fstest/CONFORMANCE_GAPS.md',
        'tests/ifstest/baselines/schema.md', 'tests/driver_test/README.md',
        'samples/dokan_memfs/README.md', 'scripts/ci/README.md',
        'tests/bench/README.md', 'tests/bench/schema.md', 'tests/sys_core/README.md',
        '.clang-format', 'license.mit.txt',
        '.github/workflows/docs.yml', '.github/workflows/clang-format.yml',
        '.github/dependabot.yml',
    ]
    assert classify('validate', docs_only) == 'false'
    assert classify('code', docs_only) == 'false'
    assert classify('bench', docs_only) == 'false'

    # validate-only files run validate-ci without Windows builds, bench, or VMs.
    for val_only in (
        'CHANGELOG.md',
        '.github/workflows/benchmark.yml',
        '.github/workflows/cleanup-pr-caches.yml',
        '.github/workflows/codeql.yml',
        '.github/workflows/codeql-driver.yml',
        '.github/workflows/fstest-ntfs.yml',
        '.github/workflows/sonarcloud.yml',
        'scripts/run_bench.ps1',
        'scripts/sonar-build.ps1',
        'scripts/ci/build_bench_payload.ps1',
        'scripts/ci/filter_codeql_sarif.py',
        'scripts/ci/lint_ifstest_baselines.py',
        'scripts/ci/test_ci_scripts.sh',
        'scripts/ci/test_ci_powershell.ps1',
        'scripts/ci/test_classify_changes.py',
        'scripts/ci/vm/run_guest_bench.ps1',
        'scripts/ci/vm/run_vm_bench.sh',
        'scripts/ci/vm/write_bench_config.py',
        'sys/tools/ci_hygiene_check.py',
        'tests/driver_test/KNOWN_ISSUES.md',
        'tests/driver_test/scripts/check_known_issues.py',
        'tests/fstest/scripts/check_conformance_docs.py',
        'tests/bench/scripts/compare_bench.py',
        'tests/bench/v2_baseline.json',
    ):
        assert classify('validate', [val_only]) == 'true', val_only
        assert classify('code', [val_only]) == 'false', val_only
        assert classify('bench', [val_only]) == 'false', val_only

    # bench-only build sources trigger validate-ci and build-bench, not full code/VMs.
    for bench_only in (
        'tests/bench/CMakeLists.txt',
        'tests/bench/CMakePresets.json',
        'tests/bench/src/main.cpp',
        'tests/bench/unit_tests/stats_test.cpp',
        'scripts/build_bench.ps1',
    ):
        assert classify('validate', [bench_only]) == 'true', bench_only
        assert classify('bench', [bench_only]) == 'true', bench_only
        assert classify('code', [bench_only]) == 'false', bench_only

    # Shared inputs trigger validate, code, AND bench.
    for shared_bench in (
        'tests/fstest/CMakeLists.txt',
        'tests/fstest/deps.json',
        'tests/fstest/core/src/path.cpp',
        'scripts/build_helper.ps1',
        'scripts/cmake_test_helper.ps1',
        'scripts/ci/classify_changes.py',
        '.github/workflows/build-and-test.yml',
    ):
        assert classify('validate', [shared_bench]) == 'true', shared_bench
        assert classify('code', [shared_bench]) == 'true', shared_bench
        assert classify('bench', [shared_bench]) == 'true', shared_bench

    # Core build/VM inputs trigger validate and code, but not bench.
    for code_path in (
        'scripts/build_and_release.ps1',
        'scripts/sign.ps1',
        'chocolatey/package.ps1',
        'dokan_wix/dokan.ddf',
        'tests/fstest/LICENSE',
        'tests/fstest/baselines/dokan_memfs.json',
        'tests/ifstest/baselines/dokan_memfs.json',
        'scripts/ci/summarize_vm_results.py',
        'scripts/ci/analyze_crash_dumps.ps1',
        'scripts/ci/vm/run_with_watchdog.py',
        'scripts/ci/vm/run_vm_tests.sh',
        'sys/create.c',
        '.github/actions/restore-wdk-nuget/action.yml',
        '.github/actions/prepare-vm-image/action.yml',
        '.github/actions/run-vm-test/action.yml',
        'tests/driver_test/src/main.cpp',
        'tests/driver_test/baselines/dokan_driver.json',
        'tests/sys_core/CMakeLists.txt',
        'tests/sys_core/irp_math_test.cpp',
    ):
        assert classify('validate', [code_path]) == 'true', code_path
        assert classify('code', [code_path]) == 'true', code_path
        assert classify('bench', [code_path]) == 'false', code_path
    assert classify('bench', ['tests/fstest/core/README.md']) == 'false'
    assert classify('code', ['README.md', 'sys/create.c']) == 'true'
    assert classify('validate', []) == 'true'  # fail-open on empty diff
    assert classify('code', []) == 'true'  # fail-open on empty diff
    assert classify('bench', []) == 'true'  # fail-open on empty diff

    # --mode sonar (sonarcloud.yml)
    assert classify('sonar', ['README.md', 'AGENTS.md', 'RELEASING.md', 'CHANGELOG.md', 'documentations/mainpage.md']) == 'false'
    assert classify('sonar', ['tests/fstest/core/foo.cpp', 'tests/driver_test/src/main.cpp', 'tests/sys_core/irp_math_test.cpp', 'tests/bench/src/main.cpp', 'tests/bench/README.md', 'tests/bench/schema.md', 'sys/tools/ci_hygiene_check.py', 'tests/ifstest/baselines/dokan_memfs.json', 'tests/ifstest/baselines/schema.md', 'scripts/ci/classify_changes.py', 'scripts/ci/summarize_vm_results.py', '.github/actions/setup-qemu-kvm/action.yml', '.github/actions/prepare-vm-image/action.yml', '.github/actions/run-vm-test/action.yml']) == 'false'
    assert classify('sonar', ['.github/workflows/build-and-test.yml', '.github/workflows/cleanup-pr-caches.yml', '.github/workflows/codeql.yml', '.github/workflows/codeql-driver.yml', '.github/workflows/benchmark.yml', '.github/workflows/fstest-ntfs.yml']) == 'false'
    assert classify('sonar', ['scripts/run_bench.ps1']) == 'true'
    assert classify('sonar', ['.github/workflows/sonarcloud.yml']) == 'true'
    assert classify('sonar', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
    assert classify('sonar', ['scripts/sonar-build.ps1']) == 'true'
    assert classify('sonar', ['dokan/create.c']) == 'true'
    assert classify('sonar', []) == 'true'  # fail-open on empty diff

    # --mode driver (codeql-driver.yml)
    assert classify('driver', ['README.md', 'sys/core/README.md', 'sys/tools/ci_hygiene_check.py', 'dokan/create.c', 'samples/mirror/mirror.c', 'scripts/ci/classify_changes.py']) == 'false'
    assert classify('driver', ['sys/dokan.h']) == 'true'
    assert classify('driver', ['sys/util/fcb.c']) == 'true'
    assert classify('driver', ['Dokan.props']) == 'true'
    assert classify('driver', ['dokan.sln']) == 'true'
    assert classify('driver', ['scripts/build_helper.ps1']) == 'true'
    assert classify('driver', ['.github/workflows/codeql-driver.yml']) == 'true'
    assert classify('driver', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
    assert classify('driver', []) == 'true'  # fail-open on empty diff

    # --mode fstest / fstest-build (fstest-ntfs.yml)
    assert classify('fstest', ['README.md', 'sys/create.c', 'dokan/create.c', 'tests/ifstest/baselines/dokan_memfs.json']) == 'false'
    assert classify('fstest-build', ['README.md', 'sys/create.c', 'dokan/create.c', 'tests/ifstest/baselines/dokan_memfs.json']) == 'false'
    assert classify('fstest', ['tests/fstest/CONFORMANCE_GAPS.md']) == 'true'
    assert classify('fstest-build', ['tests/fstest/CONFORMANCE_GAPS.md']) == 'false'
    assert classify('fstest', ['tests/fstest/baselines/dokan_mirror.json']) == 'true'
    assert classify('fstest-build', ['tests/fstest/baselines/dokan_mirror.json', 'tests/fstest/README.md']) == 'false'
    assert classify('fstest', ['tests/fstest/scripts/check_conformance_docs.py']) == 'true'
    assert classify('fstest-build', ['tests/fstest/scripts/check_conformance_docs.py']) == 'false'
    for build_path in (
        'tests/fstest/suite/src/domains/delete_test.cpp',
        'tests/fstest/CMakeLists.txt',
        'tests/fstest/deps.json',
        'scripts/build_fstest.ps1',
        'scripts/build_helper.ps1',
        'scripts/cmake_test_helper.ps1',
        'scripts/fstest_common.ps1',
        'scripts/ci/classify_changes.py',
        '.github/workflows/fstest-ntfs.yml',
    ):
        assert classify('fstest', [build_path]) == 'true', build_path
        assert classify('fstest-build', [build_path]) == 'true', build_path
    assert classify('fstest-build', ['tests/fstest/CONFORMANCE_GAPS.md', 'tests/fstest/core/src/temp_dir.cpp']) == 'true'
    assert classify('fstest', []) == 'true'  # fail-open on empty diff
    assert classify('fstest-build', []) == 'true'  # fail-open on empty diff

    # --mode codeql-* (codeql.yml)
    assert classify('codeql-cpp', ['README.md', 'sys/core/README.md', 'sys/tools/ci_hygiene_check.py', 'samples/dokan_memfs/README.md', 'tests/fstest/core/foo.cpp', 'tests/driver_test/src/main.cpp', '.github/workflows/docs.yml']) == 'false'
    for cpp_path in (
        'sys/create.c',
        'dokan/dokan.c',
        'dokan_control/dokanctl.c',
        'dokan_np/dokannp.c',
        'dokan_fuse/src/dokanfuse.cpp',
        'samples/dokan_mirror/mirror.c',
        'samples/dokan_memfs/memfs.cpp',
        'Dokan.props',
        'dokan.sln',
        'scripts/build_helper.ps1',
        'scripts/ci/classify_changes.py',
        'scripts/ci/filter_codeql_sarif.py',
        '.github/actions/restore-wdk-nuget/action.yml',
        '.github/workflows/codeql.yml',
    ):
        assert classify('codeql-cpp', [cpp_path]) == 'true', cpp_path
    assert classify('codeql-cpp', []) == 'true'

    assert classify('codeql-wixca', ['README.md', 'dokan/dokan.c', 'dokan_wix/Dokan_x64.wxs', 'dokan_wix/WiXCA/README.md', '.github/workflows/docs.yml']) == 'false'
    for wixca_path in (
        'dokan_wix/WiXCA/CustomAction.cpp',
        'dokan_wix/WiXCA/WiXCA.vcxproj',
        'dokan_wix/WiXCA/packages.config',
        'scripts/build_helper.ps1',
        'scripts/ci/classify_changes.py',
        'scripts/ci/filter_codeql_sarif.py',
        '.github/actions/restore-wixca-nuget/action.yml',
        '.github/workflows/codeql.yml',
    ):
        assert classify('codeql-wixca', [wixca_path]) == 'true', wixca_path
    assert classify('codeql-wixca', []) == 'true'

    assert classify('codeql-fstest', ['README.md', 'dokan/dokan.c', 'tests/fstest/CONFORMANCE_GAPS.md', 'tests/fstest/baselines/dokan_mirror.json', 'tests/fstest/scripts/check_conformance_docs.py', 'tests/driver_test/src/main.cpp', '.github/workflows/fstest-ntfs.yml']) == 'false'
    for fstest_path in (
        'tests/fstest/suite/src/domains/delete_test.cpp',
        'tests/fstest/CMakeLists.txt',
        'tests/fstest/deps.json',
        'scripts/build_fstest.ps1',
        'scripts/build_helper.ps1',
        'scripts/cmake_test_helper.ps1',
        'scripts/ci/classify_changes.py',
        '.github/workflows/codeql.yml',
    ):
        assert classify('codeql-fstest', [fstest_path]) == 'true', fstest_path
    assert classify('codeql-fstest', []) == 'true'

    assert classify('codeql-driver-test', [
        'README.md',
        'dokan/dokan.c',
        'samples/dokan_memfs/main.cpp',
        'samples/dokan_mirror/mirror.c',
        'sys/create.c',
        'tests/driver_test/README.md',
        'tests/driver_test/KNOWN_ISSUES.md',
        'tests/driver_test/baselines/dokan_driver.json',
        'tests/driver_test/scripts/check_known_issues.py',
        'tests/fstest/core/README.md',
        'tests/fstest/suite/src/domains/delete_test.cpp',
        'tests/fstest/unit_tests/path_test.cpp',
        'scripts/build_fstest.ps1',
        '.github/workflows/fstest-ntfs.yml',
    ]) == 'false'
    for driver_test_path in (
        'tests/driver_test/src/main.cpp',
        'tests/driver_test/src/harness/async_io.cpp',
        'tests/driver_test/CMakeLists.txt',
        'tests/fstest/CMakeLists.txt',
        'tests/fstest/deps.json',
        'tests/fstest/core/src/path.cpp',
        'tests/fstest/cli/src/baseline.cpp',
        'tests/fstest/suite/include/fstest/suite/test_config.h',
        'tests/fstest/suite/src/test_config.cpp',
        'tests/fstest/suite/src/test_fixture.cpp',
        'tests/fstest/suite/src/test_metadata.cpp',
        'dokan/cleanup.c',
        'dokan/create.c',
        'dokan/dokan.h',
        'dokan/dokanc.h',
        'dokan/dokani.h',
        'dokan/dokan_dir_list.h',
        'dokan/dokan_event_result.c',
        'dokan/dokan_filename.h',
        'dokan/dokan_filename.c',
        'dokan/dokan_open_table.h',
        'dokan/dokan_open_table.c',
        'dokan/dokan_pool.h',
        'dokan/dokan_vector.h',
        'dokan/fileinfo.h',
        'dokan/list.h',
        'dokan/lock.c',
        'dokan/security.c',
        'dokan/setfile.c',
        'dokan/volume.c',
        'dokan/write.c',
        'samples/dokan_memfs/filenode.cpp',
        'samples/dokan_memfs/filenode.h',
        'samples/dokan_memfs/filenodes.cpp',
        'samples/dokan_memfs/filenodes.h',
        'samples/dokan_memfs/filenodes_create.cpp',
        'samples/dokan_memfs/filenodes_move.cpp',
        'samples/dokan_memfs/memfs.cpp',
        'samples/dokan_memfs/memfs.h',
        'samples/dokan_memfs/memfs_helper.cpp',
        'samples/dokan_memfs/memfs_helper.h',
        'samples/dokan_memfs/memfs_operations.cpp',
        'samples/dokan_memfs/memfs_operations.h',
        'samples/dokan_memfs/memfs_security.cpp',
        'samples/dokan_memfs/memfs_security.h',
        'samples/dokan_mirror/mirror.h',
        'samples/dokan_mirror/mirror_io.c',
        'samples/dokan_mirror/mirror_io.h',
        'samples/dokan_mirror/mirror_nt.h',
        'samples/dokan_mirror/mirror_operations.c',
        'samples/dokan_mirror/mirror_operations.h',
        'samples/dokan_mirror/mirror_path.c',
        'samples/dokan_mirror/mirror_path.h',
        'samples/dokan_mirror/mirror_security.c',
        'samples/dokan_mirror/mirror_security.h',
        'sys/public.h',
        'sys/core/core_types.h',
        'sys/core/create_rules.h',
        'sys/core/create_rules.c',
        'sys/core/irp_math.h',
        'sys/core/irp_math.c',
        'sys/core/path_rules.h',
        'sys/core/path_rules.c',
        'sys/core/wire_validate.h',
        'sys/core/wire_validate.c',
        'scripts/build_driver_test.ps1',
        'scripts/build_helper.ps1',
        'scripts/cmake_test_helper.ps1',
        'scripts/ci/classify_changes.py',
        '.github/workflows/codeql.yml',
    ):
        assert classify('codeql-driver-test', [driver_test_path]) == 'true', driver_test_path
    assert classify('codeql-driver-test', []) == 'true'

    assert classify('codeql-python', ['README.md', 'dokan/dokan.c', '.github/workflows/docs.yml']) == 'false'
    for py_path in (
        'scripts/ci/classify_changes.py',
        'scripts/ci/summarize_vm_results.py',
        'sys/tools/ci_hygiene_check.py',
        'tests/fstest/scripts/check_conformance_docs.py',
        'tests/driver_test/scripts/check_known_issues.py',
        'tests/bench/scripts/compare_bench.py',
        '.github/workflows/codeql.yml',
    ):
        assert classify('codeql-python', [py_path]) == 'true', py_path
    assert classify('codeql-python', []) == 'true'

    assert classify('codeql-actions', ['README.md', 'dokan/dokan.c', 'scripts/ci/summarize_vm_results.py']) == 'false'
    for act_path in (
        '.github/workflows/codeql.yml',
        '.github/workflows/build-and-test.yml',
        '.github/workflows/benchmark.yml',
        '.github/actions/restore-wdk-nuget/action.yml',
        '.github/actions/prepare-vm-image/action.yml',
        '.github/actions/run-vm-test/action.yml',
        'scripts/ci/classify_changes.py',
    ):
        assert classify('codeql-actions', [act_path]) == 'true', act_path
    assert classify('codeql-actions', []) == 'true'

    # --github-output contract (writes <key>=true|false)
    with tempfile.TemporaryDirectory() as tmp:
        gh_out = os.path.join(tmp, 'github_output.txt')
        env = dict(os.environ, GITHUB_OUTPUT=gh_out)
        subprocess.run(
            ['python3', 'scripts/ci/classify_changes.py', '--mode', 'driver', '--from-stdin', '--github-output', 'driver'],
            input=b'sys/create.c\n',
            env=env,
            check=True,
            stdout=subprocess.DEVNULL,
        )
        with open(gh_out, encoding='utf-8') as f:
            assert f.read().strip() == 'driver=true'

    # Real git-diff collection (--event push / pull_request, core.quotePath=false, fail-open)
    classifier_abs = os.path.abspath('scripts/ci/classify_changes.py')
    with tempfile.TemporaryDirectory() as tmp:
        def git_run(*args):
            return subprocess.check_output(['git', *args], cwd=tmp, text=True).strip()

        # Non-git directory fails open
        non_git_out = subprocess.check_output(
            ['python3', classifier_abs, '--mode', 'code', '--event', 'pull_request'],
            cwd=tmp,
            text=True,
        ).strip()
        assert non_git_out == 'true'

        git_run('init', '-b', 'master')
        git_run('config', 'user.email', 'ci-test@example.com')
        git_run('config', 'user.name', 'CI Test')
        os.makedirs(os.path.join(tmp, 'documentations'), exist_ok=True)
        with open(os.path.join(tmp, 'README.md'), 'w', encoding='utf-8') as f:
            f.write('v1\n')
        git_run('add', 'README.md')
        git_run('commit', '-m', 'init')
        base_sha = git_run('rev-parse', 'HEAD')

        # Non-ASCII doc path must not be octal-quoted into a false positive
        non_ascii_doc = os.path.join(tmp, 'documentations', 'caf\u00e9.md')
        with open(non_ascii_doc, 'w', encoding='utf-8') as f:
            f.write('doc\n')
        git_run('add', 'documentations')
        git_run('commit', '-m', 'non-ascii doc')

        for mode in ('validate', 'code', 'bench', 'driver', 'sonar', 'fstest', 'fstest-build', 'codeql-cpp', 'codeql-wixca', 'codeql-fstest', 'codeql-driver-test', 'codeql-python', 'codeql-actions'):
            assert subprocess.check_output(
                ['python3', classifier_abs, '--mode', mode, '--event', 'push', '--before-sha', base_sha],
                cwd=tmp, text=True,
            ).strip() == 'false'
            assert subprocess.check_output(
                ['python3', classifier_abs, '--mode', mode, '--event', 'pull_request'],
                cwd=tmp, text=True,
            ).strip() == 'false'

        # Zero SHA and unknown SHA fail open on push
        for bad_sha in ('0' * 40, 'f' * 40):
            assert subprocess.check_output(
                ['python3', classifier_abs, '--mode', 'code', '--event', 'push', '--before-sha', bad_sha],
                cwd=tmp, text=True,
            ).strip() == 'true'

        # Driver source file triggers all three modes
        os.makedirs(os.path.join(tmp, 'sys'), exist_ok=True)
        with open(os.path.join(tmp, 'sys', 'create.c'), 'w', encoding='utf-8') as f:
            f.write('/* stub */\n')
        git_run('add', 'sys/create.c')
        git_run('commit', '-m', 'driver change')
        for mode in ('code', 'driver', 'sonar'):
            assert subprocess.check_output(
                ['python3', classifier_abs, '--mode', mode, '--event', 'pull_request'],
                cwd=tmp, text=True,
            ).strip() == 'true'

    _test_resolve_push_base(classifier_abs)
    _test_workflow_push_base_contract()

    print('scripts/ci/classify_changes.py unit tests passed.')
    return 0


def _test_resolve_push_base(classifier_abs: str) -> None:
    """Tests --resolve-push-base against a temp git repo and stub gh CLI."""
    gh_stub = textwrap.dedent("""\
        #!/usr/bin/env python3
        import json
        import os
        import sys

        cfg_path = os.environ['MOCK_GH_CFG']
        log_path = os.environ['MOCK_GH_LOG']
        with open(log_path, 'a', encoding='utf-8') as f:
            f.write(json.dumps(sys.argv[1:]) + '\\n')
        with open(cfg_path, encoding='utf-8') as f:
            cfg = json.load(f)
        if 'raw_stdout_hex' in cfg:
            sys.stdout.buffer.write(bytes.fromhex(cfg['raw_stdout_hex']))
        elif 'raw_stdout' in cfg:
            sys.stdout.write(cfg['raw_stdout'])
        elif 'payload' in cfg:
            sys.stdout.write(json.dumps(cfg['payload']))
        if cfg.get('stderr'):
            sys.stderr.write(cfg['stderr'])
        sys.exit(cfg.get('rc', 0))
    """)

    def make_run(run_id: int, sha: str, **overrides: object) -> dict[str, object]:
        run: dict[str, object] = {
            'id': run_id,
            'event': 'push',
            'status': 'completed',
            'conclusion': 'success',
            'head_branch': 'master',
            'head_repository': {'full_name': 'dokan-dev/dokany'},
            'head_sha': sha,
        }
        run.update(overrides)
        return run

    with tempfile.TemporaryDirectory() as tmp:
        repo_dir = os.path.join(tmp, 'repo')
        bin_dir = os.path.join(tmp, 'bin')
        os.makedirs(repo_dir)
        os.makedirs(bin_dir)
        gh_path = os.path.join(bin_dir, 'gh')
        with open(gh_path, 'w', encoding='utf-8') as f:
            f.write(gh_stub)
        os.chmod(gh_path, os.stat(gh_path).st_mode | stat.S_IXUSR)
        cfg_path = os.path.join(tmp, 'gh_cfg.json')
        log_path = os.path.join(tmp, 'gh_calls.jsonl')

        def git_run(*args: str) -> str:
            return subprocess.check_output(
                ['git', *args], cwd=repo_dir, text=True, stderr=subprocess.DEVNULL
            ).strip()

        def commit_file(rel: str, content: str, msg: str) -> str:
            full = os.path.join(repo_dir, rel)
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, 'w', encoding='utf-8') as f:
                f.write(content)
            git_run('add', rel)
            git_run('commit', '-m', msg)
            return git_run('rev-parse', 'HEAD')

        git_run('init', '-b', 'master')
        git_run('config', 'user.email', 'ci-test@example.com')
        git_run('config', 'user.name', 'CI Test')
        c0 = commit_file('README.md', 'v0\n', 'c0')
        git_run('checkout', '-b', 'side')
        s1 = commit_file('documentations/side.md', 'side\n', 's1')
        git_run('checkout', 'master')
        c1 = commit_file('README.md', 'v1\n', 'c1')
        git_run('merge', '--no-ff', '-m', 'c2 merge side', 'side')
        c2 = git_run('rev-parse', 'HEAD')
        c3 = commit_file('dokan_wix/WiXCA/CustomAction.cpp', '// wixca\n', 'c3')
        c4 = commit_file('README.md', 'v4\n', 'c4')
        c5 = commit_file('README.md', 'v5\n', 'c5')
        git_run('checkout', '--detach', c4)

        def run_resolve(
            before: str,
            cfg: dict[str, object],
            *,
            wf: str = 'codeql.yml',
            extra_args: list[str] | None = None,
            extra_env: dict[str, str] | None = None,
            use_default_flags: bool = True,
        ) -> tuple[subprocess.CompletedProcess[str], list[list[str]]]:
            with open(cfg_path, 'w', encoding='utf-8') as f:
                json.dump(cfg, f)
            if os.path.exists(log_path):
                os.remove(log_path)
            env = os.environ.copy()
            for key in (
                'GITHUB_REPOSITORY',
                'GITHUB_REF_NAME',
                'GITHUB_RUN_ID',
                'BEFORE_SHA',
                'GITHUB_EVENT_NAME',
            ):
                env.pop(key, None)
            env.update({
                'PATH': bin_dir + os.pathsep + env['PATH'],
                'GH_TOKEN': 'dummy-token',
                'MOCK_GH_CFG': cfg_path,
                'MOCK_GH_LOG': log_path,
            })
            if extra_env:
                env.update(extra_env)
            cmd = [
                'python3', classifier_abs,
                '--resolve-push-base', wf,
                '--before-sha', before,
            ]
            if use_default_flags:
                cmd.extend(['--repo', 'dokan-dev/dokany', '--branch', 'master'])
            if extra_args:
                cmd.extend(extra_args)
            proc = subprocess.run(
                cmd, cwd=repo_dir, env=env, capture_output=True, text=True, check=False
            )
            calls: list[list[str]] = []
            if os.path.exists(log_path):
                with open(log_path, encoding='utf-8') as f:
                    calls = [json.loads(line) for line in f if line.strip()]
            return proc, calls

        # Normal case: event.before itself succeeded.
        proc, calls = run_resolve(c3, {'payload': {'workflow_runs': [make_run(30, c3)]}})
        assert proc.returncode == 0 and proc.stdout.strip() == c3, (proc.stdout, proc.stderr)
        assert calls == [[
            'api',
            'repos/dokan-dev/dokany/actions/workflows/codeql.yml/runs'
            '?branch=master&event=push&status=success&per_page=50',
        ]], calls

        # Dropped middle run: C1 succeeded, C2 failed, C3 cancelled -> returns C1,
        # and classifying C1..C4 catches C3's WiXCA edit (whereas C3..C4 misses it).
        proc, _ = run_resolve(c3, {'payload': {'workflow_runs': [
            make_run(30, c3, conclusion='cancelled'),
            make_run(20, c2, conclusion='failure'),
            make_run(10, c1),
        ]}})
        assert proc.returncode == 0 and proc.stdout.strip() == c1, (proc.stdout, proc.stderr)
        for sha, expected in ((c1, 'true'), (c3, 'false'), ('', 'true')):
            got = subprocess.check_output(
                [
                    'python3', classifier_abs,
                    '--mode', 'codeql-wixca',
                    '--event', 'push',
                    '--before-sha', sha,
                ],
                cwd=repo_dir,
                text=True,
            ).strip()
            assert got == expected, (sha, got, expected)

        # Inverted API order still picks the closest first-parent ancestor.
        proc, _ = run_resolve(c3, {'payload': {'workflow_runs': [
            make_run(1, c0),
            make_run(10, c1),
        ]}})
        assert proc.returncode == 0 and proc.stdout.strip() == c1

        # Rerun after newer C5 succeeded + self_run_id exclusion + env defaults.
        proc, _ = run_resolve(
            c3,
            {'payload': {'workflow_runs': [
                make_run(50, c5),
                make_run(30, c3),
                make_run(10, c1),
            ]}},
            use_default_flags=False,
            extra_env={
                'GITHUB_REPOSITORY': 'dokan-dev/dokany',
                'GITHUB_REF_NAME': 'master',
                'GITHUB_RUN_ID': '30',
            },
        )
        assert proc.returncode == 0 and proc.stdout.strip() == c1, (proc.stdout, proc.stderr)

        # Filters out invalid/mismatched runs; accepts uppercase SHA & repo casing.
        proc, _ = run_resolve(c3, {'payload': {'workflow_runs': [
            'not-a-dict',
            make_run(31, c3, event='pull_request'),
            make_run(32, c3, status='in_progress'),
            make_run(33, c3, conclusion='skipped'),
            make_run(34, c3, head_branch='release'),
            make_run(35, c3, head_repository={'full_name': 'fork/dokany'}),
            make_run(36, 'deadbeef'),
            make_run(20, c2.upper(), head_repository={'full_name': 'Dokan-Dev/Dokany'}),
        ]}})
        assert proc.returncode == 0 and proc.stdout.strip() == c2, (proc.stdout, proc.stderr)

        # Side-branch commit S1 (2nd parent of C2) is ignored in favor of C0.
        proc, _ = run_resolve(c3, {'payload': {'workflow_runs': [
            make_run(5, s1),
            make_run(1, c0),
        ]}})
        assert proc.returncode == 0 and proc.stdout.strip() == c0

        # Fail-open (empty stdout, exit 0) on bad before_sha, repo/branch, or gh errors.
        for bad_sha in ('', '0' * 40, 'f' * 40, c5, s1):
            proc, calls = run_resolve(bad_sha, {'payload': {'workflow_runs': []}})
            assert proc.returncode == 0 and proc.stdout.strip() == '' and not calls, (bad_sha, calls)

        for bad_args in (
            ['--repo', '../dokany', '--branch', 'master'],
            ['--repo', 'dokan-dev/..', '--branch', 'master'],
            ['--repo', 'invalid', '--branch', 'master'],
            ['--repo', 'dokan-dev/dokany', '--branch', ''],
        ):
            proc, calls = run_resolve(
                c3, {'payload': {'workflow_runs': []}},
                use_default_flags=False, extra_args=bad_args,
            )
            assert proc.returncode == 0 and proc.stdout.strip() == '' and not calls, (bad_args, calls)

        for bad_cfg in (
            {'payload': {'workflow_runs': []}},
            {'payload': {'unexpected': []}},
            {'rc': 1, 'stderr': 'gh: HTTP 503\n'},
            {'raw_stdout': '{not json'},
            {'raw_stdout_hex': 'fffe7b7d'},
        ):
            proc, _ = run_resolve(c3, bad_cfg)
            assert proc.returncode == 0 and proc.stdout.strip() == '', (bad_cfg, proc.stdout)

        # Non-first-parent and non-ancestor before_sha fail open in --mode push.
        for bad_push_sha in (s1, c5):
            got = subprocess.check_output(
                [
                    'python3', classifier_abs,
                    '--mode', 'driver',
                    '--event', 'push',
                    '--before-sha', bad_push_sha,
                ],
                cwd=repo_dir,
                text=True,
            ).strip()
            assert got == 'true', (bad_push_sha, got)

        # Failed run followed by partial revert must NOT cancel out a watched
        # path in the push diff (even when an unrelated README.md edit remains).
        git_run('checkout', '-b', 'revert-case', c4)
        r_base = c4
        r_bad = commit_file('sys/create.c', '/* bad */\n', 'add driver edit')
        r_doc = commit_file('README.md', 'v4-doc\n', 'doc edit')
        git_run('rm', 'sys/create.c')
        git_run('commit', '-m', 'revert driver edit')
        assert git_run('diff', '--name-only', r_base, 'HEAD') == 'README.md'
        proc, _ = run_resolve(
            r_doc,
            {'payload': {'workflow_runs': [
                make_run(62, r_doc, conclusion='cancelled', head_branch='revert-case'),
                make_run(61, r_bad, conclusion='failure', head_branch='revert-case'),
                make_run(60, r_base, head_branch='revert-case'),
            ]}},
            wf='codeql-driver.yml',
            use_default_flags=False,
            extra_args=['--repo', 'dokan-dev/dokany', '--branch', 'revert-case'],
        )
        assert proc.returncode == 0 and proc.stdout.strip() == r_base, (proc.stdout, proc.stderr)
        for mode in ('driver', 'code', 'codeql-cpp'):
            got = subprocess.check_output(
                [
                    'python3', classifier_abs,
                    '--mode', mode,
                    '--event', 'push',
                    '--before-sha', r_base,
                ],
                cwd=repo_dir,
                text=True,
            ).strip()
            assert got == 'true', (mode, got)

        # Merge commit adding a watched file, then reverted alongside a doc edit.
        m_base = git_run('rev-parse', 'HEAD')
        git_run('checkout', '-b', 'drv-side')
        commit_file('sys/merged.c', '/* merged */\n', 'side driver')
        git_run('checkout', 'revert-case')
        git_run('merge', '--no-ff', '-m', 'merge drv-side', 'drv-side')
        git_run('rm', 'sys/merged.c')
        with open(os.path.join(repo_dir, 'README.md'), 'w', encoding='utf-8') as f:
            f.write('v4-after-merge-revert\n')
        git_run('add', 'README.md')
        git_run('commit', '-m', 'revert merged driver + doc')
        assert git_run('diff', '--name-only', m_base, 'HEAD') == 'README.md'
        got = subprocess.check_output(
            ['python3', classifier_abs, '--mode', 'driver', '--event', 'push', '--before-sha', m_base],
            cwd=repo_dir, text=True,
        ).strip()
        assert got == 'true', got

        # Renaming a watched file into an ignored doc path retains the source path.
        commit_file('sys/old.c', '/* identical content for rename detection */\n' * 10, 'add old.c')
        ren_base = git_run('rev-parse', 'HEAD')
        git_run('mv', 'sys/old.c', 'documentations/old.md')
        git_run('commit', '-m', 'rename out of sys')
        got = subprocess.check_output(
            ['python3', classifier_abs, '--mode', 'driver', '--event', 'push', '--before-sha', ren_base],
            cwd=repo_dir, text=True,
        ).strip()
        assert got == 'true', got

        # Invalid workflow filename or conflicting --mode exits 2.
        for bad_wf in ('../foo.yml', 'foo.txt', '.yml'):
            proc, calls = run_resolve(c3, {'payload': {'workflow_runs': []}}, wf=bad_wf)
            assert proc.returncode == 2 and not calls, (bad_wf, proc.returncode)
        proc, calls = run_resolve(
            c3, {'payload': {'workflow_runs': []}}, extra_args=['--mode', 'code']
        )
        assert proc.returncode == 2 and not calls


def _test_workflow_push_base_contract() -> None:
    """Checks all 5 path-filtered workflows keep push concurrency & base lookup aligned."""
    workflows = (
        'build-and-test.yml',
        'codeql.yml',
        'codeql-driver.yml',
        'sonarcloud.yml',
        'fstest-ntfs.yml',
    )
    for wf in workflows:
        text = (REPO_ROOT / '.github' / 'workflows' / wf).read_text(encoding='utf-8')
        assert "  cancel-in-progress: ${{ github.event_name == 'pull_request' }}\n" in text, wf
        m_changes = re.search(r'^  changes:\r?\n(.*?)(?=^  \S|\Z)', text, re.M | re.S)
        assert m_changes, f'Missing changes job in {wf}'
        changes_job = m_changes.group(1)
        m_perms = re.search(r'^    permissions:\r?\n((?:      [^\r\n]+\r?\n)+)', changes_job, re.M)
        assert m_perms, f'Missing changes.permissions in {wf}'
        perms = sorted(line.strip() for line in m_perms.group(1).splitlines() if line.strip())
        assert perms == ['actions: read', 'contents: read'], f'{wf}: {perms}'
        assert "fetch-depth: ${{ github.event_name == 'push' && 100 || 2 }}" in changes_job, wf
        assert "GH_TOKEN: ${{ github.event_name == 'push' && github.token || '' }}" in changes_job, wf
        assert f'--resolve-push-base {wf}' in changes_job, wf
        mode_count = changes_job.count('--mode ')
        assert mode_count >= 1, wf
        assert changes_job.count('--before-sha "$base_sha"') == mode_count, wf
        assert changes_job.count('--before-sha "$BEFORE_SHA"') == 1, wf


if __name__ == '__main__':
    sys.exit(main())
