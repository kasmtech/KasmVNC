import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class NextReleaseVersionTest(unittest.TestCase):
    """.ci/next_release_version names every Linux package and zip."""

    def version(self, branch, tags, base=None):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / '.ci').mkdir()
            shutil.copy(ROOT / '.ci/next_release_version', repo / '.ci/next_release_version')
            if base is not None:
                (repo / '.ci/base_version').write_text(base + '\n')
            git = ['git', '-C', str(repo), '-c', 'user.name=t', '-c', 'user.email=t@example.com',
                   '-c', 'commit.gpgsign=false', '-c', 'tag.gpgsign=false']
            subprocess.run(git + ['init', '-q'], check=True)
            subprocess.run(git + ['commit', '-q', '--allow-empty', '-m', 'x'], check=True)
            for tag in tags:
                subprocess.run(git + ['tag', tag], check=True)
            result = subprocess.run(['bash', '.ci/next_release_version', branch], cwd=repo,
                                    capture_output=True, text=True, check=True)
            return result.stdout.strip()

    def test_without_base_version_uses_next_patch_after_latest_tag(self):
        self.assertEqual(self.version('feature/x', ['v1.5.1', 'v1.5.2']), '1.5.3')

    def test_base_version_above_tags_wins(self):
        self.assertEqual(self.version('develop-2', ['v1.5.1', 'v1.5.2'], '2.0.0'), '2.0.0')

    def test_tag_above_base_version_wins(self):
        self.assertEqual(self.version('develop-2', ['v1.5.2', 'v2.0.4'], '2.0.0'), '2.0.5')

    def test_release_branch_ignores_base_version(self):
        self.assertEqual(self.version('release/1.6.0', ['v1.5.2'], '2.0.0'), '1.6.0')

    def test_repository_base_version_is_semantic(self):
        base = (ROOT / '.ci/base_version').read_text().strip()
        self.assertRegex(base, r'^\d+\.\d+\.\d+$')


if __name__ == '__main__':
    unittest.main()
