#!/usr/bin/env python3
# Checks the AOT type analysis against the "// types:" comments in
# test/aot/types. Each comment lists kinds of named locals ("name=kind") that
# wren_aot --dump-types must report before the first instruction of that line.
# A local listed as "any" must not appear (nothing known).
#
#   python util/aot_types.py [--suffix=_d]

import argparse
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))

parser = argparse.ArgumentParser()
parser.add_argument('--suffix', default='')
args = parser.parse_args()

tool = os.path.join(ROOT, 'bin', 'wren_aot' + args.suffix)
if sys.platform == 'win32':
    tool += '.exe'

test_dir = os.path.join(ROOT, 'test', 'aot', 'types')
failures = 0
checks = 0

for name in sorted(os.listdir(test_dir)):
    if not name.endswith('.wren'):
        continue
    path = os.path.join(test_dir, name)
    with tempfile.TemporaryDirectory() as tmp:
        out = subprocess.run([tool, '--dump-types', '-o', os.path.join(tmp, 'out'), path],
                             capture_output=True, text=True)
    if out.returncode != 0:
        print('FAIL %s: wren_aot exited with %d\n%s' % (name, out.returncode, out.stderr))
        failures += 1
        continue

    # First dump line for each source line: {local: kind}.
    seen = {}
    for line in out.stdout.splitlines():
        m = re.match(r'\s+@\d+\s+line (\d+)\s+\S+\s+\|(.*)$', line)
        if not m:
            continue
        number = int(m.group(1))
        if number in seen:
            continue
        facts = {}
        for item in m.group(2).split():
            local, kind = item.split('=', 1)
            facts[local] = kind
        seen[number] = facts

    with open(path) as f:
        for number, text in enumerate(f, 1):
            m = re.search(r'// types: (.*)$', text)
            if not m:
                continue
            if number not in seen:
                print('FAIL %s:%d: no instruction on this line' % (name, number))
                failures += 1
                continue
            for item in m.group(1).split():
                local, want = item.split('=', 1)
                got = seen[number].get(local, 'any')
                checks += 1
                if got != want:
                    print('FAIL %s:%d: %s is %s, expected %s' % (name, number, local, got, want))
                    failures += 1

print('%d checks, %d failures' % (checks, failures))
sys.exit(1 if failures else 0)
