"""The musl build container never has the APK signing key.

It compiles third-party source. The key is created after it exits and is mounted
only into the signing container, whose pinned image holds only Alpine packages.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MUSL = ROOT / 'builder/musl'
EXPORT = MUSL / 'export-artifacts'
BASENAME = 'kasmvncserver_portable_musl_1.6.0_main_abcdef_adapters_amd64'
REPORTS = ['gl-dependency-scanning-report.json', 'gl-sbom.cdx.json']


def checksummed_sidecars():
    """The files sign checksums that the build container, not sign, produces."""
    sign = (MUSL / 'sign').read_text()
    names = re.findall(r'"\$basename\.([a-z.-]+)"', sign[sign.index('sha256sum'):])
    return [name for name in names if name not in ('apk', 'debug.apk', 'rsa.pub', 'sha256')]


SIDECARS = checksummed_sidecars()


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


class ExportArtifacts(unittest.TestCase):
    """The container that wrote /staging is untrusted, so sign exports only the sidecars it expects."""

    def staged(self, tmp, extra=()):
        staged = Path(tmp) / 'staged'
        staged.mkdir()
        for name in [*(f'{BASENAME}.{suffix}' for suffix in SIDECARS), *REPORTS, *extra]:
            (staged / name).write_text(name)
        return staged

    def export(self, tmp, staged):
        out = Path(tmp) / 'artifacts'
        # Run it directly, as sign does, so a lost executable bit fails these tests.
        done = subprocess.run([str(EXPORT), BASENAME, str(staged), str(out)],
                              capture_output=True, text=True)
        return done, out

    def test_sidecar_list_is_what_sign_checksums(self):
        self.assertEqual(len(SIDECARS), 13)
        loop = re.search(r'for suffix in (.*?); do', EXPORT.read_text(), re.S).group(1)
        self.assertEqual(sorted(loop.replace('\\\n', ' ').split()), sorted(SIDECARS))

    def test_sign_exports_through_it_and_the_signing_image_has_it(self):
        sign = (MUSL / 'sign').read_text()
        self.assertIn('builder/musl/export-artifacts "$basename" /staging/artifacts /artifacts', sign)
        self.assertNotIn('cp /staging/artifacts', sign)
        self.assertIn('builder/musl/export-artifacts', (MUSL / 'signing/Dockerfile').read_text())

    def test_copies_the_expected_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            staged = self.staged(tmp)
            done, out = self.export(tmp, staged)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(sorted(p.name for p in out.iterdir()), sorted(p.name for p in staged.iterdir()))
            self.assertEqual(len(list(out.iterdir())), 15)
            self.assertEqual((out / REPORTS[0]).read_text(), REPORTS[0])

    def test_rejects_unexpected_names_before_copying_anything(self):
        names = {
            'an extra package': f'{BASENAME}.evil.apk',
            'a package of another build': 'kasmvncserver_portable_musl_0.0.0_other.apk',
            "the signer's package": f'{BASENAME}.apk',
            "the signer's debug package": f'{BASENAME}.debug.apk',
            "the signer's public key": f'{BASENAME}.rsa.pub',
            "the signer's checksums": f'{BASENAME}.sha256',
            'a test-key notice': f'{BASENAME}.TEST-KEY.txt',
        }
        for description, name in names.items():
            with self.subTest(description), tempfile.TemporaryDirectory() as tmp:
                done, out = self.export(tmp, self.staged(tmp, [name]))
                self.assertEqual(done.returncode, 1)
                self.assertIn('Unexpected staged artifact', done.stderr)
                self.assertFalse(out.exists())

    def test_rejects_one_name_made_of_two_allowed_names(self):
        # A name containing a space must not match across two entries of the allowed list.
        names = {
            'two sidecars': ' '.join(f'{BASENAME}.{suffix}' for suffix in SIDECARS[:2]),
            'the two reports': ' '.join(REPORTS),
        }
        for description, name in names.items():
            with self.subTest(description), tempfile.TemporaryDirectory() as tmp:
                done, out = self.export(tmp, self.staged(tmp, [name]))
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn('Unexpected staged artifact', done.stderr)
                self.assertFalse(out.exists())

    def test_rejects_entries_that_are_not_plain_files(self):
        def replace(staged, make):
            path = staged / f'{BASENAME}.cdx.json'
            path.unlink()
            make(path)
        changes = {
            'a symlink': lambda staged: replace(staged, lambda p: p.symlink_to(f'{BASENAME}.provenance.json')),
            'a directory': lambda staged: replace(staged, lambda p: p.mkdir()),
        }
        for description, change in changes.items():
            with self.subTest(description), tempfile.TemporaryDirectory() as tmp:
                staged = self.staged(tmp)
                change(staged)
                done, out = self.export(tmp, staged)
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertFalse(out.exists())

    def test_rejects_an_empty_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'staged').mkdir()
            done, out = self.export(tmp, Path(tmp) / 'staged')
            self.assertEqual(done.returncode, 1)
            self.assertFalse(out.exists())

    def test_rejects_a_symlinked_directory_even_with_expected_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            elsewhere = self.staged(tmp)  # stands for a directory in the signing container, such as the key volume
            link = Path(tmp) / 'staging-artifacts'
            link.symlink_to(elsewhere)
            done, out = self.export(tmp, link)
            self.assertEqual(done.returncode, 1)
            self.assertIn('not a directory', done.stderr)
            self.assertFalse(out.exists())


if __name__ == '__main__':
    unittest.main()
