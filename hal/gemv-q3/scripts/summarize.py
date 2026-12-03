#!/usr/bin/env python3
"""Summarize measured wall times; wait_ns is NOT an AXI hardware cycle counter."""
import csv
import json
import sys
from collections import defaultdict
from pathlib import Path


def main():
    root = Path(sys.argv[1])
    for file in sorted(root.rglob('bench.json')):
        try:
            entries = json.loads(file.read_text())
            if isinstance(entries, dict):
                entries = [entries]
            for item in entries:
                print(f"{file.parent.name}: pp{item.get('n_prompt')} tg{item.get('n_gen')} {item.get('avg_ts', '?')} tok/s, std={item.get('stddev_ts', '?')}")
        except (ValueError, TypeError):
            print(f'{file}: cannot parse benchmark output; inspect stderr')
    totals = defaultdict(lambda: defaultdict(float))
    operations = defaultdict(lambda: defaultdict(float))
    reasons = defaultdict(lambda: defaultdict(int))
    tensors = []
    tensor_profiles = set()
    micro_cases = {}
    has_llama_jobs = False
    for file in sorted(root.rglob('*.csv')):
        with file.open(newline='') as stream:
            reader = csv.DictReader(stream)
            columns = reader.fieldnames or []
            key = str(file.parent.relative_to(root))
            if 'wall_ns' in columns and 'weight_bytes' in columns:
                micro = 'iteration' in columns and 'tensor' not in columns
                case = None
                if micro:
                    case = dict(iterations=set(), wall_ns=0, weight_bytes=0)
                    micro_cases[str(file.relative_to(root))] = case
                else:
                    has_llama_jobs = True
                for row in reader:
                    # Exclude unsuccessful hardware transactions from throughput.
                    if int(row.get('rc', '0')) != 0:
                        totals[key]['errors'] += 1
                        continue
                    totals[key]['jobs'] += 1
                    for name in ('wall_ns', 'wait_ns', 'copy_in_ns', 'program_ns', 'copy_out_ns', 'kernel_total_ns', 'weight_bytes'):
                        totals[key][name] += int(row[name])
                    if case is not None:
                        case['iterations'].add(row['iteration'])
                        case['wall_ns'] += int(row['wall_ns'])
                        case['weight_bytes'] += int(row['weight_bytes'])
            elif 'registration' in columns:
                tensor_profiles.add(key)
                for row in reader:
                    tensors.append((file.parent, row))
                    for name in ('register_ns', 'quant_ns', 'reference_ns', 'commit_ns', 'completed'):
                        totals[key][name] += int(row[name])
            elif 'op' in columns and 'ns' in columns:
                for row in reader:
                    operations[key][row['op']] += int(row['ns'])
            elif 'reason' in columns and 'count' in columns:
                for row in reader:
                    reasons[key][row['reason']] += int(row['count'])
    for key, t in sorted(totals.items()):
        counts = f'\n{key}: jobs={int(t["jobs"])} errors={int(t["errors"])}'
        if key in tensor_profiles:
            counts += f' completed_matmuls={int(t["completed"])}'
        print(counts)
        for name in ('register_ns', 'quant_ns', 'wall_ns', 'copy_in_ns', 'program_ns', 'wait_ns', 'copy_out_ns', 'kernel_total_ns', 'commit_ns', 'reference_ns'):
            if name in t:
                print(f'  {name.removesuffix("_ns")}: {t[name] / 1e6:.3f} ms')
        if t['wall_ns']:
            print(f'  Effective payload / ioctl wall: {t["weight_bytes"] / t["wall_ns"]:.3f} GB/s')
    for key, ops in sorted(operations.items()):
        total = sum(ops.values())
        print(f'\n{key} CPU graph operations (includes FPGA waits, validation and profile overhead):')
        for name, ns in sorted(ops.items(), key=lambda kv: -kv[1]):
            print(f'  {name:35s} {ns / 1e6:12.3f} ms {100 * ns / total if total else 0:6.2f}%')
    for key, counts in sorted(reasons.items()):
        print(f'\n{key} fallbacks: {dict(counts)}')
    for parent in sorted({item[0] for item in tensors}):
        rows = [row for directory, row in tensors if directory == parent and int(row['op_calls'])]
        print(f'\n{parent.name} slowest observed matrix operations (nested stage times excluded here):')
        for row in sorted(rows, key=lambda item: -int(item['op_ns']))[:15]:
            print(f"  {row['tensor']}: {int(row['op_ns']) / 1e6:.3f} ms / {row['op_calls']} calls, {row['completed']} FPGA completions")
    if tensors:
        print('\nLargest observed matrices (use these shapes for targeted q3_test runs):')
        for parent, row in sorted(tensors, key=lambda item: int(item[1]['bytes']), reverse=True)[:30]:
            print(f"  {parent.name}: {row['tensor']} {row['type']} {row['rows']}x{row['cols']} {row['registration']} completed={row['completed']}")
    if micro_cases:
        print('\nStandalone cases: mean summed ioctl time per GEMV (all row tiles), effective payload GB/s:')
        for name, case in sorted(micro_cases.items()):
            calls = len(case['iterations'])
            wall = case['wall_ns']
            if calls and wall:
                print(f'  {name}: {wall / calls / 1e6:.3f} ms/GEMV, {case["weight_bytes"] / wall:.3f} GB/s, {calls} iterations')
        print('Standalone CSVs exclude warmup. Registration and validation results are in the corresponding .log files.')
    if tensor_profiles or has_llama_jobs:
        print('Llama profile CSVs include warmup and measured graph calls.')
    print('Stage times overlap; do not sum nested totals. Missing measurements are omitted, not reported as zero.')


if __name__ == '__main__':
    main()
