"""Packaged self-signed certificates are end-entity, and the openSUSE key stays out of the trust store.

req -x509 defaults to the v3_ca extensions (basicConstraints CA:TRUE). -addext cannot override
them on OpenSSL 1.1.1: it appends a second, conflicting basicConstraints, so -extensions v3_req
is used. On openSUSE a certificate in a trust-anchor directory becomes a system-wide CA, and
/etc/ssl/private is 0700, which would lock the kasmvnc-cert group out of the key.

Upgrades take the old openSUSE file out of the trust store: the package's own certificate (its
subject, self-signed) is deleted and a config line naming it is repointed; anything else is kept
as a root-only copy and reported, as is a file that cannot be removed. The specs' %post and the
portable RPM's migrate-legacy-tls share that code.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
OPENSUSE_SPECS = sorted((ROOT / 'opensuse').glob('*.spec'))
MIGRATE_HELPER = ROOT / 'builder/portable/migrate-legacy-tls'
GENERATORS = [*OPENSUSE_SPECS, *(ROOT / 'fedora').glob('*.spec'), *(ROOT / 'oracle').glob('*.spec'),
              ROOT / 'alpine/kasmvncserver/kasmvncserver.post-install', ROOT / 'builder/portable/initialize-tls']
LEGACY_CERT = 'usr/share/pki/trust/anchors/kasmvnc.pem'
NEW_CERT = 'etc/pki/tls/private/kasmvnc.pem'
PACKAGE_SUBJECT = '/C=US/ST=VA/L=None/O=None/OU=DoFu/CN=kasm/emailAddress=none@none.none'
SHARED_FUNCTIONS = ['kasmvnc_warn', 'kasmvnc_note', 'is_package_certificate', 'remove_legacy_entry',
                    'remove_legacy_trust_anchor', 'migrate_legacy_config']
# Stand-ins for commands that would change the host or need the kasmvnc-cert group. Test
# certificates are text whose "subject:" and "issuer:" lines are what openssl x509 -subject
# and -issuer report.
POST_STUBS = {
    'getent': 'exit 0',
    'groupadd': 'exit 0',
    'chgrp': 'exit 0',
    'logger': 'printf "logger %s\\n" "$*" >> "$STUB_LOG"',
    'update-ca-certificates': 'echo update-ca-certificates >> "$STUB_LOG"; exit "$UPDATE_CA_STATUS"',
    'openssl': '''if [ "$1" = x509 ]; then
  for arg; do case $arg in -subject|-issuer) field=${arg#-} ;; esac; done
  while [ $# -gt 0 ] && [ "$1" != -in ]; do shift; done
  sed -n "s/^$field: /$field=/p" "$2"; exit 0
fi
while [ $# -gt 0 ]; do [ "$1" = -out ] && : > "$2"; shift; done''',
}


def legacy_pem(subject, issuer=None):
    """The test stand-in for an old trust-anchor file; self-signed unless issuer is given."""
    return 'subject: %s\nissuer: %s\nkey and certificate\n' % (subject, issuer or subject)


def certificate_commands(path):
    joined = re.sub(r'\\\n\s*', ' ', path.read_text())
    return [line.strip() for line in joined.splitlines() if re.search(r'\bopenssl req\b.*-x509', line)]


def post_scriptlet(spec):
    return spec.read_text().split('\n%post\n', 1)[1].split('\n%postun', 1)[0]


def shell_function(text, name):
    match = re.search(r'^([ \t]*)%s\(\) \{\n.*?^\1\}\n' % name, text, re.M | re.S)
    return textwrap.dedent(match.group(0)) if match else None


class Certificates(unittest.TestCase):
    def test_generated_certificates_are_not_ca_capable(self):
        commands = [(p, c) for p in GENERATORS for c in certificate_commands(p)]
        self.assertGreaterEqual(len(commands), 7)
        for path, command in commands:
            self.assertIn('-extensions v3_req', command, str(path.relative_to(ROOT)))
            self.assertNotIn('-addext', command, str(path.relative_to(ROOT)))

    def test_opensuse_key_and_certificate_stay_out_of_trust_anchor_directories(self):
        self.assertEqual([p.name for p in OPENSUSE_SPECS], ['kasmvncserver.spec', 'kasmvncserver16.spec'])
        for path in OPENSUSE_SPECS:
            text = path.read_text()
            self.assertEqual(re.findall(r'^KEY_DIR=(\S+)$', text, re.M), ['/etc/pki/tls/private'], path.name)
            self.assertIn('local cert_dir=/etc/pki/tls/private', text)
            for line in text.splitlines():
                if 'trust/anchors' in line and not line.lstrip().startswith('#'):
                    # Whole words only: the cleanup of the old location is named legacy_cert_file.
                    placing = re.search(r'(?<!\w)(pem_certificate|pem_key|-keyout|-out|KEY_DIR|cert_dir|cert_file)(?!\w)', line)
                    self.assertIsNone(placing, '%s: %s' % (path.name, line.strip()))


class LegacyCertificateMigration(unittest.TestCase):
    """Runs each spec's %post and the portable helper against a temporary root."""

    # (name, script, whether it also generates the new certificate)
    SCRIPTS = [*((spec.name, post_scriptlet(spec), True) for spec in OPENSUSE_SPECS),
               (MIGRATE_HELPER.name, MIGRATE_HELPER.read_text(), False)]
    EDITED = 'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key: {cert}  # site key\n'

    def run_script(self, script, subject=PACKAGE_SUBJECT, issuer=None, config='#     pem_certificate: {cert}\n',
                   prepare=None, update_ca_status=0, stubs=None, legacy_kept=False):
        """subject=None: no legacy file. config is formatted with the legacy path as {cert}.
        stubs adds to POST_STUBS. Returns (root, stderr, stub log); root lasts until the test ends."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root, bin_dir, log = Path(tmp.name, 'root'), Path(tmp.name, 'bin'), Path(tmp.name, 'stub.log')
        bin_dir.mkdir()
        log.touch()
        for name, body in {**POST_STUBS, **(stubs or {})}.items():
            (bin_dir / name).write_text('#!/bin/sh\n%s\n' % body)
            (bin_dir / name).chmod(0o755)
        for directory in ['etc/pki', 'etc/kasmvnc', 'usr/share/pki/trust/anchors']:
            (root / directory).mkdir(parents=True)
            (root / directory).chmod(0o755)
        if subject:
            (root / LEGACY_CERT).write_text(legacy_pem(subject, issuer))
        (root / 'etc/kasmvnc/kasmvnc.yaml').write_text(config.format(cert=root / LEGACY_CERT))
        if prepare:
            prepare(root)
        script = script.replace('/etc/', '%s/etc/' % root).replace('/usr/share/pki/', '%s/usr/share/pki/' % root)
        result = subprocess.run(['sh', '-c', script], capture_output=True, text=True, env={
            **os.environ, 'PATH': '%s:%s' % (bin_dir, os.environ['PATH']),
            'STUB_LOG': str(log), 'UPDATE_CA_STATUS': str(update_ca_status)})
        self.assertEqual(result.returncode, 0, result.stderr)
        legacy = root / LEGACY_CERT
        self.assertEqual(legacy.exists() or legacy.is_symlink(), legacy_kept)
        return root, result.stderr, log.read_text()

    def backups(self, root):
        return sorted((root / 'etc/pki/tls/private').glob('kasmvnc-legacy-*'))

    @staticmethod
    def link_site_certificate(root):
        """An admin's trust anchor: a relative symlink, which the warnings resolve."""
        target = root / 'srv/site.pem'
        target.parent.mkdir()
        target.write_text('site\n')
        target.chmod(0o640)
        (root / LEGACY_CERT).symlink_to(os.path.relpath(target, (root / LEGACY_CERT).parent))

    def test_package_certificate_is_deleted(self):
        for name, script, generates in self.SCRIPTS:
            with self.subTest(script=name):
                root, stderr, log = self.run_script(script)
                self.assertNotIn('WARNING', stderr)
                self.assertIn('update-ca-certificates', log)
                self.assertEqual(self.backups(root), [])
                self.assertEqual((root / NEW_CERT).is_file(), generates)

    def test_fresh_install_leaves_the_trust_store_alone(self):
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                _, stderr, log = self.run_script(script, subject=None)
                self.assertNotIn('WARNING', stderr)
                self.assertNotIn('update-ca-certificates', log)

    def test_trust_store_refresh_failure_is_reported(self):
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                _, stderr, log = self.run_script(script, update_ca_status=1)
                self.assertIn('update-ca-certificates failed', stderr)
                self.assertIn('logger -t kasmvncserver -p user.warning -- WARNING: removed', log)

    def test_config_naming_the_package_certificate_is_repointed(self):
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                root, stderr, log = self.run_script(script, config=self.EDITED)
                config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                self.assertEqual(config, self.EDITED.format(cert=root / NEW_CERT))
                self.assertIn('updated pem_certificate/pem_key', stderr)
                self.assertIn('-p user.notice', log)
                self.assertNotIn('WARNING', stderr)

    def test_config_that_cannot_be_safely_edited_is_reported(self):
        def symlinked_config(root):
            config = root / 'etc/kasmvnc/kasmvnc.yaml'
            target = root / 'etc/kasmvnc/managed.yaml'
            config.rename(target)
            config.symlink_to(target)

        cases = [
            ('quoted value', {'config': '    pem_certificate: "{cert}"\n'}),
            ('symlinked config', {'config': self.EDITED, 'prepare': symlinked_config}),
        ]
        for name, script, _ in self.SCRIPTS:
            for case, options in cases:
                with self.subTest(script=name, case=case):
                    root, stderr, log = self.run_script(script, **options)
                    config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                    self.assertEqual(config, options['config'].format(cert=root / LEGACY_CERT))
                    self.assertIn('which has been removed; point pem_certificate and pem_key at %s\n'
                                  % (root / NEW_CERT), stderr)
                    self.assertNotIn('updated pem_certificate', stderr)

    def test_administrator_certificate_is_kept_root_only(self):
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                root, stderr, log = self.run_script(script, subject='/CN=vnc.example.com', config=self.EDITED)
                [backup] = self.backups(root)
                self.assertEqual(backup.read_text(), legacy_pem('/CN=vnc.example.com'))
                self.assertEqual(backup.stat().st_mode & 0o777, 0o600)
                self.assertIn('was not the certificate this package generated', stderr)
                self.assertIn('was not the certificate this package generated', log)
                self.assertIn('update-ca-certificates\n', log)
                # Not repointed: the advice names the admin's copy, not only the package's certificate.
                config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                self.assertEqual(config, self.EDITED.format(cert=root / LEGACY_CERT))
                self.assertIn('which was moved to %s (root only); point pem_certificate and pem_key at '
                              'your certificate' % backup, stderr)

    def test_administrator_certificate_that_cannot_be_copied_stays(self):
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                root, stderr, log = self.run_script(
                    script, subject='/CN=vnc.example.com', config=self.EDITED,
                    stubs={'mktemp': 'exit 1'}, legacy_kept=True)
                self.assertEqual((root / LEGACY_CERT).read_text(), legacy_pem('/CN=vnc.example.com'))
                config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                self.assertEqual(config, self.EDITED.format(cert=root / LEGACY_CERT))
                self.assertIn('could not copy', stderr)
                # The config still works, so no "has been removed" warning contradicts the one above.
                self.assertNotIn('still names', stderr)
                self.assertNotIn('update-ca-certificates', log.splitlines())
                self.assertEqual(self.backups(root), [])

    def test_administrator_symlink_target_is_untouched(self):
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                root, stderr, _ = self.run_script(script, subject=None, config=self.EDITED,
                                                  prepare=self.link_site_certificate)
                target = root / 'srv/site.pem'
                self.assertEqual((target.read_text(), target.stat().st_mode & 0o777), ('site\n', 0o640))
                self.assertIn('removed the symlink', stderr)
                self.assertEqual(self.backups(root), [])
                config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                self.assertEqual(config, self.EDITED.format(cert=root / LEGACY_CERT))
                self.assertIn('point pem_certificate and pem_key at its target, %s\n'
                              % os.path.realpath(target), stderr)

    def test_ca_issued_certificate_with_the_package_subject_is_kept(self):
        # Only a self-signed certificate with the package's subject counts as the package's own.
        for name, script, _ in self.SCRIPTS:
            with self.subTest(script=name):
                root, stderr, _ = self.run_script(script, issuer='/CN=Example Internal CA', config=self.EDITED)
                [backup] = self.backups(root)
                self.assertEqual(backup.read_text(), legacy_pem(PACKAGE_SUBJECT, '/CN=Example Internal CA'))
                self.assertIn('was not the certificate this package generated', stderr)
                config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                self.assertEqual(config, self.EDITED.format(cert=root / LEGACY_CERT))

    def test_trust_anchor_that_cannot_be_removed_is_reported(self):
        # As on a read-only mount or with an immutable file; other paths (the admin's copy) go through.
        failing_rm = ('for arg; do case $arg in */trust/anchors/kasmvnc.pem) '
                      'echo "rm: cannot remove $arg: Read-only file system" >&2; exit 1 ;; esac; done\n'
                      'PATH=${PATH#*:}\nexec rm "$@"')
        cases = [
            ('package certificate', {}),
            ('administrator certificate', {'subject': '/CN=vnc.example.com'}),
            ('administrator symlink', {'subject': None, 'prepare': self.link_site_certificate}),
        ]
        for name, script, _ in self.SCRIPTS:
            for case, options in cases:
                with self.subTest(script=name, case=case):
                    root, stderr, log = self.run_script(script, config=self.EDITED, stubs={'rm': failing_rm},
                                                        legacy_kept=True, **options)
                    self.assertIn('could not remove', stderr)
                    self.assertIn('WARNING: could not remove', log)
                    # Nothing claims success: no repointed config, removal or move message, or refresh.
                    config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                    self.assertEqual(config, self.EDITED.format(cert=root / LEGACY_CERT))
                    for claim in ('updated pem_certificate', 'removed the symlink', 'moved it out', 'still names'):
                        self.assertNotIn(claim, stderr)
                    self.assertNotIn('update-ca-certificates', log.splitlines())
                    self.assertEqual(self.backups(root), [])

    def test_key_directory_that_blocks_the_group_is_reported(self):
        def restrictive_key_directory(root):
            (root / 'etc/pki/tls/private').mkdir(parents=True)
            (root / 'etc/pki/tls').chmod(0o755)
            (root / 'etc/pki/tls/private').chmod(0o700)

        for spec in OPENSUSE_SPECS:
            with self.subTest(spec=spec.name):
                _, stderr, _ = self.run_script(post_scriptlet(spec), prepare=restrictive_key_directory)
                self.assertIn('/etc/pki/tls/private is not searchable', stderr)

    def test_spec_scriptlets_contain_no_rpm_macros(self):
        # This harness reads %post as plain text, but rpm expands it: %S becomes %SOURCE on
        # rpm 4.14 and is an error on 4.20. Only stat's %A is known to pass through.
        for spec in OPENSUSE_SPECS:
            with self.subTest(spec=spec.name):
                self.assertEqual(re.findall(r'%[\w{(%]', post_scriptlet(spec)), ['%A'])

    def test_specs_and_portable_helper_share_the_migration(self):
        helper = MIGRATE_HELPER.read_text()
        for spec in OPENSUSE_SPECS:
            post = post_scriptlet(spec)
            for name in SHARED_FUNCTIONS:
                with self.subTest(spec=spec.name, function=name):
                    self.assertIsNotNone(shell_function(helper, name))
                    self.assertEqual(shell_function(post, name), shell_function(helper, name))
            for variable in ('legacy_cert_file', 'new_cert_file', 'legacy_outcome'):
                pattern = r'^\s*%s=(\S+)$' % variable
                self.assertEqual(re.findall(pattern, post, re.M), re.findall(pattern, helper, re.M), variable)


if __name__ == '__main__':
    unittest.main()
