#!/usr/bin/env python3
"""Exercise the guest driver's CLI/evidence protocol with a fake VM launcher."""
import contextlib
import io
import json
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest.mock import patch

DRIVER = Path(__file__).resolve().parents[1] / 'integration/test-oci-fault-state.py'


class GuestFaultDriver(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='gflux-fault-driver.')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.output = self.root / 'result'
        self.launcher = self.root / 'launcher'
        self.launcher.write_text('#!/usr/bin/env python3\n'
                                 'print("[native-rseq-return] 20000 mandatory publications passed")\n')
        self.launcher.chmod(0o755)
        for name in ('image', 'virtiofsd'):
            (self.root / name).write_bytes(b'fixture')
        for name in ('rootfs', 'payload'):
            (self.root / name).mkdir()
        for name in ('native-rseq-return', 'native-kernel-pkey'):
            (self.root / 'payload' / name).write_bytes(b'guest fixture, never executed')

    def invoke(self, *extra):
        arguments = [str(DRIVER), '--env', str(self.launcher), '--output', str(self.output)]
        for name in ('image', 'rootfs', 'payload', 'virtiofsd'):
            arguments += ['--' + name, str(self.root / name)]
        arguments += list(extra)
        with patch.object(sys, 'argv', arguments), patch('os.geteuid', return_value=0), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            try:
                runpy.run_path(str(DRIVER), run_name='__main__')
            except SystemExit as error:
                return error.code
        return 0

    def test_rseq_requires_complete_publication_marker(self):
        self.assertEqual(self.invoke('--program', 'native-rseq-return'), 0)
        result = json.loads((self.output / 'result.json').read_text())
        self.assertEqual(result['status'], 'passed')
        config = json.loads((self.output / 'config.json').read_text())
        self.assertEqual(config['process']['args'][-1], '/opt/native-rseq-return')

    def test_nonzero_exit_is_not_hidden_by_pass_marker(self):
        with self.launcher.open('a') as stream:
            stream.write('raise SystemExit(7)\n')
        self.assertNotEqual(self.invoke('--program', 'native-rseq-return'), 0)
        self.assertEqual(json.loads((self.output / 'result.json').read_text())['returncode'], 7)

    def test_short_publication_count_does_not_pass(self):
        self.launcher.write_text('#!/usr/bin/env python3\n'
                                 'print("[native-rseq-return] 2000 mandatory publications passed")\n')
        self.assertNotEqual(self.invoke('--program', 'native-rseq-return'), 0)
        self.assertEqual(json.loads((self.output / 'result.json').read_text())['status'], 'failed')

    def test_timeout_keeps_partial_evidence(self):
        self.launcher.write_text('#!/usr/bin/env python3\nimport sys,time\n'
                                 'print("partial stdout", flush=True)\n'
                                 'print("partial stderr", file=sys.stderr, flush=True)\n'
                                 'time.sleep(60)\n')
        self.assertNotEqual(self.invoke('--program', 'native-rseq-return', '--timeout', '1'), 0)
        self.assertEqual((self.output / 'stdout.log').read_bytes(), b'partial stdout\n')
        self.assertEqual((self.output / 'stderr.log').read_bytes(), b'partial stderr\n')
        self.assertEqual(json.loads((self.output / 'result.json').read_text())['status'], 'timeout')
        self.assertTrue((self.output / 'launch.json').is_file())

    def test_pkey_requires_explicit_matching_mapping(self):
        self.assertEqual(self.invoke('--program', 'native-kernel-pkey'), 2)
        self.assertFalse(self.output.exists())
        self.assertEqual(self.invoke('--program', 'native-kernel-pkey', '--kernel-address', '0x400000'), 2)
        self.assertFalse(self.output.exists())

    def test_pkey_address_reaches_guest_argv(self):
        self.launcher.write_text('#!/usr/bin/env python3\nprint("[native-kernel-pkey] passed:")\n')
        self.assertEqual(self.invoke('--program', 'native-kernel-pkey',
                                     '--kernel-address', '0x700003000000'), 0)
        config = json.loads((self.output / 'config.json').read_text())
        self.assertEqual(config['process']['args'][-2:],
                         ['/opt/native-kernel-pkey', '0x700003000000'])

    def test_rejects_irrelevant_or_invalid_options(self):
        for option in (('--rf-compare',), ('--kernel-address', '0x700003000000'),
                       ('--timeout', '0'), ('--timeout', 'nan'), ('--timeout', 'inf')):
            with self.subTest(option=option):
                self.assertEqual(self.invoke('--program', 'native-rseq-return', *option), 2)
                self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
