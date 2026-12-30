"""Keep development pipelines independent of merge-request state."""
from pathlib import Path
import unittest
import yaml

ROOT = Path(__file__).resolve().parents[2]


class PipelinePolicy(unittest.TestCase):
    def test_one_branch_workflow_without_mr_overrides(self):
        root = yaml.safe_load((ROOT / '.gitlab-ci.yml').read_text())
        self.assertEqual(root['include'], [{'local': '.ci/build-pipeline.yml'}])
        self.assertEqual(root['workflow']['rules'], [
            {'if': '$CI_COMMIT_TAG', 'when': 'never'},
            {'if': '$CI_PIPELINE_SOURCE == "merge_request_event"', 'when': 'never'},
            {'if': '$CI_COMMIT_BRANCH'},
        ])

    def test_all_native_profiles_and_required_minimal_are_unconditional(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        for name in ('.build_portable', '.test_portable', 'functional_test'):
            self.assertEqual(ci[name]['rules'], [{'when': 'on_success'}])
            self.assertFalse(ci[name]['allow_failure'])
        groups = set()
        for arch, tag in [('amd64', 'oci-fixed-amd'), ('arm64', 'oci-fixed-arm')]:
            for libc in ('', 'musl_'):
                job = ci['build_portable_' + libc + arch]
                self.assertEqual(job['tags'], [tag])
                groups.add(job['resource_group'])
        self.assertEqual(len(groups), 4)
        self.assertEqual(ci['functional_test']['needs'], ['build_portable_amd64'])

    def test_freshness_is_advisory_and_independent_of_builds(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        job = ci['submodule_freshness']
        self.assertEqual(job['stage'], 'functional_test')
        self.assertTrue(job['allow_failure'])
        self.assertEqual(job['needs'], [])
        self.assertEqual(job['services'], [])
        self.assertEqual(job['retry'], 0)
        self.assertEqual(job['variables']['GIT_SUBMODULE_STRATEGY'], 'none')

    def test_windows_package_builds_on_hosted_windows_and_uploads_from_linux(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        build, upload = ci['windows_x64_build'], ci['windows_x64_upload']
        self.assertEqual(build['tags'], ['saas-windows-medium-amd64'])
        self.assertEqual(build['services'], [])
        self.assertEqual(build['needs'], ['build_www'])
        self.assertEqual(build['artifacts']['paths'], ['output/windows_x64/'])
        self.assertTrue(any('.ci/windows-build.ps1' in line for line in build['script']))
        self.assertTrue((ROOT / '.ci/windows-build.ps1').is_file())
        # S3 credentials are only used on the project's own Linux runners.
        self.assertEqual(upload['tags'], ['oci-fixed-amd'])
        # The MSI is optional so a failed MSI build never blocks the zip upload.
        self.assertEqual(upload['needs'], [
            {'job': 'windows_x64_build', 'artifacts': True},
            {'job': 'windows_x64_msi', 'artifacts': True, 'optional': True},
            {'job': 'windows_x64_msi_signed', 'artifacts': True, 'optional': True},
        ])
        self.assertEqual(upload['script'], ['upload_windows_package'])
        stages = ci['stages']
        self.assertLess(stages.index(upload['stage']), stages.index('upload_build_preview'))
        # The index page lists the Windows package only if its paths are artifacts.
        self.assertIn('output/uploaded_s3_paths/', upload['artifacts']['paths'])

    def test_windows_msi_builds_and_tests_on_hosted_windows(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        msi, test = ci['windows_x64_msi'], ci['windows_x64_msi_test']
        for job in (msi, test):
            self.assertEqual(job['tags'], ['saas-windows-medium-amd64'])
            self.assertEqual(job['services'], [])
            self.assertTrue(job['allow_failure'])
        self.assertEqual(msi['needs'], [{'job': 'windows_x64_build', 'artifacts': True}])
        self.assertEqual(test['needs'], [
            {'job': 'windows_x64_msi', 'artifacts': True, 'optional': True},
            {'job': 'windows_x64_msi_signed', 'artifacts': True, 'optional': True},
        ])
        self.assertTrue(any('.ci/windows-msi.ps1' in line for line in msi['script']))
        self.assertTrue(any('.ci/windows-msi-test.ps1' in line for line in test['script']))
        self.assertTrue((ROOT / '.ci/windows-msi.ps1').is_file())
        self.assertTrue((ROOT / '.ci/windows-msi-test.ps1').is_file())
        self.assertEqual(msi['artifacts']['paths'], ['output/windows_x64_msi/'])
        # The WiX 7 EULA is accepted explicitly here, nowhere implicitly (FOUND-45).
        self.assertEqual(msi['variables']['WIX_OSMF_EULA'], 'wix7')
        # One version for the programs and the MSI: the build stamps it, the
        # MSI reads it back from kasmvncserver.exe.
        build_script = (ROOT / '.ci/windows-build.ps1').read_text()
        self.assertIn('-DKASMVNC_WIN_VERSION=$Version', build_script)
        self.assertIn("windows-version.ps1", build_script)
        self.assertIn("windows-version.ps1", (ROOT / '.ci/windows-msi.ps1').read_text())

    def test_windows_msi_is_signed_only_on_signing_refs(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        unsigned, signed = ci['windows_x64_msi'], ci['windows_x64_msi_signed']
        # The self-hosted signing runner, never a hosted VM.
        self.assertEqual(signed['tags'], ['kasm-windows2022'])
        self.assertEqual(signed['services'], [])
        self.assertEqual(signed['needs'], [{'job': 'windows_x64_build', 'artifacts': True}])
        self.assertTrue(any('.ci/windows-msi.ps1 -Sign' in line for line in signed['script']))
        self.assertFalse(any('-Sign' in line for line in unsigned['script']))
        # Same artifact path, so the jobs after it take whichever ran.
        self.assertEqual(signed['artifacts'], unsigned['artifacts'])
        self.assertEqual(signed['variables']['WIX_OSMF_EULA'], 'wix7')
        # Mutually exclusive: the signing condition runs one and skips the other.
        signing_if = signed['rules'][0]['if']
        self.assertEqual(signed['rules'], [{'if': signing_if}])
        self.assertEqual(unsigned['rules'][0], {'if': signing_if, 'when': 'never'})
        # The decoded client certificate is removed even if the job is killed.
        self.assertIn('kasmvnc-sign-$env:CI_JOB_ID', ' '.join(signed['after_script']))
        # No secret value in the pipeline file; the signing script reads them
        # from the environment and logs names only.
        sign_script = (ROOT / '.ci/windows-sign.ps1').read_text()
        for name in ('SM_HOST', 'SM_API_KEY', 'SM_CLIENT_CERT_FILE_B64', 'SM_CLIENT_CERT_PASSWORD',
                     'SM_CODE_SIGNING_HASH'):
            self.assertIn(name, sign_script)
        self.assertNotIn('Set-PSDebug', sign_script)
        self.assertIn('verify /pa', sign_script)
        self.assertIn('/tr $script:KasmTimestampUrl /td SHA256', sign_script)

    def test_windows_dependency_cache_survives_timeouts_and_is_pruned(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        build = ci['windows_x64_build']
        # The job cache is lost when a job times out; vcpkg uploads each port
        # to the package registry instead, so retries resume a cold cache.
        self.assertNotIn('cache', build)
        self.assertIn('stuck_or_timeout_failure', build['retry']['when'])
        self.assertEqual(build['retry']['max'], 2)
        script = (ROOT / '.ci/windows-build.ps1').read_text()
        self.assertIn('/projects/$env:CI_PROJECT_ID/packages/generic"', script)
        self.assertIn('$packages/vcpkg-bin-{name}/{sha}/{triplet}.zip', script)
        self.assertIn('JOB-TOKEN: $env:CI_JOB_TOKEN', script)
        self.assertIn("$Triplet = 'x64-windows-release'", script)
        triplet = (ROOT / 'win/triplets/x64-windows-release.cmake').read_text()
        self.assertIn('set(VCPKG_BUILD_TYPE release)', triplet)

        prune = ci['vcpkg_cache_prune']
        self.assertEqual(prune['tags'], ['oci-fixed-amd'])
        self.assertEqual(prune['needs'], [])
        self.assertTrue(prune['allow_failure'])
        self.assertEqual(prune['script'], ['python3 .ci/prune-vcpkg-cache.py'])
        # Uses CI_JOB_TOKEN (no stored secret); one pruner, on the default branch.
        self.assertEqual(prune['rules'], [{'if': '$CI_COMMIT_BRANCH == $CI_DEFAULT_BRANCH'}])
        self.assertIn("'JOB-TOKEN'", (ROOT / '.ci/prune-vcpkg-cache.py').read_text())

    def test_standard_requires_manual_action_and_is_nonblocking(self):
        ci = yaml.safe_load((ROOT / '.ci/build-pipeline.yml').read_text())
        self.assertEqual(ci['functional_test_standard']['rules'], [
            {'when': 'manual', 'allow_failure': True}])


if __name__ == '__main__':
    unittest.main()
