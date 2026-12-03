#!/usr/bin/env python3
"""Stage attribution from existing Q3 CSVs; no claim of measured DDR utilization."""
import csv
import json
import statistics
import sys
from collections import defaultdict
from pathlib import Path


STAGES = ('copy_in_ns', 'program_ns', 'wait_ns', 'copy_out_ns')


def rows(path):
    with path.open(newline='') as stream:
        return list(csv.DictReader(stream))


def job_summary(data):
    good = [r for r in data if int(r.get('rc', 0)) == 0]
    if not good:
        return 'no successful jobs'
    wall = sum(int(r['wall_ns']) for r in good)
    if not wall:
        return 'zero measured wall time'
    stages = {k: sum(int(r[k]) for r in good) for k in STAGES}
    payload = sum(int(r['weight_bytes']) for r in good)
    wait = stages['wait_ns']
    pieces = [f'{k[:-3]}={100*v/wall:.1f}%' for k, v in stages.items()]
    pieces.append(f'other={100*(wall-sum(stages.values()))/wall:.1f}%')
    return (f'{len(good)} jobs; mean ioctl={wall/len(good)/1e6:.3f} ms; ' +
            ', '.join(pieces) + f'; payload/ioctl={payload/wall:.3f} GB/s; ' +
            (f'payload/wait={payload/wait:.3f} GB/s' if wait else 'wait timing unavailable'))


def main(root):
    print('Uninstrumented benchmark rates (use these for throughput):')
    for path in sorted(root.rglob('bench.json')):
        if 'speed' not in path.parent.name:
            continue
        data = json.loads(path.read_text())
        for item in data if isinstance(data, list) else [data]:
            print(f"  {path.parent.relative_to(root)}: pp={item.get('n_prompt')} tg={item.get('n_gen')}, "
                  f"{item.get('avg_ts')} +/- {item.get('stddev_ts')} tokens/s")
    print('\nMicrobenchmarks (sum all tiles per iteration; excludes warmup):')
    for path in sorted((root / 'micro').glob('*.csv')):
        data = rows(path)
        iterations = defaultdict(int)
        for r in data:
            iterations[r['iteration']] += int(r['wall_ns'])
        if not iterations:
            continue
        values = sorted(iterations.values())
        print(f'  {path.stem}: mean={statistics.mean(values)/1e6:.3f}, '
              f'median={statistics.median(values)/1e6:.3f}, max={max(values)/1e6:.3f} ms/GEMV')
        print('    ' + job_summary(data))
    print('\nProfiled FPGA matrices ranked by summed ioctl wall time:')
    groups = defaultdict(list)
    for path in root.rglob('*.jobs.csv'):
        if 'validation' in path.parts:
            continue
        for r in rows(path):
            groups[(str(path.parent.relative_to(root)), r['tensor'], r['type'])].append(r)
    for (run, tensor, kind), data in sorted(groups.items(), key=lambda kv: -sum(int(r['wall_ns']) for r in kv[1]))[:30]:
        print(f'  {run} {tensor} type={kind}: {job_summary(data)}')

    print('\nMatched CPU/FPGA tensor time per graph call (instrumented, includes warmup):')
    for cpu_dir, fpga_dir in ((root/'llama/cpu-profile', root/'llama/fpga-profile'),
                              (root/'prompt-cpu-profile', root/'prompt-fpga-profile')):
        def tensor_totals(directory):
            result = defaultdict(lambda: defaultdict(int))
            for path in directory.glob('*.tensors.csv'):
                for row in rows(path):
                    key = (row['tensor'], row['type'], row['rows'], row['cols'])
                    for field in ('op_calls', 'op_ns', 'completed', 'quant_ns', 'commit_ns', 'register_ns'):
                        result[key][field] += int(row[field])
            return result
        cpu, fpga = tensor_totals(cpu_dir), tensor_totals(fpga_dir)
        for key, f in sorted(fpga.items(), key=lambda kv: -kv[1]['op_ns'])[:20]:
            c = cpu.get(key)
            if not c or not c['op_calls'] or not f['op_calls']:
                continue
            ct, ft = c['op_ns']/c['op_calls'], f['op_ns']/f['op_calls']
            speedup = ct/ft if ft else 0
            print(f'  {fpga_dir.name}: {key[0]} {key[1]} {key[2]}x{key[3]}: '
                  f'CPU={ct/1e6:.3f} FPGA-run={ft/1e6:.3f} ms/call, {speedup:.2f}x; '
                  f"offloaded={f['completed']}/{f['op_calls']}; "
                  f"quant total={f['quant_ns']/1e6:.3f} ms, commit total={f['commit_ns']/1e6:.3f} ms")
    print('\nInterpretation:')
    print('  High wait share: compare HLS II, cycles/row, dataflow stalls and memory fetch; wait alone cannot distinguish compute from DDR.')
    print('  High copy_out share: compare same weight bytes with fewer rows; check cache_output=Y in driver parameters.')
    print('  High copy_in/quant/program/other share: small jobs and CPU overhead; consider activation reuse or job batching.')
    print('  Low completed/op_calls: inspect registration and fallback CSVs before tuning hardware.')
    print('  CPU/FPGA per-call comparisons are diagnostic, not end-to-end speedup predictions.')
    print('  Payload/wait is effective weight payload bandwidth, NOT a physical AXI bandwidth measurement.')
    print('  kernel_total and ioctl wall contain the stage times; do not sum nested totals.')


if __name__ == '__main__':
    main(Path(sys.argv[1]))
