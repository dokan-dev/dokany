#!/usr/bin/env python3
"""Unit tests for tests/bench/v2_baseline.json schema and benchmark.yml pair detection."""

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
    with open('tests/bench/v2_baseline.json', encoding='utf-8') as f:
        data = json.load(f)
    pin = data['dokan2_x64_msi']
    assert pin['url'].startswith('https://'), f"Non-HTTPS URL: {pin['url']}"
    assert re.match(r'^[0-9a-f]{64}$', pin['sha256'].lower()), f"Invalid sha256: {pin['sha256']}"
    assert re.match(r'^[A-Za-z0-9][A-Za-z0-9._-]*$', pin['filename']), f"Unsafe filename: {pin['filename']}"
    assert pin['version'] and pin['default_install_dir'], 'Missing version or default_install_dir'
    print('tests/bench/v2_baseline.json schema check passed.')

    # Validate benchmark.yml inline has_pair helper against single, pair, and corrupt JSON dirs.

    with open('.github/workflows/benchmark.yml', encoding='utf-8') as f:
        bench_wf = f.read()
    m_hp = re.search(
        r"python3 -B - \"\$json_dir\" <<'BENCH_HAS_PAIR_PY'\n(.*?)\n[ \t]*BENCH_HAS_PAIR_PY",
        bench_wf,
        re.S,
    )
    assert m_hp, 'Failed to extract BENCH_HAS_PAIR_PY heredoc from benchmark.yml'
    hp_code = textwrap.dedent(m_hp.group(1))

    def make_min_report(label):
        return {
            'schema_version': 1,
            'target': {'label': label},
            'environment': {},
            'config': {'profile': 'quick', 'seed': '0x1', 'measured_reps': 5},
            'benchmarks': [],
        }

    with tempfile.TemporaryDirectory() as tmp:
        d_single = os.path.join(tmp, 'single')
        os.makedirs(d_single)
        with open(os.path.join(d_single, 'ntfs.json'), 'w', encoding='utf-8') as f:
            json.dump(make_min_report('ntfs'), f)
        out_single = subprocess.check_output(['python3', '-B', '-', d_single], input=hp_code.encode('utf-8')).decode('utf-8').strip()
        assert out_single == 'false', f'Expected false for single target, got {out_single!r}'

        d_pair = os.path.join(tmp, 'pair')
        os.makedirs(d_pair)
        for stem in ('dokan2_memfs', 'dokan3_memfs'):
            with open(os.path.join(d_pair, f'{stem}.json'), 'w', encoding='utf-8') as f:
                json.dump(make_min_report(stem), f)
        out_pair = subprocess.check_output(['python3', '-B', '-', d_pair], input=hp_code.encode('utf-8')).decode('utf-8').strip()
        assert out_pair == 'true', f'Expected true for comparable pair, got {out_pair!r}'

        d_bad = os.path.join(tmp, 'corrupt')
        os.makedirs(d_bad)
        with open(os.path.join(d_bad, 'ntfs.json'), 'w', encoding='utf-8') as f:
            f.write('{corrupt')
        out_bad = subprocess.check_output(['python3', '-B', '-', d_bad], input=hp_code.encode('utf-8')).decode('utf-8').strip()
        assert out_bad == 'true', f'Expected true on corrupt JSON so compare_bench.py fails closed, got {out_bad!r}'
    print('benchmark.yml has_pair helper unit tests passed.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
