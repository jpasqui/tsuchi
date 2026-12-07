"""Host check of framework/target/libc.cpp (memcpy, memmove, memset, memcmp, strlen, strcmp)."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class TargetLibc(unittest.TestCase):
    @unittest.skipUnless(shutil.which('clang++'), 'needs clang++')
    def test_memory_and_string_routines(self):
        with tempfile.TemporaryDirectory() as folder:
            obj = Path(folder) / 'libc.o'
            exe = Path(folder) / ('libc_test.exe' if sys.platform == 'win32' else 'libc_test')
            cc = shutil.which('clang++')
            renames = [
                '-Dmemcpy=tsuchi_test_memcpy',
                '-Dmemmove=tsuchi_test_memmove',
                '-Dmemset=tsuchi_test_memset',
                '-Dmemcmp=tsuchi_test_memcmp',
                '-Dstrlen=tsuchi_test_strlen',
                '-Dstrcmp=tsuchi_test_strcmp',
            ]
            # Compile framework/target/libc.cpp against the freestanding target headers so
            # we test the exact implementation compiled for Switch without colliding with host libc.
            compiled = subprocess.run(
                [cc, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                 '-I', str(ROOT / 'framework/target/include'),
                 *renames, '-c', str(ROOT / 'framework/target/libc.cpp'), '-o', str(obj)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            linked = subprocess.run(
                [cc, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                 str(ROOT / 'tests/target/libc_test.cpp'), str(obj), '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(linked.returncode, 0, linked.stdout + linked.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == '__main__':
    unittest.main()
