"""Host stand-in checks for the unified declarative change applier (`changes` service)."""
import shutil
import sys
import unittest

import test_all as checks
from test_all import ROOT, BUILD, GEN, BASE, CORE, GAME, CXX, run


class Changes(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        checks.Generated.setUpClass()

    def test_applier_stacking_refresh_pooling_placements_and_reload(self):
        fixture = checks.Generated().fixture()
        binary = BUILD / ('changes_test.exe' if sys.platform == 'win32' else 'changes_test')
        dirs = [GEN / 'include', fixture / 'framework', GEN / 'framework', BASE, CORE, GAME, ROOT / 'tests/base']
        command = [
            shutil.which('clang++'), *CXX, '-ffunction-sections', '-fdata-sections',
            *[item for directory in dirs for item in ['-I', directory]],
            *[BASE / name for name in ['names.cpp', 'objects.cpp', 'reflect.cpp', 'engine_call.cpp']],
            *[CORE / name for name in ['registry.cpp', 'ids.cpp', 'text.cpp', 'texts.cpp', 'json.cpp', 'reflection.cpp']],
            GAME / 'change_values.cpp', GAME / 'changes.cpp',
            ROOT / 'tests/game/changes_test.cpp', '-o', binary,
        ]
        command += ['-Xlinker', '/OPT:REF'] if sys.platform == 'win32' else ['-Wl,--gc-sections']
        run(command)
        result = run([binary])
        self.assertIn('Changes applier checks passed', result.stdout)

    def test_unified_manifest_rejects_legacy_keys_gates_families_and_routes(self):
        binary = BUILD / ('changes_manifest_test.exe' if sys.platform == 'win32' else 'changes_manifest_test')
        dirs = [GEN / 'include', GEN / 'framework', BASE, CORE, GAME]
        command = [
            shutil.which('clang++'), *CXX, '-ffunction-sections', '-fdata-sections',
            *[item for directory in dirs for item in ['-I', directory]],
            *[BASE / name for name in ['mods.cpp', 'mod_choices.cpp', 'settings.cpp']],
            *[CORE / name for name in ['registry.cpp', 'text.cpp', 'texts.cpp', 'json.cpp']],
            GAME / 'changes_manifest.cpp',
            ROOT / 'tests/game/changes_manifest_test.cpp', '-o', binary,
        ]
        command += ['-Xlinker', '/OPT:REF'] if sys.platform == 'win32' else ['-Wl,--gc-sections']
        run(command)
        result = run([binary])
        self.assertIn('Unified manifest checks passed', result.stdout)


if __name__ == '__main__':
    unittest.main()
