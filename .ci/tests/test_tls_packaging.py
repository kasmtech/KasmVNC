"""Packaged self-signed certificates are end-entity, and the openSUSE key stays out of the trust store.

req -x509 defaults to the extensions the host's openssl.cnf names, which the stock files set to
v3_ca (basicConstraints CA:TRUE). -addext cannot override them on OpenSSL 1.1.1: it appends a
second, conflicting basicConstraints. A host's v3_req section may be missing or differ, so each
generator passes its own request config with -config. On openSUSE a certificate in a
trust-anchor directory becomes a system-wide CA, and /etc/ssl/private is 0700, which would lock
the kasmvnc-cert group out of the key.

Upgrades take the old openSUSE file out of the trust store: the package's own certificate (its
subject, self-signed) is deleted and the config lines naming it are repointed, unless another
pem_certificate or pem_key value would be left paired with the new key; anything else is kept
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
INITIALIZE_TLS = ROOT / 'builder/portable/initialize-tls'
ALPINE_POST_INSTALL = ROOT / 'alpine/kasmvncserver/kasmvncserver.post-install'
RPM_SPECS = [*OPENSUSE_SPECS, *(ROOT / 'fedora').glob('*.spec'), *(ROOT / 'oracle').glob('*.spec')]
REQUEST_CONFIG = ('[req]\ndistinguished_name = dn\nx509_extensions = ext\n[dn]\n[ext]\n'
                  'basicConstraints = CA:FALSE\n')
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
            name = str(path.relative_to(ROOT))
            self.assertIn('-config "$request_config"', command, name)
            self.assertNotIn('-extensions', command, name)
            self.assertNotIn('-addext', command, name)

    def test_request_config_is_the_same_in_every_generator(self):
        for path in GENERATORS:
            with self.subTest(generator=str(path.relative_to(ROOT))):
                written = re.findall(r"printf '([^']*)' > \"\$request_config\"", path.read_text())
                self.assertEqual([text.replace('\\n', '\n') for text in written], [REQUEST_CONFIG])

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


class GeneratedCertificates(unittest.TestCase):
    """Runs each generator's own code with the real openssl under a temporary root."""

    # What a host's openssl.cnf may hold: no v3_req section, or one that makes a CA.
    HOST_CONFIGS = {
        'no v3_req': '[req]\ndistinguished_name = dn\n[dn]\n',
        'CA v3_req': '[req]\ndistinguished_name = dn\nx509_extensions = v3_req\n[dn]\n'
                     '[v3_req]\nbasicConstraints = CA:TRUE\nkeyUsage = keyCertSign\n',
    }
    # Stand-ins for commands that would change the host or need the kasmvnc-cert group.
    STUBS = {'getent': 'exit 0', 'groupadd': 'exit 0', 'addgroup': 'exit 0', 'chgrp': 'exit 0'}

    @staticmethod
    def script(path):
        """(shell, text) for a generator. A spec's make_self_signed_certificate runs alone."""
        if path == INITIALIZE_TLS:
            return 'sh', path.read_text()
        if path == ALPINE_POST_INSTALL:
            return 'bash', path.read_text()
        function = shell_function(post_scriptlet(path), 'make_self_signed_certificate')
        return 'bash', ('kasmvnc_group=kasmvnc-cert\nkasmvnc_warn() { echo "$*" >&2; }\n'
                        '%smake_self_signed_certificate\n' % function)

    def generate(self, path, host_config=None, stubs=None, closed_stderr=False):
        """Returns (completed process, key directory). host_config is the text of OPENSSL_CONF's file."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root, bin_dir = Path(tmp.name, 'root'), Path(tmp.name, 'bin')
        bin_dir.mkdir()
        for name, body in {**self.STUBS, **(stubs or {})}.items():
            (bin_dir / name).write_text('#!/bin/sh\n%s\n' % body)
            (bin_dir / name).chmod(0o755)
        for directory in ('etc/pki/tls/private', 'etc/ssl/private'):
            (root / directory).mkdir(parents=True)
        env = {**os.environ, 'PATH': '%s:%s' % (bin_dir, os.environ['PATH'])}
        if host_config is not None:
            host_conf = Path(tmp.name, 'host-openssl.cnf')
            host_conf.write_text(host_config)
            env['OPENSSL_CONF'] = str(host_conf)
        shell, text = self.script(path)
        if closed_stderr:
            text = 'exec 2>&-\n' + text
        result = subprocess.run([shell, '-c', text.replace('/etc/', '%s/etc/' % root)],
                                capture_output=True, text=True, env=env)
        return result, root / ('etc/ssl/private' if path == ALPINE_POST_INSTALL else 'etc/pki/tls/private')

    @staticmethod
    def openssl(*args):
        return subprocess.run(['openssl', *args], capture_output=True, text=True)

    def test_certificate_is_end_entity_whatever_the_host_config(self):
        for path in GENERATORS:
            subject = '/CN=KasmVNC' if path == INITIALIZE_TLS else PACKAGE_SUBJECT
            for label, host_config in self.HOST_CONFIGS.items():
                with self.subTest(generator=str(path.relative_to(ROOT)), host_config=label):
                    result, key_dir = self.generate(path, host_config)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    # Only the certificate is left, not the request config.
                    self.assertEqual([entry.name for entry in key_dir.iterdir()], ['kasmvnc.pem'])
                    cert = str(key_dir / 'kasmvnc.pem')
                    text = self.openssl('x509', '-in', cert, '-noout', '-text').stdout
                    self.assertEqual(re.findall(r'Basic Constraints:.*\n\s*(CA:\w+)', text), ['CA:FALSE'])
                    # is_package_certificate matches this subject.
                    shown = self.openssl('x509', '-in', cert, '-noout', '-subject', '-nameopt', 'compat')
                    self.assertEqual(shown.stdout.strip(), 'subject=' + subject)
                    self.assertEqual(self.openssl('pkey', '-in', cert, '-noout').returncode, 0)

    def test_failed_generation_leaves_nothing_behind(self):
        for path in GENERATORS:
            with self.subTest(generator=str(path.relative_to(ROOT))):
                _, key_dir = self.generate(path, stubs={'openssl': 'exit 1'})
                self.assertEqual(list(key_dir.iterdir()), [])

    # As in a directory that allows creating files but not deleting them: the request config stays.
    REFUSE_REQUEST_CONFIG_RM = ('for arg; do\n'
                                '  if [ -f "$arg" ] && grep -q "x509_extensions = ext" "$arg"; then\n'
                                '    echo "rm: cannot remove $arg: Operation not permitted" >&2; exit 1\n'
                                '  fi\n'
                                'done\n'
                                'PATH=${PATH#*:}\nexec rm "$@"')

    def test_failed_cleanup_never_leaves_an_unfinished_certificate(self):
        for path in GENERATORS:
            with self.subTest(generator=str(path.relative_to(ROOT))):
                result, key_dir = self.generate(path, stubs={'rm': self.REFUSE_REQUEST_CONFIG_RM})
                cert = key_dir / 'kasmvnc.pem'
                self.assertIn('Operation not permitted', result.stderr)  # the cleanup was attempted and refused
                if path == INITIALIZE_TLS:
                    # It publishes only at the end, so it stops with no certificate and a later run generates one.
                    self.assertNotEqual(result.returncode, 0)
                    self.assertFalse(cert.exists())
                else:
                    # The certificate is finished (openssl writes it 0600) and the failure does not fail the install.
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(cert.stat().st_mode & 0o777, 0o640)
                if path == ALPINE_POST_INSTALL:
                    self.assertIn('could not remove', result.stderr)

    def test_alpine_hook_survives_an_unwritable_cleanup_warning(self):
        # The warning for the refused removal goes to a closed stderr and fails too; the hook still succeeds.
        result, key_dir = self.generate(ALPINE_POST_INSTALL, stubs={'rm': self.REFUSE_REQUEST_CONFIG_RM},
                                        closed_stderr=True)
        self.assertEqual(result.returncode, 0)
        self.assertEqual((key_dir / 'kasmvnc.pem').stat().st_mode & 0o777, 0o640)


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
        (root / 'etc/kasmvnc/kasmvnc.yaml').write_text(config.format(cert=root / LEGACY_CERT), encoding='utf-8')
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

    def test_config_naming_only_part_of_the_pair_is_repointed(self):
        # The other half comes from the shipped defaults (or already names the replacement).
        def certificate_already_repointed(root):
            (root / 'etc/kasmvnc/kasmvnc.yaml').write_text(
                'network:\n  ssl:\n    pem_certificate: %s\n    pem_key: %s\n' % (root / NEW_CERT, root / LEGACY_CERT))

        cases = [
            ('only pem_key', {'config': 'network:\n  ssl:\n    pem_key: {cert}\n'}),
            ('certificate already repointed', {'prepare': certificate_already_repointed}),
        ]
        for name, script, _ in self.SCRIPTS:
            for case, options in cases:
                with self.subTest(script=name, case=case):
                    root, stderr, _ = self.run_script(script, **options)
                    config = (root / 'etc/kasmvnc/kasmvnc.yaml').read_text()
                    self.assertNotIn(str(root / LEGACY_CERT), config)
                    self.assertIn(str(root / NEW_CERT), config)
                    self.assertIn('updated pem_certificate/pem_key', stderr)
                    self.assertNotIn('WARNING', stderr)

    def test_empty_key_setting_does_not_block_the_repoint(self):
        # An empty value or ~ is undefined for the launcher (YAML::Tiny): it names no other file.
        configs = [
            'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:\n',
            'network:\n  ssl:\n    pem_key: ~  # the certificate file holds the key\n    pem_certificate: {cert}\n',
            # Nothing deeper follows the empty key, whatever comes next.
            'network:\n  ssl:\n    pem_key:\n    pem_certificate: {cert}\n  require_ssl: true\n',
            'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:\n\n# end of ssl\nother:\n  setting: 1\n',
            # A sibling that only starts with a dash is a key, not a list item.
            'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:\n    -dash-name: 1\n',
        ]
        for name, script, _ in self.SCRIPTS:
            for config in configs:
                with self.subTest(script=name, config=config):
                    root, stderr, _ = self.run_script(script, config=config)
                    self.assertEqual((root / 'etc/kasmvnc/kasmvnc.yaml').read_text(),
                                     config.format(cert=root / NEW_CERT))
                    self.assertIn('updated pem_certificate/pem_key', stderr)
                    self.assertNotIn('WARNING', stderr)

    def test_only_the_first_yaml_document_is_read_and_edited(self):
        # The launcher loads only the first document (unix/KasmVNC/Config.pm).
        pair = 'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key: {cert}\n'
        other_key = 'network:\n  ssl:\n    pem_key: /etc/ssl/other.key\n'
        cases = [
            ('later document sets another key', pair, '---\n' + other_key),
            ('later document names the legacy file', pair, '---\nnetwork:\n  ssl:\n    pem_certificate: {cert}\n'),
            ('leading and closing document markers', '---\n' + pair, '...\n---\n' + other_key),
            # YAML::Tiny accepts a directive before the first marker, so it is not content.
            ('directive before the first marker', '%YAML 1.1\n---\n' + pair, '---\n' + other_key),
            ('comment on the first marker', '--- # site config\n' + pair, '---\n' + other_key),
            # Both launchers accept a UTF-8 byte-order mark before the first line.
            ('byte-order mark before a comment', '﻿# site config\n---\n' + pair, '---\n' + other_key),
            ('byte-order mark before a directive', '﻿%YAML 1.1\n---\n' + pair, '---\n' + other_key),
            ('byte-order mark and CRLF line endings',
             '﻿# site config\r\n---\r\n' + pair.replace('\n', '\r\n'), '---\r\n' + other_key.replace('\n', '\r\n')),
        ]
        for name, script, _ in self.SCRIPTS:
            for case, first, later in cases:
                with self.subTest(script=name, case=case):
                    root, stderr, _ = self.run_script(script, config=first + later)
                    self.assertEqual((root / 'etc/kasmvnc/kasmvnc.yaml').read_bytes().decode('utf-8'),
                                     first.format(cert=root / NEW_CERT) + later.format(cert=root / LEGACY_CERT))
                    self.assertIn('updated pem_certificate/pem_key', stderr)
                    self.assertNotIn('WARNING', stderr)

    def test_config_pairing_the_package_key_with_another_value_is_left_alone(self):
        # Repointing one half would pair an administrator's certificate with a key it was not issued for.
        cases = [
            ('another certificate', 'network:\n  ssl:\n    pem_certificate: /etc/ssl/site.crt\n    pem_key: {cert}\n'),
            ('another key', 'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key: /etc/ssl/site.key\n'),
            ('quoted certificate', 'network:\n  ssl:\n    pem_certificate: "{cert}"\n    pem_key: {cert}\n'),
            # YAML::Tiny reads null as the string "null", not as no value.
            ('null string key', 'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key: null\n'),
            # libyaml (the native launcher) reads a value on the next, deeper line; the key is not empty.
            ('key value on the next line',
             'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:\n      /etc/ssl/site.key\n'),
            ('key value after a comment line',
             'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:  # site key\n      # below\n      /etc/ssl/site.key\n'),
            ('certificate value on the next line',
             'network:\n  ssl:\n    pem_certificate:\n      /etc/ssl/site.crt\n    pem_key: {cert}\n'),
            # A list under a key may sit at the key's own indent.
            ('list item at the same indent',
             'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:\n    - /etc/ssl/site.key\n'),
            ('bare dash at the same indent', 'network:\n  ssl:\n    pem_certificate: {cert}\n    pem_key:\n    -\n'),
            ('split pair, then a document with a legacy pair',
             'network:\n  ssl:\n    pem_certificate: /etc/ssl/site.crt\n    pem_key: {cert}\n'
             '---\nnetwork:\n  ssl:\n    pem_certificate: {cert}\n    pem_key: {cert}\n'),
        ]
        for name, script, _ in self.SCRIPTS:
            for case, config in cases:
                with self.subTest(script=name, case=case):
                    root, stderr, log = self.run_script(script, config=config)
                    self.assertEqual((root / 'etc/kasmvnc/kasmvnc.yaml').read_text(),
                                     config.format(cert=root / LEGACY_CERT))
                    self.assertIn('so nothing was repointed; set both to a matching pair: %s ' % (root / NEW_CERT),
                                  stderr)
                    self.assertIn('-p user.warning -- WARNING: ', log)
                    self.assertNotIn('updated pem_certificate', stderr)
                    # One warning, not this one and the generic "point both at" advice as well.
                    self.assertNotIn('which has been removed; point pem_certificate', stderr)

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
                # Only the copy fails; the new certificate's own mktemp goes through.
                failing_copy = ('case "$*" in *kasmvnc-legacy-*) exit 1 ;; esac\n'
                                'PATH=${PATH#*:}\nexec mktemp "$@"')
                root, stderr, log = self.run_script(
                    script, subject='/CN=vnc.example.com', config=self.EDITED,
                    stubs={'mktemp': failing_copy}, legacy_kept=True)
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
        for spec in RPM_SPECS:
            with self.subTest(spec=str(spec.relative_to(ROOT))):
                self.assertEqual(re.findall(r'%[\w{(%]', post_scriptlet(spec)),
                                 ['%A'] if spec in OPENSUSE_SPECS else [])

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
