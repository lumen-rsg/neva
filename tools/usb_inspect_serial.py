#!/usr/bin/env python3
"""Inspect the top blue USB port through Neva's kernel-probe transport client."""
import argparse
import json
from pathlib import Path
import re
import serial
from test_silt_ram import Session


def inspect_usb(session):
    session.write(b'i')
    output = session.until(b'USB_INSPECT_DONE', 20)
    if b'USB_INSPECT_BEGIN' not in output or b'USB_INSPECT_FAILED' in output:
        raise RuntimeError('USB inspection failed; see UART log')
    report = {'port': 'top blue Type-A / USB2 root port 1', 'interfaces': []}
    current = None
    for name, value in re.findall(rb'USB_INSPECT: ([a-z_]+)=(\d+)', output):
        key, number = name.decode(), int(value)
        if key == 'interface':
            current = {'number': number}
            report['interfaces'].append(current)
        elif key == 'interfaces':
            report['interface_count'] = number
        elif current is not None:
            current[key] = number
        else:
            report[key] = number
    required = {'speed', 'vendor', 'product', 'usb_bcd', 'device_class',
                'configuration', 'configuration_bytes', 'interface_count'}
    if not required.issubset(report) or report['interface_count'] != len(report['interfaces']):
        raise ValueError('incomplete inspection response')
    fields = {'number', 'alternate', 'class', 'subclass', 'protocol', 'endpoints'}
    if any(set(interface) != fields for interface in report['interfaces']):
        raise ValueError('incomplete interface response')
    report['vendor_id'] = f"{report.pop('vendor'):04x}"
    report['product_id'] = f"{report.pop('product'):04x}"
    report['speed_mbps'] = {1: 12, 2: 1.5, 3: 480}.get(report.pop('speed'))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', default='/dev/ttyUSB0')
    parser.add_argument('--output', type=Path, required=True, help='output directory for JSON and raw UART')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with serial.Serial(args.device, 1500000, timeout=.1, exclusive=True) as port, \
            (args.output / 'hardware.log').open('wb') as log:
        session = Session(lambda: port.read(4096), port.write, log)
        report = inspect_usb(session)
    text = json.dumps(report, indent=2) + '\n'
    (args.output / 'usb.json').write_text(text)
    print(text, end='')


if __name__ == '__main__':
    main()
