"""Windows functional tiers: same-pipeline MSI, manual and nonblocking."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[2]
TIERS = {'functional_test_windows_standard': 'standard',
         'functional_test_windows_extended': 'extended'}


def resolved_job(ci, name):
    """The job with its extends template merged in, as GitLab does for maps."""
    job = dict(ci[name])
    base = dict(ci[job.pop('extends')])
    variables = {**base.get('variables', {}), **job.pop('variables', {})}
    base.update(job)
    base['variables'] = variables
    return base


class WindowsFunctionalJobs(unittest.TestCase):
    def setUp(self):
        self.ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())

    def test_tiers_are_manual_nonblocking_and_named_for_reports(self):
        for name, tier in TIERS.items():
            job = resolved_job(self.ci, name)
            self.assertEqual(job['rules'], [{'when': 'manual', 'allow_failure': True}], name)
            self.assertEqual(job['variables']['WINDOWS_TIER'], tier)
            self.assertEqual(job['variables']['FUNCTIONAL_TEST_TIER'], 'windows-' + tier)
            self.assertIn('KASM_TEST_VM_TTL_MINUTES', job['variables'])

    def test_tiers_install_this_pipelines_msi_before_any_launch(self):
        for name in TIERS:
            job = resolved_job(self.ci, name)
            self.assertEqual(job['needs'], [
                {'job': 'windows_x64_msi', 'artifacts': True, 'optional': True},
                {'job': 'windows_x64_msi_signed', 'artifacts': True, 'optional': True},
            ])
            launch = next(command for command in job['script'] if 'virtualization.windows_matrix' in command)
            self.assertIn('--tier "$WINDOWS_TIER"', launch)
            self.assertLess(job['script'].index('prepare_windows_functional_tests'), job['script'].index(launch))
            self.assertIn('requirements-windows.txt', ' '.join(job['before_script']))
            self.assertIn('chromium', ' '.join(job['before_script']))

    def test_cleanup_runs_from_after_script(self):
        job = resolved_job(self.ci, 'functional_test_windows_standard')
        cleanup = ' '.join(job['after_script'])
        self.assertIn('virtualization cleanup --state .vm/windows-state.json', cleanup)
        self.assertEqual(job['artifacts']['when'], 'always')


class WindowsFunctionalHelper(unittest.TestCase):
    def prepare(self, root):
        script = f'''source "{ROOT}/.ci/helpers.sh"
prepare_windows_functional_tests
printf '%s\\n' "$KASMVNC_WINDOWS_MSI_PATH" > "{root}/selected-msi.txt"
printf '%s\\n' "${{KASMVNC_WINDOWS_ARTIFACT_COMMIT:-unset}}" > "{root}/artifact-commit.txt"
pwd > "{root}/cwd.txt"
'''
        return subprocess.run(['bash', '-eu', '-c', script], cwd=root, text=True, capture_output=True,
                              env={**os.environ, 'CI': '1', 'CI_COMMIT_SHA': 'abcdef' + '1' * 34, 'KASMVNC_WINDOWS_ARTIFACT_COMMIT': 'a' * 40})

    def fixture(self, root, checksum=True):
        (root / 'kasmvnc-functional-tests').mkdir()
        directory = root / 'output' / 'windows_x64_msi'
        directory.mkdir(parents=True)
        (directory / 'kasmvncserver_windows_x64.msi').write_bytes(b'fixture msi')
        if checksum:
            (directory / 'kasmvncserver_windows_x64.msi.sha256').write_text('00  kasmvncserver_windows_x64.msi\n')
        return directory / 'kasmvncserver_windows_x64.msi'

    def test_selects_the_local_msi_and_drops_s3_selection(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            msi = self.fixture(root)
            result = self.prepare(root)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((root / 'selected-msi.txt').read_text().strip(), str(msi.resolve()))
            self.assertEqual((root / 'artifact-commit.txt').read_text().strip(), 'unset')
            self.assertEqual((root / 'cwd.txt').read_text().strip(),
                             str((root / 'kasmvnc-functional-tests').resolve()))

    def test_missing_checksum_fails_before_launch(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root, checksum=False)
            result = self.prepare(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((root / 'selected-msi.txt').exists())
            self.assertIn('windows_x64_msi', result.stderr)


if __name__ == '__main__':
    unittest.main()
