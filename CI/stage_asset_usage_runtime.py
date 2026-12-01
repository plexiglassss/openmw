#!/usr/bin/env python3
"""Stage the pinned official embeddable Python runtime; no user installation or pip."""
import argparse
import hashlib
import json
from pathlib import Path
import urllib.request
import zipfile

URL='https://www.python.org/ftp/python/3.14.10/python-3.14.10-embed-amd64.zip'
SHA256='90905e64a840557d8c1bc4f5b74db3d7ee85e3ffb217611cac1c7813acea4159'
SOURCE='https://www.python.org/downloads/release/python-31410/'


def main():
    p=argparse.ArgumentParser();p.add_argument('--install',required=True,type=Path);p.add_argument('--download',required=True,type=Path);a=p.parse_args()
    with urllib.request.urlopen(URL,timeout=90) as response:a.download.write_bytes(response.read())
    digest=hashlib.sha256(a.download.read_bytes()).hexdigest()
    if digest!=SHA256:raise RuntimeError('Official Python runtime SHA-256 mismatch')
    target=a.install/'python';target.mkdir(parents=True,exist_ok=False)
    with zipfile.ZipFile(a.download) as archive:
        for member in archive.infolist():
            if '/' in member.filename or '\\' in member.filename or member.filename in ('.','..'):raise RuntimeError('Unexpected runtime archive path')
        archive.extractall(target)
    # Isolated interpreter, no site-packages/PYTHONPATH. Parent contains only the shipped helper scripts.
    (target/'python314._pth').write_text('python314.zip\n.\n..\n',encoding='utf-8')
    (target/'runtime-source.json').write_text(json.dumps({'url':URL,'sha256':digest,'published_checksum_source':SOURCE,'python':'3.14.10','architecture':'amd64'},indent=2)+'\n')

if __name__=='__main__':main()
