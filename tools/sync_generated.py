#!/usr/bin/env python3
"""Copy recompiled sources into ps2xRuntime, touching only files whose contents changed.

Unchanged files keep their timestamps, so ninja only rebuilds what actually changed.
Usage: sync_generated.py <recomp_output> <runtime_src_runner> <runtime_include>
"""
import filecmp, os, shutil, sys

src, runner, include = sys.argv[1:4]
changed = removed = 0

wanted_cpp = {f for f in os.listdir(src) if f.endswith('.cpp')}
for f in os.listdir(runner):
    if f.endswith('.cpp') and f not in wanted_cpp:
        os.remove(os.path.join(runner, f)); removed += 1

for f in sorted(os.listdir(src)):
    dest_dir = runner if f.endswith('.cpp') else include if f.endswith('.h') else None
    if not dest_dir:
        continue
    s, d = os.path.join(src, f), os.path.join(dest_dir, f)
    if not os.path.exists(d) or not filecmp.cmp(s, d, shallow=False):
        shutil.copyfile(s, d); changed += 1

print(f"  {changed} file(s) changed, {removed} stale file(s) removed")
