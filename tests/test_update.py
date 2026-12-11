"""The framework's own update: what a release signs, and what the module reads of it. On the host: no game runs."""
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tests'))

import update_release  # noqa: E402
from host_tools import find_openssl  # noqa: E402

OPENSSL = find_openssl()
PROGRAM = 0x0100B7C00933A000


class Signing(unittest.TestCase):
    """tools/update_release.py on its own."""

    def test_a_signature_is_checked_without_a_library(self):
        # RFC 6979, A.2.5: P-256, SHA-256, the message "sample".
        public = bytes.fromhex('60FED4BA255A9D31C961EB74C6356D68C049B8923B61FA6CE669622E60F29FB6'
                               '7903FE1008B8BC99A41AE9E95628BC64F2F1B20C2D7E9F5177A3C294D4462299')
        signature = bytes.fromhex('EFD48B2AACB6A8FD1140DD9CD45E81D69D2C877B56AAF991C34D0EA84EAF3716'
                                  'F7CB1C942D657C41D436C7A1B6E29F65F3E900DBB9AFF4064DC4AB2F843ACDA8')
        digest = hashlib.sha256(b'sample').digest()
        self.assertTrue(update_release.signature_valid(public, digest, signature))
        self.assertFalse(update_release.signature_valid(public, hashlib.sha256(b'simple').digest(), signature))
        self.assertFalse(update_release.signature_valid(public, digest, signature[:-1] + b'\xa9'))
        self.assertFalse(update_release.signature_valid(public[:-1] + b'\x98', digest, signature))  # not a point of the curve
        self.assertFalse(update_release.signature_valid(public, digest, bytes(64)))
        self.assertFalse(update_release.signature_valid(public, digest, signature[:40]))

    def test_the_download_is_what_the_signed_file_names(self):
        module, metadata = bytes(range(256)) * 20, {PROGRAM: b'META' * 100, 0x0400B7C00933A000: b'NPDM' * 90}
        data, body = update_release.contents(module, metadata, ['1.1.1', 'sw2'], '0.5.0-rc.1')
        named = json.loads(body)
        self.assertEqual(named['format'], 1)
        self.assertEqual(named['version'], '0.5.0-rc.1')
        self.assertEqual(named['payload'], {'name': 'Tsuchi-update-0.5.0-rc.1.bin', 'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()})
        self.assertEqual(named['builds'], ['1.1.1', 'sw2'])
        part = named['module']
        self.assertEqual((part['name'], data[part['offset']:part['offset'] + part['bytes']]), ('subsdk9', module))
        self.assertEqual(sorted(named['metadata']), ['0100B7C00933A000', '0400B7C00933A000'])
        for program, raw in metadata.items():
            part = named['metadata'][f'{program:016X}']
            self.assertEqual(data[part['offset']:part['offset'] + part['bytes']], raw)
            self.assertEqual(part['sha256'], hashlib.sha256(raw).hexdigest())
        for bad in ('0.5', 'v0.5.0', '0.5.0+build', '0.05.0'):
            with self.assertRaisesRegex(ValueError, 'release'):
                update_release.contents(module, metadata, ['1.1.1'], bad)
        with self.assertRaisesRegex(ValueError, 'needs'):
            update_release.contents(module, {}, ['1.1.1'], '0.5.0')

    def test_only_a_release_looks_for_a_newer_one(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'tools').mkdir()
            (root / 'schema').mkdir()
            (root / 'schema/abi.lock').write_text('{"released": false, "release_version": "0.4.1"}\n', encoding='utf-8')
            key = 'ab' * 64

            def channel(public):
                (root / 'tools/update_channel.json').write_text(json.dumps(
                    {'feed': 'https://example.test/releases', 'asset': 'Tsuchi-update.txt', 'public_key': public}), encoding='utf-8')
            channel(key)
            # A build of a working copy is the release the lock names, and asks nobody.
            ordinary = update_release.identity(root)
            self.assertEqual(ordinary, {'version': '0.4.1', 'module': 'subsdk9', 'feed': '', 'asset': '', 'public_key': None, 'test': False})
            released = update_release.identity(root, version='0.5.0', release=True)
            self.assertEqual((released['version'], released['feed'], released['asset'], released['public_key'], released['test']),
                             ('0.5.0', 'https://example.test/releases', 'Tsuchi-update.txt', key, False))
            tested = update_release.identity(root, feed='https://localhost:8443/list', key='cd' * 64, version='0.4.0')
            self.assertEqual((tested['version'], tested['feed'], tested['public_key'], tested['test']), ('0.4.0', 'https://localhost:8443/list', 'cd' * 64, True))
            for options in ({'feed': 'https://localhost/list'}, {'key': key}, {'feed': 'http://localhost/list', 'key': key},
                            {'feed': 'https://localhost/"', 'key': key}, {'feed': 'https://localhost/list', 'key': 'AB' * 64}, {'version': '0.5'}):
                with self.assertRaises(ValueError, msg=options):
                    update_release.identity(root, **options)
            header = update_release.identity_header(released)
            self.assertIn('inline constexpr char version[] = "0.5.0";', header)
            self.assertIn('inline constexpr char feed[] = "https://example.test/releases";', header)
            self.assertIn('inline constexpr bool has_key = true;', header)
            self.assertIn('{' + ','.join(['171'] * 64) + '}', header)
            # Until the repository names a key, a release asks nobody either.
            channel(None)
            keyless = update_release.identity(root, version='0.5.0', release=True)
            self.assertEqual((keyless['feed'], keyless['public_key']), ('', None))
            self.assertIn('inline constexpr bool has_key = false;', update_release.identity_header(keyless))
            for bad in ({'feed': 'http://example.test', 'asset': 'a', 'public_key': None}, {'feed': 'https://example.test', 'asset': 'a/b', 'public_key': None},
                        {'feed': 'https://example.test', 'asset': 'a', 'public_key': 'xyz'}):
                (root / 'tools/update_channel.json').write_text(json.dumps(bad), encoding='utf-8')
                with self.assertRaises(ValueError, msg=bad):
                    update_release.channel(root)

    def test_the_repository_names_a_channel(self):
        known = update_release.channel()
        self.assertTrue(known['feed'].startswith('https://api.github.com/repos/'))
        self.assertEqual(known['asset'], 'Tsuchi-update.txt')

    @unittest.skipUnless(OPENSSL is not None, 'needs openssl')
    def test_a_key_signs_and_only_its_file_is_believed(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            public = update_release.new_key(work / 'key.pem')
            self.assertRegex(public, '^[0-9a-f]{128}$')
            self.assertEqual(update_release.public_key(work / 'key.pem'), public)
            with self.assertRaisesRegex(ValueError, 'already there'):
                update_release.new_key(work / 'key.pem')
            with self.assertRaisesRegex(ValueError, 'repository'):
                update_release.new_key(ROOT / 'tools' / 'update-key-that-is-never-written.pem')
            data, body = update_release.contents(b'module' * 500, {PROGRAM: b'metadata' * 50}, ['1.1.1'], '0.5.0')
            for _ in range(8):  # r and s of every length OpenSSL writes them in
                text = update_release.signed(body, work / 'key.pem')
                self.assertEqual(update_release.check(text, data, public)['version'], '0.5.0')
            other = update_release.new_key(work / 'other.pem')
            with self.assertRaisesRegex(ValueError, 'not signed'):
                update_release.check(text, data, other)
            with self.assertRaisesRegex(ValueError, 'not signed'):
                update_release.check(text.replace(b'"0.5.0"', b'"0.5.1"'), data, public)
            with self.assertRaisesRegex(ValueError, 'another download'):
                update_release.check(text, data + b'!', public)
            with self.assertRaisesRegex(ValueError, 'another download'):
                update_release.check(text, data[:-1] + b'!', public)


@unittest.skipUnless(shutil.which('clang++') and shutil.which('llvm-ar'), 'needs clang++ and llvm-ar')
class Reading(unittest.TestCase):
    """framework/core/update_manifest.cpp, and the signature check the module makes, built for the host."""

    @classmethod
    def setUpClass(cls):
        from test_all import BUILD, CORE, CXX, EXE, GEN, TLS_FLAGS, Generated, run, tls_archive
        Generated.setUpClass()
        cls.program = BUILD / f'update_manifest_test{EXE}'
        system = ['-lws2_32', '-lbcrypt'] if sys.platform == 'win32' else []
        run([shutil.which('clang++'), *CXX, *TLS_FLAGS, '-D_CRT_SECURE_NO_WARNINGS', '-I', GEN / 'include', '-I', CORE, '-I', ROOT / 'framework/game',
             CORE / 'registry.cpp', CORE / 'json.cpp', CORE / 'sha256.cpp', CORE / 'update_manifest.cpp', ROOT / 'runtime/https/https_tls.cpp',
             ROOT / 'tests/core/update_manifest_test.cpp', tls_archive(), *system, '-o', cls.program])

    def test_versions_lists_and_signed_files_are_read_strictly(self):
        result = subprocess.run([str(self.program)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS update manifest', result.stdout)

    @unittest.skipUnless(OPENSSL is not None, 'needs openssl')
    def test_the_module_believes_what_the_tool_signs_and_nothing_else(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            public = update_release.new_key(work / 'key.pem')
            other = update_release.new_key(work / 'other.pem')
            module, metadata = bytes(range(251)) * 4000, {PROGRAM: b'NPDM' * 200, 0x0400B7C00933A000: b'npdm' * 300}
            data, body = update_release.contents(module, metadata, ['1.1.1', '2.0.0'], '0.5.0')
            named = json.loads(body)

            def read(text, key=public, program=PROGRAM, build='1.1.1'):
                (work / 'signed.txt').write_bytes(text)
                result = subprocess.run([str(self.program), key, str(work / 'signed.txt'), f'{program:016X}', build], capture_output=True, text=True)
                return result.returncode, result.stdout.split()
            for _ in range(4):
                text = update_release.signed(body, work / 'key.pem')
                code, found = read(text)
                self.assertEqual(code, 0, found)
                part, own = named['module'], named['metadata']['0100B7C00933A000']
                self.assertEqual(found, ['0.5.0', 'Tsuchi-update-0.5.0.bin', str(len(data)), named['payload']['sha256'], 'subsdk9',
                                         str(part['offset']), str(part['bytes']), part['sha256'], str(own['offset']), str(own['bytes']), own['sha256']])
            self.assertEqual(read(text, program=0x0400B7C00933A000)[1][8:10], [str(named['metadata']['0400B7C00933A000']['offset']), '1200'])
            forged, other_game = 2, 4
            self.assertEqual(read(text, key=other)[0], forged)
            self.assertEqual(read(text.replace(b'"0.5.0"', b'"0.5.1"'))[0], forged)
            self.assertEqual(read(text[:129] + b' ' + text[129:])[0], forged)
            flipped = bytearray(text)
            flipped[5] = ord('0') if flipped[5] != ord('0') else ord('1')
            self.assertEqual(read(bytes(flipped))[0], forged)
            self.assertEqual(read(update_release.signed(body, work / 'other.pem'))[0], forged)
            self.assertEqual(read(text, program=0x0400D60027FE0000)[0], other_game)
            self.assertEqual(read(text, build='sw2')[0], other_game)


if __name__ == '__main__':
    unittest.main()
