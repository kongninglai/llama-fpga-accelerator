#!/usr/bin/env python3
"""Cross-build default llama targets and package a local autograder rehearsal."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]


def sha256(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def build_env():
    env = dict(os.environ)
    for key in list(env):
        if key.startswith(('GGML_', 'LLAMA_', 'Q3_', 'CMAKE_')) or key in (
                'CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'CPPFLAGS', 'LDFLAGS'):
            env.pop(key)
    return env


def run(command, log, env):
    print('+', ' '.join(map(str, command)), flush=True)
    with log.open('w') as out:
        with subprocess.Popen(list(map(str, command)), env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True) as proc:
            for line in proc.stdout:
                print(line, end='', flush=True)
                out.write(line)
            rc = proc.wait()
    if rc:
        raise RuntimeError(f'Command failed ({rc}); retained log: {log}')


def check_cache(path):
    cache = {}
    for line in path.read_text().splitlines():
        if not line or line.startswith(('#', '//')) or '=' not in line:
            continue
        key, value = line.split('=', 1)
        cache[key.split(':', 1)[0]] = value
    expected = {
        'CMAKE_BUILD_TYPE': 'Release',
        'GGML_CPU_GEMV_Q3': 'ON', 'GGML_CPU': 'ON',
        'GGML_CPU_ARM_ARCH': 'armv8-a', 'BUILD_SHARED_LIBS': 'OFF',
        'GGML_BACKEND_DL': 'OFF', 'GGML_CPU_ALL_VARIANTS': 'OFF',
        'GGML_CPU_REPACK': 'OFF', 'GGML_OPENMP': 'OFF', 'GGML_NATIVE': 'OFF',
        'GGML_BLAS': 'OFF', 'GGML_LLAMAFILE': 'OFF',
        'LLAMA_BUILD_SERVER': 'ON', 'LLAMA_BUILD_TOOLS': 'ON',
    }
    bad = [f'{k}={cache.get(k)!r}, expected {v}' for k, v in expected.items() if cache.get(k) != v]
    if bad:
        raise RuntimeError('Default configuration is not the submission configuration:\n' +
                           '\n'.join(bad) + '\nFix source/toolchain defaults, not extra build flags.')
    return {key: cache[key] for key in expected}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('toolchain', type=Path)
    parser.add_argument('zip_path', type=Path, help='new output ZIP; existing files are not overwritten')
    parser.add_argument('--cmake', default='/usr/bin/cmake')
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--hardware', type=Path,
                        default=REPO / 'hls/gemv-q3/impl-q6/200hls-at-250mhz-v31-retry')
    parser.add_argument('--module', type=Path, default=REPO / 'hal/gemv-q3/q3_drv.ko')
    parser.add_argument('--dtbo', type=Path, default=REPO / 'hal/gemv-q3/build/gemv-q3.dtbo')
    args = parser.parse_args()
    output, toolchain = args.zip_path.resolve(), args.toolchain.resolve()
    if output.exists() or not toolchain.is_file() or args.jobs < 1:
        parser.error('Use a new ZIP path, an existing toolchain file and positive job count.')
    if REPO in output.parents:
        parser.error('Place the ZIP outside the development repository so previous packages/logs are not staged.')
    cmake = shutil.which(args.cmake)
    if not cmake:
        parser.error('CMake not found; use --cmake /path/to/cmake (>= 3.18).')
    output.parent.mkdir(parents=True, exist_ok=True)
    # Retain logs outside the temporary source/build directories even on failure.
    logs = output.with_suffix('.logs')
    logs.mkdir()
    env = build_env()
    with tempfile.TemporaryDirectory(prefix='q3-rehearsal-', dir='/tmp') as temp:
        work = Path(temp)
        source, build = work / 'submission', work / 'build'
        run([sys.executable, HERE / 'stage_submission.py', source,
             '--hardware', args.hardware.resolve(), '--module', args.module.resolve(),
             '--dtbo', args.dtbo.resolve()], logs / 'stage.log', env)
        # Only the normal cross toolchain is passed. All feature choices come from source.
        run([cmake, '-S', source, '-B', build, '-DCMAKE_TOOLCHAIN_FILE=' + str(toolchain)],
            logs / 'configure.log', env)
        defaults = check_cache(build / 'CMakeCache.txt')
        run([cmake, '--build', build, '--target', 'llama-cli', 'llama-server',
             '--parallel', str(args.jobs)], logs / 'build.log', env)
        (source / 'bin').mkdir(exist_ok=True)
        for name in ('llama-cli', 'llama-server'):
            binary = build / 'bin' / name
            with binary.open('rb') as f:
                header = f.read(20)
            if header[:6] != b'\x7fELF\x02\x01' or int.from_bytes(header[18:20], 'little') != 183:
                raise RuntimeError(f'{binary} is not little-endian ELF64 AArch64')
            shutil.copy2(binary, source / 'bin' / name)
        shutil.copy2(HERE / 'test_autograder_onboard.py', source / 'test_autograder_onboard.py')
        shutil.copytree(logs, source / 'local-build-logs')
        (source / 'local-build-logs/defaults.json').write_text(json.dumps(defaults, indent=2) + '\n')
        shutil.copy2(toolchain, source / 'local-build-logs/toolchain.cmake.txt')
        # Integrity inventory is separate from the course's submission.json schema.
        inventory = {p.relative_to(source).as_posix(): sha256(p)
                     for p in sorted(source.rglob('*')) if p.is_file()}
        (source / 'package-sha256.json').write_text(json.dumps(inventory, indent=2) + '\n')
        # Exclusive creation prevents replacing another package if a concurrent build finished.
        with zipfile.ZipFile(output, 'x', zipfile.ZIP_DEFLATED) as archive:
            for p in sorted(source.rglob('*')):
                if p.is_file():
                    archive.write(p, p.relative_to(source).as_posix())
    print(f'Package: {output}\nBuild logs: {logs}')
    print('Includes existing .ko/.dtbo, matching bit/HWH, source, and fresh CLI/server binaries.')
    print('The kernel module, DTBO and hardware were not rebuilt. No benchmark was run.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))
