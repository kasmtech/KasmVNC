#!/usr/bin/env python3
"""Delete Windows vcpkg cache packages that nobody has used recently.

The windows_x64_build job caches vcpkg binaries and downloads as generic
packages in this project's package registry (see Set-VcpkgCaches in
.ci/windows-build.ps1):

    vcpkg-bin-<port>/<abi hash>   compiled port, keyed by its inputs
    vcpkg-assets/<baseline>       source/tool downloads for one vcpkg baseline

Keys are content hashes, so builds on every branch share them, and anything a
build still needs keeps being downloaded. A package is stale when neither its
creation nor its last download falls within --max-age-days; that covers
dependency sets from abandoned branches and from older compilers or vcpkg
baselines. GitLab has no production-ready age-based cleanup for these
packages, so the vcpkg_cache_prune CI job runs this on the default branch.

Environment: CI_API_V4_URL, CI_PROJECT_ID and CI_JOB_TOKEN. The job token can
use the Packages API with the role of the user who started the pipeline; if
that role may not delete packages, each delete fails (logged) and nothing
else is affected.

Exit codes: 0 done (individual delete failures are logged), 1 listing failed
or configuration missing, 2 usage error.
"""
import argparse
import datetime as dt
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request

BIN_PREFIX = 'vcpkg-bin-'
ASSETS_NAME = 'vcpkg-assets'


def log(level, message):
    stamp = dt.datetime.now(dt.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
    print(f'{stamp} prune-vcpkg-cache {level}: {message}', flush=True)


def parse_time(value):
    if not value:
        return None
    return dt.datetime.fromisoformat(value.replace('Z', '+00:00'))


def is_cache_package(package):
    name = package.get('name', '')
    return package.get('package_type') == 'generic' and (
        name.startswith(BIN_PREFIX) or name == ASSETS_NAME)


def last_used(package):
    """Latest of creation and last download (either may be missing)."""
    times = [parse_time(package.get(k)) for k in ('created_at', 'last_downloaded_at')]
    times = [t for t in times if t is not None]
    return max(times) if times else None


def is_stale(package, now, max_age):
    used = last_used(package)
    # Without any timestamp the age is unknown: keep it.
    return used is not None and now - used > max_age


class GitLab:
    def __init__(self, api_url, project_id, token):
        self.base = f"{api_url.rstrip('/')}/projects/{urllib.parse.quote(str(project_id), safe='')}"
        self.token = token

    def request(self, method, path, query=None):
        url = self.base + path
        if query:
            url += '?' + urllib.parse.urlencode(query)
        req = urllib.request.Request(url, method=method, headers={'JOB-TOKEN': self.token})
        with urllib.request.urlopen(req, timeout=60) as resp:
            body = resp.read()
            return (json.loads(body) if body else None), resp.headers

    def cache_packages(self):
        page = '1'
        while page:
            items, headers = self.request('GET', '/packages', {
                'package_type': 'generic', 'package_name': 'vcpkg-',
                'per_page': '100', 'page': page})
            for item in items:
                if is_cache_package(item):
                    yield item
            page = headers.get('X-Next-Page', '')

    def package(self, package_id):
        # last_downloaded_at is only returned for a single package.
        return self.request('GET', f'/packages/{package_id}')[0]

    def delete(self, package_id):
        self.request('DELETE', f'/packages/{package_id}')


def prune(client, now, max_age, dry_run):
    """Returns (kept, deleted, failed) counts."""
    kept = deleted = failed = 0
    for listed in list(client.cache_packages()):
        package = client.package(listed['id'])
        label = f"{package['name']}/{package['version']} (id {package['id']}, last used {last_used(package)})"
        if not is_stale(package, now, max_age):
            kept += 1
            continue
        if dry_run:
            log('info', f'would delete {label}')
            deleted += 1
            continue
        try:
            client.delete(package['id'])
            log('info', f'deleted {label}')
            deleted += 1
        except urllib.error.HTTPError as e:
            log('warning', f'could not delete {label}: HTTP {e.code}')
            failed += 1
    return kept, deleted, failed


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--max-age-days', type=int,
                        default=int(os.environ.get('VCPKG_CACHE_MAX_AGE_DAYS', '30')))
    parser.add_argument('--dry-run', action='store_true')
    args = parser.parse_args(argv)
    if args.max_age_days < 1:
        parser.error('--max-age-days must be at least 1')

    missing = [k for k in ('CI_API_V4_URL', 'CI_PROJECT_ID', 'CI_JOB_TOKEN') if not os.environ.get(k)]
    if missing:
        log('error', 'missing environment: ' + ', '.join(missing))
        return 1
    client = GitLab(os.environ['CI_API_V4_URL'], os.environ['CI_PROJECT_ID'],
                    os.environ['CI_JOB_TOKEN'])
    now = dt.datetime.now(dt.timezone.utc)
    try:
        kept, deleted, failed = prune(client, now, dt.timedelta(days=args.max_age_days), args.dry_run)
    except (urllib.error.URLError, ValueError) as e:
        log('error', f'listing cache packages failed: {e}')
        return 1
    verb = 'would delete' if args.dry_run else 'deleted'
    log('info', f'max age {args.max_age_days} days: kept {kept}, {verb} {deleted}, failed {failed}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
