#!/usr/bin/env python3
"""Create an explicit host VF pool; retain the PF and its host networking."""
import argparse
import json
import os
import re
import subprocess
from pathlib import Path


def run(*args):
    return subprocess.run(args, check=True, text=True, capture_output=True).stdout


def driver(device):
    link = device / 'driver'
    return link.resolve().name if link.exists() else None


def vf_list(device):
    return [link.resolve() for link in sorted(device.glob('virtfn*'),
            key=lambda p: int(p.name[6:]))]


def mac_for(index):
    return f'02:67:66:6c:75:{index + 1:02x}'


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--pf', default='0000:69:00.0')
    ap.add_argument('--count', type=int, default=1)
    ap.add_argument('--resize-unused', action='store_true',
                    help='resize only this MAC-tagged pool after every VF is unassigned')
    ap.add_argument('--manifest', type=Path)
    args = ap.parse_args()
    if os.geteuid() != 0:
        ap.error('run with sudo')
    if not re.fullmatch(r'[0-9a-f]{4}:[0-9a-f]{2}:[0-1][0-9a-f]\.[0-7]', args.pf):
        ap.error('invalid PF BDF')
    pf = Path('/sys/bus/pci/devices') / args.pf
    if driver(pf) != 'mlx5_core':
        ap.error('PF must remain bound to mlx5_core')
    total = int((pf / 'sriov_totalvfs').read_text())
    if not 1 <= args.count <= min(total, 255):
        ap.error(f'count must be in 1..{min(total, 255)}')
    names = list((pf / 'net').iterdir())
    if len(names) != 1:
        ap.error('PF must identify exactly one host interface')
    interface = names[0].name
    if (Path('/sys/class/net') / interface / 'carrier').read_text().strip() != '1':
        ap.error('PF has no physical link')
    existing = int((pf / 'sriov_numvfs').read_text())
    info = json.loads(run('ip', '-j', 'link', 'show', 'dev', interface))[0]
    assigned = {entry['vf']: entry for entry in info.get('vfinfo_list', [])}
    if existing:
        for index, vf in enumerate(vf_list(pf)):
            if assigned.get(index, {}).get('address', assigned.get(index, {}).get('mac')) != mac_for(index):
                ap.error(f'VF {vf.name} is not part of this MAC-tagged gFlux pool')
            if driver(vf) != 'vfio-pci':
                ap.error(f'VF {vf.name} is not in the expected vfio-pci state')
        if existing != args.count:
            if not args.resize_unused:
                ap.error('pool size differs; stop assigned guests and use --resize-unused')
            for vf in vf_list(pf):
                group = (vf / 'iommu_group').resolve().name
                check = subprocess.run(['fuser', '-s', f'/dev/vfio/{group}'])
                if check.returncode == 0:
                    ap.error(f'VF {vf.name} IOMMU group {group} is in use')
                if check.returncode != 1:
                    ap.error(f'cannot establish that VF {vf.name} is unused')
            (pf / 'sriov_numvfs').write_text('0')
            existing = 0
    autoprobe = (pf / 'sriov_drivers_autoprobe').read_text()
    if not existing:
        try:
            (pf / 'sriov_drivers_autoprobe').write_text('0')
            (pf / 'sriov_numvfs').write_text(str(args.count))
            run('modprobe', 'vfio-pci')
            for index, vf in enumerate(vf_list(pf)):
                run('ip', 'link', 'set', 'dev', interface, 'vf', str(index),
                    'mac', mac_for(index), 'spoofchk', 'on', 'state', 'auto')
                (vf / 'driver_override').write_text('vfio-pci')
                Path('/sys/bus/pci/drivers_probe').write_text(vf.name)
        finally:
            (pf / 'sriov_drivers_autoprobe').write_text(autoprobe)
    entries = []
    for index, vf in enumerate(vf_list(pf)):
        group = (vf / 'iommu_group').resolve()
        members = sorted(p.name for p in (group / 'devices').iterdir())
        if driver(vf) != 'vfio-pci' or members != [vf.name]:
            ap.error(f'VF {vf.name} lacks an independently assignable VFIO group')
        entries.append({'index': index, 'bdf': vf.name, 'mac': mac_for(index),
                        'iommu_group': int(group.name)})
    manifest = {'pf': args.pf, 'host_interface': interface, 'vfs': entries}
    output = json.dumps(manifest, indent=2) + '\n'
    if args.manifest:
        args.manifest.write_text(output)
    print(output, end='')


if __name__ == '__main__':
    main()
