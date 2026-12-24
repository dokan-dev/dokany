#!/usr/bin/env python3
"""Unit tests for scripts/ci/classify_changes.py changed-path classification modes."""

from __future__ import annotations


import os
import subprocess
import tempfile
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

    # --mode code (build-and-test.yml)
    assert classify('code', ['README.md', 'AGENTS.md', 'RELEASING.md', 'CONTRIBUTING.md', 'documentations/mainpage.md', 'tests/fstest/CONFORMANCE_GAPS.md', 'tests/ifstest/baselines/schema.md', 'tests/driver_test/README.md']) == 'false'
    assert classify('code', ['scripts/build_and_release.ps1']) == 'true'
    assert classify('code', ['scripts/sign.ps1']) == 'true'
    assert classify('code', ['chocolatey/package.ps1']) == 'true'
    assert classify('code', ['dokan_wix/dokan.ddf']) == 'true'
    assert classify('code', ['tests/driver_test/KNOWN_ISSUES.md']) == 'true'
    assert classify('code', ['samples/dokan_memfs/README.md', 'scripts/ci/README.md', '.clang-format', 'license.mit.txt']) == 'false'
    assert classify('code', ['.github/workflows/codeql.yml', '.github/workflows/codeql-driver.yml', '.github/workflows/docs.yml', '.github/workflows/sonarcloud.yml', '.github/workflows/benchmark.yml', '.github/dependabot.yml']) == 'false'
    assert classify('code', ['tests/bench/README.md', 'tests/bench/schema.md']) == 'false'
    assert classify('code', ['tests/bench/src/main.cpp']) == 'true'
    assert classify('code', ['tests/bench/scripts/compare_bench.py']) == 'true'
    assert classify('code', ['tests/bench/v2_baseline.json']) == 'true'
    assert classify('code', ['scripts/run_bench.ps1']) == 'true'
    assert classify('code', ['CHANGELOG.md']) == 'true'
    assert classify('code', ['tests/fstest/LICENSE']) == 'true'
    assert classify('code', ['tests/fstest/baselines/dokan_memfs.json']) == 'true'
    assert classify('code', ['tests/ifstest/baselines/dokan_memfs.json']) == 'true'
    assert classify('code', ['scripts/ci/summarize_vm_results.py']) == 'true'
    assert classify('code', ['README.md', 'sys/create.c']) == 'true'
    assert classify('code', ['.github/workflows/build-and-test.yml']) == 'true'
    assert classify('code', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
    assert classify('code', ['scripts/ci/classify_changes.py']) == 'true'
    assert classify('code', ['tests/driver_test/src/main.cpp']) == 'true'
    assert classify('code', ['tests/driver_test/baselines/dokan_driver.json']) == 'true'
    assert classify('code', ['tests/sys_core/CMakeLists.txt']) == 'true'
    assert classify('code', ['tests/sys_core/irp_math_test.cpp']) == 'true'
    assert classify('code', ['tests/sys_core/README.md']) == 'false'
    assert classify('code', ['sys/tools/ci_hygiene_check.py']) == 'true'
    assert classify('code', ['scripts/cmake_test_helper.ps1']) == 'true'
    assert classify('code', []) == 'true'  # fail-open on empty diff

    # --mode sonar (sonarcloud.yml)
    assert classify('sonar', ['README.md', 'AGENTS.md', 'RELEASING.md', 'CHANGELOG.md', 'documentations/mainpage.md']) == 'false'
    assert classify('sonar', ['tests/fstest/core/foo.cpp', 'tests/driver_test/src/main.cpp', 'tests/sys_core/irp_math_test.cpp', 'tests/bench/src/main.cpp', 'tests/bench/README.md', 'tests/bench/schema.md', 'sys/tools/ci_hygiene_check.py', 'tests/ifstest/baselines/dokan_memfs.json', 'tests/ifstest/baselines/schema.md', 'scripts/ci/classify_changes.py', 'scripts/ci/summarize_vm_results.py', '.github/actions/setup-qemu-kvm/action.yml']) == 'false'
    assert classify('sonar', ['.github/workflows/build-and-test.yml', '.github/workflows/cleanup-pr-caches.yml', '.github/workflows/codeql.yml', '.github/workflows/codeql-driver.yml', '.github/workflows/benchmark.yml']) == 'false'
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
        'dokan/dokan.h',
        'dokan/dokanc.h',
        'dokan/dokani.h',
        'dokan/dokan_dir_list.h',
        'dokan/dokan_event_result.c',
        'dokan/dokan_filename.h',
        'dokan/dokan_filename.c',
        'dokan/dokan_pool.h',
        'dokan/dokan_vector.h',
        'dokan/fileinfo.h',
        'dokan/list.h',
        'dokan/security.c',
        'sys/public.h',
        'sys/core/core_types.h',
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

        for mode in ('code', 'driver', 'sonar', 'fstest', 'fstest-build', 'codeql-cpp', 'codeql-wixca', 'codeql-fstest', 'codeql-driver-test', 'codeql-python', 'codeql-actions'):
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

    print('scripts/ci/classify_changes.py unit tests passed.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
