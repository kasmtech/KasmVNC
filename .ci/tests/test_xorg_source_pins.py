"""The X server source that build.sh compiles into Xkasmvnc is authenticated first.

Transport (HTTPS only, bad or cached bytes) is covered by builder/portable/test-fetch-archive.py.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
BUILDER = ROOT / 'builder'


def read_pins():
    pins = {}
    for line in (BUILDER / 'xorg-server.sha256').read_text().splitlines():
        if line.strip() and not line.startswith('#'):
            digest, name = line.split()
            pins.setdefault(name, []).append(digest)
    return pins


def selected_versions():
    """Every XORG_VER a builder image or script can select, with where it comes from."""
    found = {}
    for path in sorted(BUILDER.glob('dockerfile.*')) + sorted(BUILDER.glob('build-*-inside-docker')):
        for match in re.finditer(r'^(?:ENV|export)\s+XORG_VER[= ]\s*"?([0-9][0-9.]*)"?\s*$',
                                 path.read_text(), re.M):
            found.setdefault(match[1], []).append(path.name)
    default = re.search(r'XORG_VER=\$\{XORG_VER:-"([0-9][0-9.]*)"\}', (BUILDER / 'build.sh').read_text())
    found.setdefault(default[1], []).append('build.sh default')
    return found


class PinFile(unittest.TestCase):
    def test_entries_are_well_formed_and_unique(self):
        pins = read_pins()
        self.assertTrue(pins)
        for name, digests in pins.items():
            self.assertRegex(name, r'^xorg-server-\d+(\.\d+)+\.tar\.gz$')
            self.assertEqual(len(digests), 1, name + ' is pinned more than once')
            self.assertRegex(digests[0], r'^[0-9a-f]{64}$', name)

    def test_every_version_a_builder_selects_is_pinned(self):
        versions = selected_versions()
        self.assertGreaterEqual(len(versions), 10, versions)  # discovery must not match nothing
        for version, sources in versions.items():
            self.assertIn('xorg-server-%s.tar.gz' % version, read_pins(),
                          'XORG_VER %s (%s) has no pinned SHA-256' % (version, ', '.join(sources)))


class BuildScript(unittest.TestCase):
    def setUp(self):
        self.text = (BUILDER / 'build.sh').read_text()

    def test_no_insecure_or_cleartext_transport(self):
        for forbidden in ('no-check-certificate', '--insecure', 'http://', 'gitlab.freedesktop.org', 'wget'):
            self.assertFalse(forbidden in self.text, 'build.sh must not contain %r' % forbidden)

    def test_pin_is_required_and_checked_before_extraction_and_configure(self):
        pin_check = '[[ $xorg_sha256 =~ ^[0-9a-f]{64}$ ]] ||'
        self.assertTrue(pin_check in self.text, 'build.sh must require a pinned SHA-256')
        guard = self.text.index(pin_check)
        fetch = re.search(r'^"\$SCRIPT_DIR/scripts/portable-dependencies/fetch-archive" "/tmp/\$TARBALL" "\$xorg_sha256"',
                          self.text, re.M)
        self.assertIsNotNone(fetch, 'the download must run at top level, never behind a cache check')
        self.assertLess(guard, fetch.start())
        for later in ('tar -C unix/xserver -xf', 'autoreconf "${autoreconf_options[@]}"', './configure'):
            self.assertLess(fetch.start(), self.text.index(later), later)


if __name__ == '__main__':
    unittest.main()
