#!/usr/bin/env python3
"""Read-only reference-clock check; HWH output rate is calculated, not measured."""
import argparse
import json
import math
import xml.etree.ElementTree as ET


def clock_config(path):
    root = ET.parse(path).getroot()
    wiz = [m for m in root.iter('MODULE') if m.get('INSTANCE') == 'q3_clk_wiz']
    if len(wiz) != 1:
        raise ValueError('Expected the q3_clk_wiz MMCM design')
    params = {p.get('NAME'): p.get('VALUE') for p in wiz[0].iter('PARAMETER')}
    reference = float(params['PRIM_IN_FREQ'])
    ratio = (float(params['MMCM_CLKFBOUT_MULT_F']) /
             float(params['MMCM_DIVCLK_DIVIDE']) /
             float(params['MMCM_CLKOUT0_DIVIDE_F']))
    if not math.isfinite(reference * ratio) or min(reference, ratio) <= 0:
        raise ValueError('Invalid HWH frequency parameters')
    return reference, ratio


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('hwh')
    parser.add_argument('--mhz', type=float, default=200)
    args = parser.parse_args()
    from pynq import Clocks
    expected_ref, ratio = clock_config(args.hwh)
    try:
        actual_ref = Clocks.fclk0_mhz
    except RuntimeError as exc:
        if str(exc) != 'No Devices Found':
            raise
        raise SystemExit(
            'PYNQ cannot discover the FPGA device. In a root Bash shell, source '
            '/etc/profile.d/pynq_venv.sh and /etc/profile.d/xrt_setup.sh, then '
            'run the profiler without another sudo invocation. No clocks or '
            'hardware were changed. Use a new output directory on retry.'
        ) from None
    calculated = actual_ref * ratio
    valid = (math.isfinite(calculated) and
             abs(actual_ref - expected_ref) <= expected_ref * 0.01 and
             abs(calculated - args.mhz) <= args.mhz * 0.01)
    print(json.dumps(dict(hwh=args.hwh, expected_reference_mhz=expected_ref,
                         register_reference_mhz=actual_ref, mmcm_ratio=ratio,
                         calculated_accelerator_mhz=calculated,
                         requested_profile_mhz=args.mhz, valid=valid,
                         caveat='Assumes matching loaded bitstream; does not measure MMCM output'), indent=2))
    if not valid:
        raise SystemExit('Clock mismatch; profiling stopped without changing hardware')


if __name__ == '__main__':
    main()
