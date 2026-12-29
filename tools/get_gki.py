#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Download pinned official Android GKI artifacts from ci.android.com."""
import argparse
import concurrent.futures
import json
import pathlib
import re
import subprocess as sp
import sys


def download_one(build_id: str, out_dir: pathlib.Path, name: str) -> None:
    dst = out_dir / name
    if dst.exists() and dst.stat().st_size > 0:
        print(f'cached {name} ({dst.stat().st_size} bytes)', flush=True)
        return
    url = f'https://ci.android.com/builds/submitted/{build_id}/kernel_aarch64/latest/{name}'
    resp = sp.run(['curl', '-fsSL', '--retry', '3', '--retry-delay', '5', '-m', '90', url], capture_output=True)
    if resp.returncode != 0:
        raise RuntimeError(f'Failed to query artifact page for {name}: rc={resp.returncode}')
    match = re.search(rb'var JSVariables = (\{.*\});', resp.stdout)
    link = match and json.loads(match.group(1)).get('artifactUrl')
    if not link or not link.startswith('https://storage.googleapis.com/'):
        raise RuntimeError(f'Artifact URL not found for {name}')
    tmp = dst.with_suffix(dst.suffix + '.part')
    r = sp.run(['curl', '-fLsS', '--retry', '3', '--retry-delay', '5', '-m', '600', '-o', str(tmp), link], capture_output=True)
    if r.returncode != 0:
        raise RuntimeError(f'Download failed for {name}: rc={r.returncode} {r.stderr[:200]!r}')
    tmp.replace(dst)
    print(f'downloaded {name} ({dst.stat().st_size} bytes)', flush=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument('--build-id', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('artifacts', nargs='+')
    args = ap.parse_args()
    out_dir = pathlib.Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        futs = [pool.submit(download_one, args.build_id, out_dir, name) for name in args.artifacts]
        for fut in futs:
            fut.result()


if __name__ == '__main__':
    main()
