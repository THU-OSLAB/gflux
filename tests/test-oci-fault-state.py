#!/usr/bin/env python3
"""Run the real guest fault/signal state regression in a supplied OCI image."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
for name in ('env', 'image', 'rootfs', 'payload', 'virtiofsd', 'output'):
    parser.add_argument('--' + name, type=Path, required=True)
parser.add_argument('--rf-compare', action='store_true', help='Also report a custom RF-return diagnostic; not LMbench timing')
parser.add_argument('--program', default='native-fault-state',
                    choices=('native-fault-state', 'native-xol-xstate',
                             'native-call-fenv', 'native-call-process', 'native-avx-switch',
                             'native-kernel-pkey'))
args = parser.parse_args()
if args.rf_compare and args.program != 'native-fault-state':
    parser.error('--rf-compare requires native-fault-state')
if os.geteuid() != 0:
    parser.error('run this VM-host harness as root')
for name in ('env', 'image', 'rootfs', 'payload', 'virtiofsd'):
    setattr(args, name, getattr(args, name).resolve(strict=True))
binary = args.payload / args.program
assert binary.is_file()
args.output.mkdir(parents=True, exist_ok=False)
config = {
    'ociVersion': '1.2.0', 'root': {'path': str(args.rootfs), 'readonly': True},
    'process': {'terminal': False, 'user': {'uid': 0, 'gid': 0},
                'args': ['/bin/busybox', 'taskset', '-c', '0', '/opt/' + args.program],
                'env': ['PATH=/bin:/usr/bin', 'LD_BIND_NOW=1'], 'cwd': '/',
                'noNewPrivileges': True},
    'mounts': [
        {'destination': '/proc', 'type': 'proc', 'source': 'proc', 'options': ['nosuid', 'nodev', 'noexec']},
        {'destination': '/dev', 'type': 'tmpfs', 'source': 'tmpfs', 'options': ['nosuid', 'mode=755', 'size=1m']},
        {'destination': '/tmp', 'type': 'tmpfs', 'source': 'tmpfs', 'options': ['nosuid', 'mode=1777', 'size=256m']},
        {'destination': '/opt', 'type': 'bind', 'source': str(args.payload),
         'options': ['bind', 'ro', 'nosuid', 'nodev']},
    ],
    'linux': {'namespaces': [{'type': 'mount'}, {'type': 'pid'}]},
}
if args.rf_compare:
    config['process']['args'].append('rf-compare')
(args.output / 'config.json').write_text(json.dumps(config, indent=2) + '\n')
command = [str(args.env), 'run-bundle', '--bundle', str(args.output),
           '--image', str(args.image), '--name', f'gflux-fault-state-{os.getpid()}',
           '--console-log', str(args.output / 'boot.log'), '--backend-cpu', '0',
           '--cpus', '4', '--memory', '8G', '--accel', 'kvm', '--host-cpus', '2,3,4,5',
           '--virtiofsd', str(args.virtiofsd)]
metadata = {'command': command, 'sha256': {}}
for name, path in (('env', args.env), ('image', args.image), ('binary', binary)):
    with path.open('rb') as stream:
        metadata['sha256'][name] = hashlib.file_digest(stream, 'sha256').hexdigest()
(args.output / 'launch.json').write_text(json.dumps(metadata, indent=2) + '\n')
result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
(args.output / 'stdout.log').write_bytes(result.stdout)
(args.output / 'stderr.log').write_bytes(result.stderr)
markers = {
    'native-fault-state': (b'[native-fault-state] passed:',),
    'native-xol-xstate': (b'[native-xol-xstate] passed:',),
    'native-call-fenv': (b'[native-call-fenv] passed:',),
    'native-call-process': (b'[native-call-process] passed:',),
    'native-avx-switch': (b'[native-avx-switch] passed:',),
    'native-kernel-pkey': (b'[native-kernel-pkey] passed:',),
}[args.program]
if result.returncode or any(marker not in result.stdout for marker in markers):
    raise SystemExit(f'Guest regression failed: exit={result.returncode}; evidence={args.output}')
print(result.stdout.decode(errors='replace').strip())
print('Guest fault/signal state regression passed:', args.output)
