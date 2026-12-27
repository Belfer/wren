#!/usr/bin/env python
# Runs every test through bin/wren_test_aot with WREN_AOT_STATS set and reports
# how much of each ran as native code. Use after building wren_test_aot.
#
#   python util/aot_coverage.py [--suffix=_d] [path-prefix]
#
# Exits non-zero if any compiled module was rejected at attach time or native
# code handed a frame back to the interpreter.

from argparse import ArgumentParser
from os import environ, walk
from os.path import dirname, join, realpath, relpath
import platform
import re
import subprocess
import sys

parser = ArgumentParser()
parser.add_argument('--suffix', default='')
parser.add_argument('--list', action='store_true',
                    help='list the tests that never entered native code')
parser.add_argument('prefix', nargs='?', default='test')
args = parser.parse_args()

WREN_DIR = dirname(dirname(realpath(__file__)))
APP = join(WREN_DIR, 'bin', 'wren_test_aot' + args.suffix)
if platform.system() == 'Windows':
  APP += '.exe'

STATS = re.compile(r'\[aot\] modules=(\d+) functions=(\d+) rejected=(\d+) '
                   r'entries=(\d+) fallbacks=(\d+)')

# Tests where native code is meant to hand frames to the interpreter: while the
# debugger's line hook is on, the interpreter runs the frames (see
# WREN_AOT_DEBUG_CHECK in src/vm/wren_aot.h).
EXPECTED_FALLBACKS = {
  'test/api/debugger.wren',
}

env = dict(environ)
env['WREN_AOT_STATS'] = '1'

tests = []
for root, _, files in walk(join(WREN_DIR, 'test')):
  for name in files:
    path = relpath(join(root, name), WREN_DIR).replace('\\', '/')
    if name.endswith('.wren') and path.startswith(args.prefix):
      if '/benchmark/' in path:
        continue
      tests.append(path)
tests.sort()

totals = [0, 0, 0, 0, 0]
reported = 0
no_native = []
problems = []
for path in tests:
  try:
    result = subprocess.run([APP, path], cwd=WREN_DIR, env=env, timeout=60,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
  except subprocess.TimeoutExpired:
    problems.append((path, 'timeout'))
    continue
  match = STATS.search(result.stderr.decode('utf-8', 'replace'))
  if match is None:
    # Compile errors and some API tests exit before reporting.
    continue
  reported += 1
  values = [int(v) for v in match.groups()]
  for i in range(5):
    totals[i] += values[i]
  modules, functions, rejected, entries, fallbacks = values
  if rejected or (fallbacks and path not in EXPECTED_FALLBACKS):
    problems.append((path, 'rejected=%d fallbacks=%d' % (rejected, fallbacks)))
  if entries == 0:
    no_native.append(path)

print('tests run: %d, reported stats: %d' % (len(tests), reported))
print('modules attached: %d, functions attached: %d, rejected: %d' %
      (totals[0], totals[1], totals[2]))
print('native entries: %d, interpreter fallbacks: %d' % (totals[3], totals[4]))
if no_native:
  # wren_aot skips modules that don't compile, so tests that expect a compile
  # error land here.
  print('tests that never entered native code: %d' % len(no_native))
  if args.list:
    for path in no_native:
      print('  ' + path)
for path, problem in problems:
  print('PROBLEM %s: %s' % (path, problem))
sys.exit(1 if problems else 0)
