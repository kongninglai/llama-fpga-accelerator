#!/usr/bin/env python3
"""Load native Q2_K/Q3_K GEMV once per boot on the original Ultra96 PYNQ image.

Build the kernel module and application separately. Use PYNQ's Python as root.
"""
import argparse
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import math
import xml.etree.ElementTree as ET

HERE = Path(__file__).resolve().parent
DT = Path('/sys/firmware/devicetree/base')
MODULES = Path('/sys/module')
DEVICES = Path('/sys/bus/platform/devices')
CONFIGFS = Path('/sys/kernel/config')
DEVICE = Path('/dev/gemv_q3')
COMPATIBLE = b'ece382m,gemv-q3-1.0'


def fail(message):
    raise SystemExit(message)


def pl0_contract(bitstream):
    """Read the deployed HWH directly, independently of PYNQ metadata caches."""
    root = ET.parse(bitstream.with_suffix('.hwh')).getroot()
    ps = [m for m in root.iter('MODULE') if m.get('MODTYPE') == 'zynq_ultra_ps_e']
    if len(ps) != 1:
        fail('Expected exactly one ZynqMP PS in the matching HWH.')
    params = {p.get('NAME'): p.get('VALUE') for p in ps[0].iter('PARAMETER')}
    prefix = 'PSU__CRL_APB__PL0_REF_CTRL__'
    try:
        div0 = int(params[prefix + 'DIVISOR0'])
        div1 = int(params[prefix + 'DIVISOR1'])
        mhz = float(params[prefix + 'ACT_FREQMHZ'])
    except (KeyError, TypeError, ValueError):
        fail('Missing or invalid PL0 clock parameters in HWH.')
    if params.get(prefix + 'SRCSEL') != 'IOPLL':
        fail('This loader requires the Ultra96 IOPLL PL0 source.')
    if not (1 <= div0 <= 63 and 1 <= div1 <= 63 and math.isfinite(mhz) and mhz > 0):
        fail('Invalid PL0 dividers or frequency in HWH.')
    return div0, div1, mhz


def verify_pl0(clocks, expected_mhz):
    actual = clocks.fclk0_mhz
    if not math.isfinite(actual) or abs(actual - expected_mhz) > 0.01 * expected_mhz:
        fail('PL0 reference mismatch: HWH requires %.6f MHz, registers report %.6f MHz. '
             'Do not run FPGA jobs; inspect clock configuration.' % (expected_mhz, actual))
    return actual


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bitstream', type=Path, required=True,
                        help='bitstream; matching .hwh must be alongside it')
    parser.add_argument('--dtbo', type=Path, default=HERE / 'build/gemv-q3.dtbo')
    parser.add_argument('--module', type=Path, default=HERE / 'q3_drv.ko')
    parser.add_argument('--max-pin-mb', type=int, default=None,
                        help='optional override of the driver default (1024 MiB)')
    parser.add_argument('--ip', default='gemv_q2k_u96_0')
    args = parser.parse_args(argv)
    if args.max_pin_mb is not None and not 1 <= args.max_pin_mb <= 1536:
        parser.error('--max-pin-mb must be between 1 and 1536')
    if os.geteuid() != 0:
        fail('Run as root using /usr/local/share/pynq-venv/bin/python3.')
    args.bitstream = args.bitstream.resolve()
    args.dtbo = args.dtbo.resolve()
    args.module = args.module.resolve()
    for path in (args.bitstream, args.bitstream.with_suffix('.hwh'), args.dtbo, args.module):
        if not path.is_file():
            fail('Missing file: ' + str(path) + '\nBuild/copy the artifacts first; this script does not compile them.')
    if args.bitstream.with_suffix('.xsa').exists():
        fail('A same-name .xsa beside the .bit can confuse this PYNQ metadata parser.\n'
             'Move the .xsa to another directory; keep the matching .bit and .hwh together.\n'
             'Conflicting archive: ' + str(args.bitstream.with_suffix('.xsa')))
    for name in ('fpga_drv', 'gemv_drv', 'tiled_gemv_drv', 'q3_drv'):
        if (MODULES / name).exists():
            fail(name + ' is already loaded. Reboot with accelerator autoload disabled before running this loader.')
    if DEVICE.exists():
        fail(str(DEVICE) + ' already exists; use a clean boot.')
    for compatible in DT.rglob('compatible'):
        values = compatible.read_bytes().split(b'\0')
        if any(value.startswith((b'ece382m,dotprod', b'ece382m,gemv', b'ece382m,tiled-gemv'))
               for value in values):
            fail('An accelerator DT node already exists: ' + str(compatible.parent) +
                 '\nBoot the original PYNQ image with accelerator autoload disabled.')
    old = DT / 'fabric@A0000000'
    if not (old / 'compatible').is_file() or b'generic-uio' not in (old / 'compatible').read_bytes().split(b'\0'):
        fail('This loader/DTBO requires the original PYNQ /fabric@A0000000 generic-uio node.')
    for symbol in ('amba', 'zynqmp_clk'):
        if not (DT / '__symbols__' / symbol).is_file():
            fail('Base device tree is missing symbol: ' + symbol)
    amba = (DT / '__symbols__/amba').read_bytes().rstrip(b'\0').decode()
    node = DT / amba.lstrip('/') / 'gemv_q3@a0000000'
    for command in ('modinfo', 'insmod'):
        if not shutil.which(command):
            fail('Missing command: ' + command)
    vermagic = subprocess.check_output(['modinfo', '-F', 'vermagic', str(args.module)], text=True).split()
    if not vermagic or vermagic[0] != platform.release():
        fail('Module vermagic does not match running kernel ' + platform.release() +
             '. Rebuild using its prepared kernel headers.')
    try:
        from pynq import Overlay, Clocks
    except ImportError:
        fail('PYNQ import failed. Use sudo /usr/local/share/pynq-venv/bin/python3 load.py.')

    # Parse metadata before changing the hardware or unbinding stock UIO.
    try:
        overlay = Overlay(str(args.bitstream), dtbo=str(args.dtbo), download=False)
    except RuntimeError as exc:
        if str(exc) != 'No Devices Found':
            raise
        fail('PYNQ could not discover an FPGA device; programming has not started.\n'
             'In a root Bash shell, source /etc/profile.d/pynq_venv.sh and '
             '/etc/profile.d/xrt_setup.sh, then rerun using the PYNQ Python '
             'without another sudo invocation. If discovery still fails, inspect '
             '/sys/class/fpga_manager and the XRT/zocl environment.')
    div0, div1, expected_mhz = pl0_contract(args.bitstream)
    print('HWH PL0 reference: %.6f MHz, divisors %d/%d; PYNQ parsed clocks: %r' %
          (expected_mhz, div0, div1, overlay.clock_dict), flush=True)
    # Overlay.download() programs clocks from this dictionary. Replace only PL0
    # from the actual HWH so stale/incorrect parsed clock metadata cannot win.
    overlay.clock_dict[0] = dict(overlay.clock_dict.get(0, {}),
                                 enable=1, divisor0=div0, divisor1=div1)
    ip = overlay.ip_dict.get(args.ip, {})
    if ip.get('phys_addr') != 0xa0000000 or ip.get('addr_range') != 0x40000:
        fail('HWH must contain --ip at 0xA0000000 with a 256 KiB range.')
    unbind = []
    for device in DEVICES.iterdir():
        of_node = device / 'of_node'
        driver = device / 'driver'
        if of_node.is_symlink() and of_node.resolve() == old.resolve() and driver.is_symlink():
            if driver.resolve().name != 'uio_pdrv_genirq':
                fail('Unexpected driver on stock fabric device: ' + str(driver.resolve()))
            unbind.append((driver / 'unbind', device.name))
    if not os.path.ismount(str(CONFIGFS)):
        if not shutil.which('mount'):
            fail('Missing command: mount')
        subprocess.run(['mount', '-t', 'configfs', 'configfs', str(CONFIGFS)], check=True)
    if not (CONFIGFS / 'device-tree/overlays').is_dir():
        fail('Kernel configfs device-tree overlay interface is unavailable.')

    if any((CONFIGFS / 'device-tree/overlays').iterdir()):
        fail('An overlay is already present. Use a clean boot before this loader.')

    print('Stop all FPGA/UIO applications before loading. This loader is for a clean boot.', flush=True)
    try:
        for path, name in unbind:
            print('Unbinding stock UIO device:', name, flush=True)
            path.write_text(name + '\n')
        print('Programming', args.bitstream, 'and applying', args.dtbo, flush=True)
        # All accelerator drivers/clients have been excluded above. Establish
        # the reference before configuration and verify again after DTBO loading.
        Clocks.set_pl_clk(0, div0, div1)
        verify_pl0(Clocks, expected_mhz)
        overlay.download()
        verify_pl0(Clocks, expected_mhz)
        if not overlay.is_loaded():
            fail('PYNQ did not report the bitstream as loaded.')
        if (not (node / 'reg').is_file() or
                (node / 'reg').read_bytes() != struct.pack('>4I', 0, 0xa0000000, 0, 0x40000) or
                not (node / 'compatible').is_file() or
                COMPATIBLE not in (node / 'compatible').read_bytes().split(b'\0')):
            fail('Expected live native Q2_K/Q3_K GEMV node is absent or has incorrect registers/compatible.')
        if (node / 'status').exists() and (node / 'status').read_bytes().rstrip(b'\0') not in (b'ok', b'okay'):
            fail('The live native Q2_K/Q3_K GEMV device tree node is disabled.')
        if not (old / 'status').is_file() or (old / 'status').read_bytes().rstrip(b'\0') != b'disabled':
            fail('DTBO did not disable the stock fabric node.')
        print('PL0 reference: %.6f MHz (register-verified; not the MMCM output)' %
              verify_pl0(Clocks, expected_mhz), flush=True)
        module_command = ['insmod', str(args.module)]
        if args.max_pin_mb is not None:
            module_command.append('max_pin_mb=' + str(args.max_pin_mb))
        subprocess.run(module_command, check=True)
        if not DEVICE.exists():
            fail('Driver did not create ' + str(DEVICE) + '. Inspect sudo dmesg | tail -40.')
    except (Exception, SystemExit):
        print('Load incomplete: inspect dmesg. Reboot before retrying; no automatic hardware rollback was attempted.', flush=True)
        raise
    print('Ready: ' + str(DEVICE) + '. Run the manually built build/q3_test.', flush=True)


if __name__ == '__main__':
    main()
