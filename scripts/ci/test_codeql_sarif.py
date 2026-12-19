#!/usr/bin/env python3
"""Unit tests for codeql-driver.yml SARIF path normalization and scripts/ci/filter_codeql_sarif.py."""

from __future__ import annotations


import json
import os
import re
import subprocess
import tempfile
import textwrap
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    os.chdir(REPO_ROOT)
    with open('.github/workflows/codeql-driver.yml', encoding='utf-8') as f:
        workflow = f.read()

    m = re.search(
        r"\$py = @'\n(.*?)\n[ \t]*'@(?:\r?\n|\Z)",
        workflow,
        re.S,
    )
    assert m, 'Failed to extract SARIF normalizer heredoc from codeql-driver.yml'
    normalizer = textwrap.dedent(m.group(1))

    sample = {
        'version': '2.1.0',
        'runs': [{
            'tool': {
                'extensions': [{
                    'locations': [{'uri': 'file:///C:/Users/runneradmin/.codeql/packages/qlpack.yml'}],
                }],
            },
            'artifacts': [
                {'location': {'uri': 'dokan.h', 'uriBaseId': '%SRCROOT%', 'index': 0}},
                {'location': {'uri': 'util/log.c', 'uriBaseId': '%SRCROOT%', 'index': 1}},
                {'location': {'uri': 'sys/already.c', 'uriBaseId': '%SRCROOT%', 'index': 2}},
                {'location': {'uri': '../dokan/public.h', 'uriBaseId': '%SRCROOT%', 'index': 3}},
            ],
            'results': [{
                'ruleId': 'cpp/drivers/wdk-deprecated-api',
                'locations': [{
                    'physicalLocation': {
                        'artifactLocation': {'uri': 'dokan.h', 'uriBaseId': '%SRCROOT%', 'index': 0},
                    },
                }],
                'relatedLocations': [{
                    'physicalLocation': {
                        'artifactLocation': {'uri': 'util/log.c', 'uriBaseId': '%SRCROOT%', 'index': 1},
                    },
                }],
            }],
        }],
    }

    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, 'in.sarif')
        dst = os.path.join(tmp, 'out.sarif')
        with open(src, 'w', encoding='utf-8') as f:
            json.dump(sample, f)
        subprocess.run(['python3', '-', src, dst], input=normalizer.encode('utf-8'), check=True)
        with open(dst, encoding='utf-8') as f:
            out = json.load(f)

    run = out['runs'][0]
    assert run['tool']['extensions'][0]['locations'][0]['uri'].startswith('file:///')
    assert [a['location']['uri'] for a in run['artifacts']] == [
        'sys/dokan.h', 'sys/util/log.c', 'sys/already.c', '../dokan/public.h',
    ]
    assert run['results'][0]['locations'][0]['physicalLocation']['artifactLocation']['uri'] == 'sys/dokan.h'
    assert run['results'][0]['relatedLocations'][0]['physicalLocation']['artifactLocation']['uri'] == 'sys/util/log.c'
    print('codeql-driver.yml SARIF path normalizer unit tests passed.')

    with open('.github/workflows/codeql.yml', encoding='utf-8') as f:
        codeql_wf = f.read()

    assert (
        r'& python .\scripts\ci\filter_codeql_sarif.py --src-dir $srcDir --dst-dir $dstDir '
        '--ignore-prefix packages/ --ignore-prefix samples/dokan_memfs/spdlog/'
    ) in codeql_wf, 'analyze-cpp is missing expected filter_codeql_sarif.py invocation'
    assert (
        r'& python .\scripts\ci\filter_codeql_sarif.py --src-dir $srcDir --dst-dir $dstDir '
        '--ignore-prefix dokan_wix/packages/'
    ) in codeql_wf, 'analyze-wixca is missing expected filter_codeql_sarif.py invocation'

    codeql_sample = {
        'version': '2.1.0',
        'runs': [{
            'results': [
                {
                    'ruleId': 'cpp/keep-dokan',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'dokan/create.c'}}}],
                },
                {
                    'ruleId': 'cpp/keep-memfs',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'samples/dokan_memfs/memfs.cpp'}}}],
                },
                {
                    'ruleId': 'cpp/keep-no-loc',
                    'locations': [],
                },
                {
                    'ruleId': 'cpp/drop-spdlog',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'samples/dokan_memfs/spdlog/include/spdlog/fmt/bundled/core.h'}}}],
                },
                {
                    'ruleId': 'cpp/drop-spdlog-backslash',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': '.\\Samples\\dokan_memfs\\spdlog\\include\\spdlog\\spdlog.h'}}}],
                },
                {
                    'ruleId': 'cpp/drop-wdk-packages',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'packages/Microsoft.Windows.WDK.x64/c/Include/km/wdm.h'}}}],
                },
            ],
        }],
    }

    with tempfile.TemporaryDirectory() as tmp:
        src_dir = os.path.join(tmp, 'in')
        dst_dir = os.path.join(tmp, 'out')
        os.makedirs(src_dir)
        with open(os.path.join(src_dir, 'cpp.sarif'), 'w', encoding='utf-8') as f:
            json.dump(codeql_sample, f)
        subprocess.run(
            [
                'python3', '-B', 'scripts/ci/filter_codeql_sarif.py',
                '--src-dir', src_dir,
                '--dst-dir', dst_dir,
                '--ignore-prefix', 'packages/',
                '--ignore-prefix', 'samples/dokan_memfs/spdlog/',
            ],
            check=True,
        )
        with open(os.path.join(dst_dir, 'cpp.sarif'), encoding='utf-8') as f:
            filtered = json.load(f)

    kept_rules = [r['ruleId'] for r in filtered['runs'][0]['results']]
    assert kept_rules == ['cpp/keep-dokan', 'cpp/keep-memfs', 'cpp/keep-no-loc'], f'Unexpected kept rules: {kept_rules}'

    wixca_sample = {
        'version': '2.1.0',
        'runs': [{
            'results': [
                {
                    'ruleId': 'cpp/keep-wixca',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'dokan_wix/WiXCA/CustomAction.cpp'}}}],
                },
                {
                    'ruleId': 'cpp/drop-wix-pkg',
                    'locations': [{'physicalLocation': {'artifactLocation': {'uri': '.\\dokan_wix\\packages\\WixToolset.WcaUtil.5.0.1\\build\\native\\include\\wcautil.h'}}}],
                },
            ],
        }],
    }
    with tempfile.TemporaryDirectory() as tmp:
        src_dir = os.path.join(tmp, 'in')
        dst_dir = os.path.join(tmp, 'out')
        os.makedirs(src_dir)
        with open(os.path.join(src_dir, 'wixca.sarif'), 'w', encoding='utf-8') as f:
            json.dump(wixca_sample, f)
        subprocess.run(
            [
                'python3', '-B', 'scripts/ci/filter_codeql_sarif.py',
                '--src-dir', src_dir,
                '--dst-dir', dst_dir,
                '--ignore-prefix', 'dokan_wix/packages/',
            ],
            check=True,
        )
        with open(os.path.join(dst_dir, 'wixca.sarif'), encoding='utf-8') as f:
            wixca_filtered = json.load(f)
    wixca_kept = [r['ruleId'] for r in wixca_filtered['runs'][0]['results']]
    assert wixca_kept == ['cpp/keep-wixca'], f'Unexpected WiXCA kept rules: {wixca_kept}'

    # Empty input directory and empty normalized prefix fail cleanly.
    with tempfile.TemporaryDirectory() as tmp:
        empty_in = os.path.join(tmp, 'empty')
        os.makedirs(empty_in)
        res_empty = subprocess.run(
            ['python3', '-B', 'scripts/ci/filter_codeql_sarif.py', '--src-dir', empty_in, '--dst-dir', os.path.join(tmp, 'out'), '--ignore-prefix', 'packages/'],
            capture_output=True, text=True, check=False,
        )
        assert res_empty.returncode != 0
        with open(os.path.join(empty_in, 'a.sarif'), 'w', encoding='utf-8') as f:
            json.dump(wixca_sample, f)
        res_blank = subprocess.run(
            ['python3', '-B', 'scripts/ci/filter_codeql_sarif.py', '--src-dir', empty_in, '--dst-dir', os.path.join(tmp, 'out2'), '--ignore-prefix', './'],
            capture_output=True, text=True, check=False,
        )
        assert res_blank.returncode != 0
    print('scripts/ci/filter_codeql_sarif.py unit tests passed.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
