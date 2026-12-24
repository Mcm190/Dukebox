#!/usr/bin/env python3
"""Prepares the Windows package's compile and link step (run by tools/fetch.sh windows).

    tools/make_winlibs.py ZIG OUT_DIR

`zig cc` wraps clang and lld in a build cache, and the first link builds the C runtime from source. Under Wine
and Proton that cache fails (NtLockFile with an IO_STATUS_BLOCK is not implemented) and the link hangs. The two
tools inside zig work there. So this asks the Linux zig what it passes to them for a Windows target, and writes
  OUT_DIR/compile_x86_64_v2.args, compile_x86_64_v3.args, link.args   one argument a line; {ZIG} {LIB} {OUT} {IN}
  OUT_DIR/*.lib, dllcrt2.obj                                          the runtime, already built
app/src/builder.cpp runs `zig clang` and `zig lld-link` with them. ZIG must be the version the package ships."""
import os, pathlib, shutil, subprocess, sys, tempfile

zig, out = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve()
zig_dir = str(zig.parent)
# The same as app/src/builder.cpp's.
FLAGS = ('-std=gnu11 -O2 -g0 -w -fno-sanitize=all -fno-stack-protector -fno-strict-aliasing -fwrapv -fno-math-errno '
         '-ffp-contract=off -fvisibility=hidden').split()
shutil.rmtree(out, ignore_errors=True)
out.mkdir(parents=True)

with tempfile.TemporaryDirectory() as tmp:
    tmp = pathlib.Path(tmp).resolve()
    env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(tmp / 'cache'), ZIG_LOCAL_CACHE_DIR=str(tmp / 'cache'))

    def zig_says(switch, start, args):
        r = subprocess.run([str(zig), 'cc', '-target', 'x86_64-windows-gnu', *args], cwd=tmp, text=True,
                           env=dict(env, **{switch: '1'}), capture_output=True)
        lines = [l for l in r.stderr.splitlines() if l.startswith(start)]
        if r.returncode or not lines:
            sys.exit(f'make_winlibs: zig failed or did not show its command:\n{r.stderr[-3000:]}')
        return lines[-1].split(' ')

    for level in ('x86_64_v2', 'x86_64_v3'):
        # A different source each time, or the second comes from the cache without a command.
        (tmp / 'a.c').write_text(f'#include <math.h>\ndouble {level}(double n) {{ return sqrt(n); }}\n')
        a = zig_says('ZIG_VERBOSE_CC', f'{zig} clang a.c ', [f'-mcpu={level}', *FLAGS, '-c', 'a.c', '-o', 'a.o'])[2:]
        for name, n in (('-MD', 1), ('-MV', 1), ('-MF', 2), ('-o', 2)):
            i = a.index(name)
            del a[i:i + n]
        a = ['{IN}' if x == 'a.c' else x.replace(zig_dir, '{ZIG}') for x in a] + ['-o', '{OUT}']
        assert not any(str(tmp) in x or 'cache' in x for x in a), a
        (out / f'compile_{level}.args').write_text('\n'.join(a) + '\n')

    a = zig_says('ZIG_VERBOSE_LINK', 'lld-link ', ['-shared', '-s', '-o', 'a.dll', 'a.o', '-lm'])[1:]
    link = []
    for x in a:
        p = tmp / x
        if x == 'a.o':
            link.append('{IN}')
        elif x.startswith('-OUT:'):
            link.append('-OUT:{OUT}')
        elif x.startswith('-IMPLIB:'):
            continue
        elif not x.startswith('-'):
            assert p.is_file() and not (out / p.name).exists(), x
            shutil.copy(p, out / p.name)
            link.append('{LIB}/' + p.name)
        else:
            link.append(x)
    (out / 'link.args').write_text('\n'.join(link) + '\n')
print(f'{out}: {sum(f.stat().st_size for f in out.iterdir()) / 1e6:.1f} MB')
