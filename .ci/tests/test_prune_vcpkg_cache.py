"""Prune stale Windows vcpkg cache packages through a fake GitLab packages API."""
import contextlib
import datetime as dt
import http.server
import importlib.util
import io
import json
import os
from pathlib import Path
import threading
import unittest
from unittest.mock import patch
import urllib.parse

spec = importlib.util.spec_from_file_location(
    'prune', Path(__file__).resolve().parents[1] / 'prune-vcpkg-cache.py')
prune = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prune)

NOW = dt.datetime.now(dt.timezone.utc)


def ago(days):
    return (NOW - dt.timedelta(days=days)).isoformat().replace('+00:00', 'Z')


class FakeGitLab(http.server.BaseHTTPRequestHandler):
    """Project 7's packages; listing is paged two per page."""
    packages = {}
    deleted = []
    forbidden = set()
    tokens = []

    def _send(self, code, body=None, headers=None):
        data = json.dumps(body).encode() if body is not None else b''
        self.send_response(code)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        FakeGitLab.tokens.append(self.headers.get('PRIVATE-TOKEN'))
        url = urllib.parse.urlsplit(self.path)
        q = dict(urllib.parse.parse_qsl(url.query))
        if url.path == '/api/v4/projects/7/packages':
            assert q['package_type'] == 'generic'
            # GitLab's package_name filter is fuzzy, so it also returns others.
            items = sorted((p for p in self.packages.values() if q['package_name'] in p['name']),
                           key=lambda p: p['id'])
            page = int(q.get('page', '1'))
            chunk = items[(page - 1) * 2:page * 2]
            listed = [{k: v for k, v in p.items() if k != 'last_downloaded_at'} for p in chunk]
            nxt = str(page + 1) if page * 2 < len(items) else ''
            return self._send(200, listed, {'X-Next-Page': nxt})
        pid = int(url.path.rsplit('/', 1)[1])
        return self._send(200, self.packages[pid])

    def do_DELETE(self):
        FakeGitLab.tokens.append(self.headers.get('PRIVATE-TOKEN'))
        pid = int(urllib.parse.urlsplit(self.path).path.rsplit('/', 1)[1])
        if pid in self.forbidden:
            return self._send(403, {'message': '403 Forbidden'})
        FakeGitLab.deleted.append(pid)
        return self._send(204)

    def log_message(self, *args):
        pass


def package(pid, name, created, downloaded=None, ptype='generic'):
    return {'id': pid, 'name': name, 'version': f'v{pid}', 'package_type': ptype,
            'created_at': ago(created), 'last_downloaded_at': ago(downloaded) if downloaded is not None else None}


class PruneTests(unittest.TestCase):
    def setUp(self):
        FakeGitLab.packages = {p['id']: p for p in [
            package(1, 'vcpkg-bin-zlib', created=90, downloaded=2),      # old but in use
            package(2, 'vcpkg-bin-ffmpeg', created=90, downloaded=45),   # stale
            package(3, 'vcpkg-bin-x264', created=60),                    # never downloaded, stale
            package(4, 'vcpkg-bin-x265', created=5),                     # new
            package(5, 'vcpkg-assets', created=200, downloaded=100),     # stale
            package(6, 'my-vcpkg-tool', created=400),                    # not ours
            package(7, 'vcpkg-bin-openssl', created=400, ptype='nuget'), # not generic
            package(8, 'vcpkg-bin-libpng', created=40),                  # stale, protected
        ]}
        FakeGitLab.deleted, FakeGitLab.tokens = [], []
        FakeGitLab.forbidden = {8}
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), FakeGitLab)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        self.env = {'CI_API_V4_URL': f'http://127.0.0.1:{server.server_port}/api/v4',
                    'CI_PROJECT_ID': '7', 'VCPKG_CACHE_PRUNE_TOKEN': 'prune-token'}

    def run_main(self, *argv, env=None):
        out = io.StringIO()
        with patch.dict(os.environ, env if env is not None else self.env, clear=True), \
                contextlib.redirect_stdout(out):
            code = prune.main(list(argv))
        return code, out.getvalue()

    def test_deletes_only_unused_cache_packages_across_pages(self):
        code, out = self.run_main()
        self.assertEqual(code, 0)
        self.assertEqual(sorted(FakeGitLab.deleted), [2, 3, 5])
        self.assertIn('could not delete vcpkg-bin-libpng/v8', out)
        self.assertIn('kept 2, deleted 3, failed 1', out)
        self.assertEqual(set(FakeGitLab.tokens), {'prune-token'})

    def test_dry_run_deletes_nothing(self):
        code, out = self.run_main('--dry-run')
        self.assertEqual(code, 0)
        self.assertEqual(FakeGitLab.deleted, [])
        self.assertIn('would delete vcpkg-bin-ffmpeg/v2', out)
        self.assertIn('would delete 4', out)

    def test_max_age_comes_from_environment(self):
        code, _ = self.run_main(env={**self.env, 'VCPKG_CACHE_MAX_AGE_DAYS': '50'})
        self.assertEqual(code, 0)
        self.assertEqual(sorted(FakeGitLab.deleted), [3, 5])

    def test_missing_token_fails_without_requests(self):
        env = {k: v for k, v in self.env.items() if k != 'VCPKG_CACHE_PRUNE_TOKEN'}
        code, out = self.run_main(env=env)
        self.assertEqual(code, 1)
        self.assertIn('missing environment: VCPKG_CACHE_PRUNE_TOKEN', out)
        self.assertEqual(FakeGitLab.tokens, [])

    def test_unreachable_api_fails(self):
        code, out = self.run_main(env={**self.env, 'CI_API_V4_URL': 'http://127.0.0.1:9/api/v4'})
        self.assertEqual(code, 1)
        self.assertIn('listing cache packages failed', out)

    def test_age_without_timestamps_is_unknown_and_kept(self):
        self.assertFalse(prune.is_stale({'created_at': None}, NOW, dt.timedelta(days=1)))
        self.assertTrue(prune.is_stale(package(9, 'vcpkg-assets', created=3), NOW, dt.timedelta(days=2)))
        self.assertFalse(prune.is_stale(package(9, 'vcpkg-assets', created=3, downloaded=1), NOW, dt.timedelta(days=2)))


if __name__ == '__main__':
    unittest.main()
