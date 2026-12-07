"""The musl build container never has the APK signing key.

It compiles third-party source. The key is created after it exits and is mounted
only into the signing container, whose pinned image holds only Alpine packages.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
MUSL = ROOT / 'builder/musl'


class SigningSplit(unittest.TestCase):
    def test_build_steps_never_use_the_key(self):
        for name in ('build-inside-docker', 'stage'):
            text = (MUSL / name).read_text()
            for marker in ('PACKAGER_PRIVKEY', 'abuild', 'kasmvnc_signing_key'):
                self.assertNotIn(marker, text, name)

    def test_build_container_refuses_the_key_before_compiling(self):
        text = (MUSL / 'build-inside-docker').read_text()
        self.assertLess(text.index('/run/kasm-signing'), text.index('build-static-musl-inside-docker'))

    def test_signing_image_is_pinned_alpine(self):
        signing = (MUSL / 'signing/Dockerfile').read_text()
        base = re.search(r'^FROM (alpine:\S+@sha256:[0-9a-f]{64})$', signing, re.M)
        self.assertIsNotNone(base)
        self.assertIn('FROM ' + base.group(1) + '\n', (MUSL / 'dependencies/Dockerfile').read_text())
        self.assertRegex(signing, r'\babuild=[0-9][0-9.]*-r[0-9]+\b')

    def test_key_is_created_after_the_build_and_mounted_only_for_signing(self):
        text = (ROOT / 'builder/build-portable').read_text()
        signing = text[text.index('prepare_signing_volume "'):]
        self.assertIn("build_phase='compile and stage native binaries'", text)
        self.assertLess(text.index('run_logged "$build_phase"'), text.index('prepare_signing_volume "'))
        self.assertEqual(text.count('dst=/run/kasm-signing'), 1)
        self.assertIn('dst=/run/kasm-signing,readonly', signing)
        self.assertIn('dst=/staging,readonly', signing)
        self.assertIn('--network none', signing)


if __name__ == '__main__':
    unittest.main()
