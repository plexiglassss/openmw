#!/usr/bin/env python3
"""Small console entry point; paths are passed as arguments, never shell commands."""
from pathlib import Path
import sys
import asset_usage


def main():
    if len(sys.argv)>1:
        if sys.argv[1].startswith('--'):return asset_usage.main()
        previous=sys.argv[1]
    else:
        print('OpenMW asset usage follow-up\nSelect the previous asset-audit folder, report.json or complete .zip/.zip.001 archive.')
        previous=input('Paste or drag its path here, then press Enter: ').strip().strip('"')
    profile=Path.home()/'Documents/My Games/OpenMW'
    if len(sys.argv)>2:profile=Path(sys.argv[2])
    else:
        print('Profile:',profile)
        replacement=input('Press Enter to use this profile, or paste another folder containing openmw.cfg: ').strip().strip('"')
        if replacement:profile=Path(replacement)
    sys.argv=[sys.argv[0],'--previous',previous,'--profile',str(profile)]
    return asset_usage.main()

if __name__=='__main__':raise SystemExit(main())
