#!/usr/bin/env python3
"""Deduplicate native failed-load messages from openmw.log without modifying the game."""
import argparse
from collections import OrderedDict
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import time

from asset_usage import atomic, failure_paths, norm

FAILURE = re.compile(r'Failed to open image:|Failed to load [\"\']|Error loading (?:meshes|textures|icons|bookart)[/\\]', re.I)
STAMP = re.compile(r'^\[([^\]]+)\]\s*')
CONTEXT = re.compile(r'\b(?:Changing to interior|Changing to exterior|Loading cell|Unloading cell)\b', re.I)


class Collector:
    def __init__(self, output, max_unique=10000):
        self.output = Path(output)
        self.max_unique = max_unique
        self.entries = OrderedDict()
        self.context = None
        self.dropped_unique = 0
        self.session = 0
        self.pending = b''
        self.lines = 0

    def feed(self, chunk, origin='live'):
        self.pending += chunk
        while b'\n' in self.pending:
            line, self.pending = self.pending.split(b'\n',1)
            self.line(line.decode('utf-8','replace').rstrip('\r'),origin)
        if len(self.pending) > 1024*1024:
            # Bound pathological log lines without discarding a partially buffered valid line as a failure.
            self.pending = b''
            self.dropped_unique += 1

    def line(self,line,origin):
        self.lines += 1
        stamp = STAMP.match(line)
        message = STAMP.sub('',line)
        if CONTEXT.search(message): self.context = message[:2000]
        if not FAILURE.search(message): return
        truncated = len(message) > 16384
        message = message[:16384]
        paths = failure_paths(message)
        # Preserve an unparsed loader error as evidence; never guess its asset from an earlier line.
        for asset in sorted(paths) or ['']:
            key = (asset,message)
            now = datetime.datetime.now(datetime.timezone.utc).isoformat()
            if key in self.entries:
                row = self.entries[key]
                row['count'] += 1;row['last_capture_utc']=now;row['last_log_stamp']=stamp[1] if stamp else None
            elif len(self.entries) < self.max_unique:
                self.entries[key]={'event':'asset_load_failure','asset':asset,'message':message,
                    'count':1,'origin':origin,'diagnostic_text_truncated':truncated,'first_capture_utc':now,'last_capture_utc':now,
                    'first_log_stamp':stamp[1] if stamp else None,'last_log_stamp':stamp[1] if stamp else None,
                    'log_session':self.session,'nearby_log_context':self.context,
                    'context_limit':'Nearby log context is not a proven requesting cell or object; asynchronous loads can target neighbours.'}
            else: self.dropped_unique += 1

    def rotate(self):
        self.session += 1
        self.context = None
        self.pending = b''

    def save(self):
        target = self.output/'asset-failures.jsonl'
        temp = target.with_suffix('.jsonl.tmp')
        with temp.open('w',encoding='utf-8') as f:
            for row in self.entries.values():f.write(json.dumps(row,ensure_ascii=False)+'\n')
        temp.replace(target)
        atomic(self.output/'trace-summary.json',{'schema':'openmw-asset-failed-load-trace-1',
            'unique_failures':len(self.entries),'occurrences':sum(r['count'] for r in self.entries.values()),
            'unattributed_failures':sum(not r['asset'] for r in self.entries.values()),
            'dropped_after_limit_or_oversize':self.dropped_unique,'log_sessions':self.session+1,
            'scope':'Native asset failure messages only. No logged error does not prove an asset is unused. Historical import is explicitly labelled.'})


class Tail:
    def __init__(self,path,collector,from_start=False):
        self.path,self.collector=Path(path),collector
        self.offset=0;self.identity=None;self.anchor=b'';self.from_start=from_start;self.first=True

    def poll(self):
        try:
            with self.path.open('rb') as f:
                stat=os.fstat(f.fileno());identity=(stat.st_dev,stat.st_ino)
                f.seek(0,2);size=f.tell()
                rotated=self.identity is not None and (identity!=self.identity or size<self.offset)
                # Detect truncate-and-regrow between polls, even if the file has reused its inode.
                if not rotated and self.anchor and self.offset>=len(self.anchor):
                    f.seek(self.offset-len(self.anchor));rotated=f.read(len(self.anchor))!=self.anchor
                if rotated:self.offset=0;self.collector.rotate()
                origin='historical import' if self.first and self.from_start else 'live'
                if self.first:
                    self.offset=0 if self.from_start else size
                    self.first=False
                self.identity=identity
                f.seek(self.offset)
                while True:
                    block=f.read(min(262144,max(0,size-self.offset)))
                    if not block:break
                    self.offset+=len(block)
                    self.collector.feed(block,origin)
                f.seek(max(0,self.offset-256));self.anchor=f.read(min(self.offset,256))
        except FileNotFoundError:
            return


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--log',type=Path,default=Path.home()/'Documents/My Games/OpenMW/openmw.log')
    p.add_argument('--output',type=Path,default=Path.home()/'Desktop'/('OpenMW-Asset-Trace-'+time.strftime('%Y%m%d-%H%M%S')))
    p.add_argument('--from-start',action='store_true',help='Import existing lines, explicitly marked historical')
    p.add_argument('--once',action='store_true',help='Read once; with --from-start imports an existing log')
    a=p.parse_args()
    a.output.mkdir(parents=True,exist_ok=False)
    collector=Collector(a.output);tail=Tail(a.log,collector,a.from_start)
    print('Watching:',a.log,'\nOutput:',a.output,'\nPress Ctrl+C to finish. No game files are changed.',flush=True)
    try:
        while True:
            tail.poll();collector.save()
            if a.once:break
            time.sleep(1)
    except KeyboardInterrupt:pass
    finally:collector.save()
    print('Saved',len(collector.entries),'deduplicated failed-load messages to',a.output)
    return 0

if __name__=='__main__':raise SystemExit(main())
