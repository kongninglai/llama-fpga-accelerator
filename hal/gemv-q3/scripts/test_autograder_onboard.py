#!/usr/bin/env python3
"""Unpack a rehearsal ZIP, load hardware/driver, and run the unmodified course suite."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import shutil
import signal
import stat
import subprocess
import sys
import threading
import time
import zipfile


def sha256(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def safe_name(name):
    parts = PurePosixPath(name).parts
    if not parts or name.startswith('/') or '\\' in name or '..' in parts:
        raise ValueError('Unsafe package path: ' + name)
    return Path(*parts)


def extract(archive, dest):
    if dest.exists():
        raise ValueError('Extraction directory already exists; use a new directory.')
    with zipfile.ZipFile(archive) as z:
        seen = set()
        entries = z.infolist()
        for entry in entries:
            name = safe_name(entry.filename)
            kind = stat.S_IFMT(entry.external_attr >> 16)
            if name in seen or kind not in (0, stat.S_IFREG, stat.S_IFDIR):
                raise ValueError('Duplicate or non-regular ZIP entry: ' + entry.filename)
            seen.add(name)
        if sum(e.file_size for e in entries) > 4 * 1024**3:
            raise ValueError('Package exceeds the 4 GiB extraction limit.')
        dest.mkdir(parents=True)
        if shutil.disk_usage(dest).free < sum(e.file_size for e in entries) + 50 * 1024**2:
            raise ValueError('Insufficient space for package extraction.')
        for entry in entries:
            p = dest / safe_name(entry.filename)
            if entry.is_dir():
                p.mkdir(parents=True, exist_ok=True)
                continue
            p.parent.mkdir(parents=True, exist_ok=True)
            with z.open(entry) as src, p.open('xb') as out:
                shutil.copyfileobj(src, out)
            p.chmod(0o755 if entry.external_attr >> 16 & 0o111 else 0o644)


def verify_package(root):
    inventory = json.loads((root / 'package-sha256.json').read_text())
    files = {p.relative_to(root).as_posix() for p in root.rglob('*') if p.is_file()}
    if files != set(inventory) | {'package-sha256.json'}:
        raise ValueError('Package contents do not match the checksum inventory.')
    for name, expected in inventory.items():
        if sha256(root / safe_name(name)) != expected:
            raise ValueError('Package SHA-256 mismatch: ' + name)
    submission = json.loads((root / 'submission.json').read_text())
    if submission['schema_version'] != 1:
        raise ValueError('Unsupported submission schema version.')
    for group, keys in [('bitstream', ('bitstream', 'hwh')), ('kernel', ('module', 'devicetree'))]:
        for key in keys:
            name = submission[group][key + '_path']
            if sha256(root / safe_name(name)) != submission[group][key + '_sha256']:
                raise ValueError('submission.json SHA-256 mismatch: ' + name)
    return submission


def runtime_env():
    env = dict(os.environ)
    for name in list(env):
        if name.startswith(('GGML_', 'LLAMA_', 'Q3_', 'OMP_', 'OPENBLAS_', 'MKL_')):
            del env[name]
    return env


def check_cpu():
    # The stock harness uses os.cpu_count() for its own -t/-tb arguments.
    if os.cpu_count() != 1:
        raise ValueError('Require exactly one online CPU. Configure the course board limits first; '
                         'no --threads/taskset override will be added.')
    cpus = os.sched_getaffinity(0)
    if len(cpus) != 1:
        raise ValueError('Expected exactly one allowed online CPU.')
    core = next(iter(cpus))
    frequency = Path(f'/sys/devices/system/cpu/cpu{core}/cpufreq/scaling_cur_freq').read_text().strip()
    if frequency != '299999':
        raise ValueError(f'CPU {core} reports {frequency} kHz; configure 299999 kHz before testing.')
    return {'online_cpus': os.cpu_count(), 'core': core, 'frequency_khz': int(frequency)}


def stop_packaged_server(binary):
    # ManagedServer starts a separate process group. If interrupted during its
    # __enter__, it may not clean up. Only stop this fresh package's executable.
    def matches(exe):
        try:
            return exe.resolve(strict=True) == binary
        except (OSError, RuntimeError):
            return False
    processes = [p for p in Path('/proc').glob('[0-9]*/exe') if matches(p)]
    for exe in processes:
        try:
            os.kill(int(exe.parent.name), signal.SIGTERM)
        except ProcessLookupError:
            pass
    deadline = time.monotonic() + 10
    while any(matches(p) for p in processes) and time.monotonic() < deadline:
        time.sleep(0.1)
    for exe in processes:
        if matches(exe):
            try:
                os.kill(int(exe.parent.name), signal.SIGKILL)
            except ProcessLookupError:
                pass


def run_logged(command, path, env, cwd=None, limit=None, temp_logs=None):
    print('+', ' '.join(map(str, command)), flush=True)
    held_logs = {}
    interrupted = False
    with path.open('wb') as log:
        proc = subprocess.Popen(list(map(str, command)), env=env, cwd=cwd,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                start_new_session=True)
        def tee():
            for line in proc.stdout:
                log.write(line)
                log.flush()
                print(line.decode('utf-8', errors='replace'), end='', flush=True)
        reader = threading.Thread(target=tee, daemon=True)
        reader.start()
        started = time.monotonic()
        try:
            while proc.poll() is None:
                # The stock harness unlinks successful server logs. Hold a read fd
                # so the final log can be saved without modifying the harness.
                if temp_logs:
                    for p in temp_logs.glob('llama-server-*.log'):
                        if p not in held_logs:
                            try:
                                held_logs[p] = p.open('rb')
                            except FileNotFoundError:
                                pass
                if limit and time.monotonic() - started >= limit:
                    raise TimeoutError(f'Benchmark exceeded {limit} seconds.')
                time.sleep(0.5)
        except (KeyboardInterrupt, TimeoutError):
            interrupted = True
            # SIGINT lets benchmark.py leave ManagedServer and stop its server,
            # which lives in a separate process group.
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGINT)
                try:
                    proc.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
                    print('Harness forced to stop; inspect remaining server processes before reuse.')
            raise
        finally:
            reader.join(timeout=5)
            if not reader.is_alive():
                proc.stdout.close()
            for original, handle in held_logs.items():
                with handle, (path.parent / original.name).open('wb') as out:
                    shutil.copyfileobj(handle, out)
            if interrupted:
                print('Hardware remains loaded; no forced module/overlay removal was attempted.')
        if proc.returncode:
            raise RuntimeError(f'Command failed ({proc.returncode}); inspect {path}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('zip_path', type=Path)
    parser.add_argument('model', type=Path, help='existing board GGUF matching submission.json')
    parser.add_argument('benchmark', type=Path, help='course benchmark.py, with its data/dependencies')
    parser.add_argument('destination', type=Path, help='new extraction directory, e.g. /opt/q3-rehearsal-01')
    args = parser.parse_args()
    if os.geteuid() != 0 or platform.machine().lower() not in ('aarch64', 'arm64'):
        parser.error('Run as root on the Ultra96 ARM64 board.')
    archive, model, benchmark, dest = [p.resolve() for p in
                                     (args.zip_path, args.model, args.benchmark, args.destination)]
    if not all(p.is_file() for p in (archive, model, benchmark)):
        parser.error('Missing ZIP, model or benchmark.py.')
    before = check_cpu()
    extract(archive, dest)
    submission = verify_package(dest)
    if sha256(model) != submission['model']['sha256']:
        raise ValueError('GGUF differs from submission.json; hardware has not been changed.')
    logs = dest / 'test-results'
    logs.mkdir()
    (logs / 'before.json').write_text(json.dumps(before, indent=2) + '\n')
    env = runtime_env()
    loader = dest / 'accelerator/hal/gemv-q3/load.py'
    # Source only the installed board runtime environment for PYNQ discovery.
    # These are deployment paths, not accelerator/server feature overrides.
    shell = '''set -e
for setup in /etc/profile.d/pynq_venv.sh /etc/profile.d/xrt_setup.sh; do
    if [ -f "$setup" ]; then source "$setup"; fi
done
if [ ! -f /etc/profile.d/xrt_setup.sh ] && [ -f /opt/xilinx/xrt/setup.sh ]; then
    source /opt/xilinx/xrt/setup.sh
fi
exec /usr/local/share/pynq-venv/bin/python3 "$@"
'''
    run_logged(['bash', '-c', shell, 'q3-loader', loader,
                '--bitstream', dest / safe_name(submission['bitstream']['bitstream_path']),
                '--module', dest / safe_name(submission['kernel']['module_path']),
                '--dtbo', dest / safe_name(submission['kernel']['devicetree_path'])],
               logs / 'load.log', env)
    # load.py uses exactly insmod <module>; verify the resulting defaults.
    parameters = {name: (Path('/sys/module/q3_drv/parameters') / name).read_text().strip()
                  for name in ('max_pin_mb', 'copy_fallback', 'cache_output')}
    (logs / 'driver-defaults.json').write_text(json.dumps(parameters, indent=2) + '\n')
    if parameters['max_pin_mb'] != '1024' or any(parameters[k] not in ('Y', '1')
                                               for k in ('copy_fallback', 'cache_output')):
        raise ValueError('Loaded driver does not have the expected zero-argument defaults.')
    check_cpu()
    temporary_logs = logs / 'temporary'
    temporary_logs.mkdir()
    env['TMPDIR'] = str(temporary_logs)
    command = [sys.executable, benchmark, '--llama-server', dest / 'bin/llama-server', '--model', model]
    (logs / 'benchmark-command.json').write_text(json.dumps(list(map(str, command)), indent=2) + '\n')
    started = time.monotonic()
    try:
        run_logged(command, logs / 'benchmark.log', env, cwd=benchmark.parent,
                   limit=1800, temp_logs=temporary_logs)
    finally:
        stop_packaged_server(dest / 'bin/llama-server')
        (logs / 'elapsed-seconds.txt').write_text(f'{time.monotonic() - started:.3f}\n')
        with (logs / 'dmesg.txt').open('w') as log:
            subprocess.run(['dmesg'], stdout=log, stderr=subprocess.STDOUT)
    (logs / 'after.json').write_text(json.dumps(check_cpu(), indent=2) + '\n')
    print(f'Benchmark exited successfully. Review scores/errors in {logs}/benchmark.log.')
    print('Retained server logs show registrations and FPGA completion counts. '
          'A zero benchmark exit code alone is not an accuracy or acceleration pass.')


if __name__ == '__main__':
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, KeyError, RuntimeError, TimeoutError, zipfile.BadZipFile) as exc:
        sys.exit(str(exc))
