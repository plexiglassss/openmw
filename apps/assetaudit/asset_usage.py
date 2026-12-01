#!/usr/bin/env python3
"""Read-only usage follow-up for an existing OpenMW asset audit. Standard library only."""
import argparse
from collections import Counter, defaultdict, deque
import hashlib
import html
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import zipfile

SCHEMA = 'openmw-asset-usage-review-1'
ASSET = re.compile(r'^(?:meshes|textures|icons|sound|music|bookart|fonts|video|scripts)/', re.I)
EXT = r'(?:nif|kf|dds|tga|targa|png|jpg|jpeg|bmp|osgt|osg|osgb|dae|obj|bgsm|bgem|wav|mp3|ogg|lua)'
LITERAL_ASSET = re.compile(r'(?:meshes|textures|icons|sound|music|bookart|fonts|video|scripts)[/\\][^\r\n\"\'<>]*?\.' + EXT + r'\b', re.I)
LOAD_CODES = {'asset_load_failed', 'native_loader_error', 'native_loader_diagnostic', 'unsupported_native_loader', 'dependency_capture_incomplete'}
OBJECTS = {'ACTI','ALCH','APPA','ARMO','BOOK','CLOT','CONT','CREA','DOOR','INGR','LIGH','LOCK','MISC','NPC_','PROB','REPA','STAT','WEAP','LEVI','LEVC'}


def norm(s):
    return s.replace('\\', '/').lower()


def sha(path):
    with Path(path).open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def atomic(path, value):
    path = Path(path)
    temp = path.with_suffix(path.suffix + '.tmp')
    temp.write_text(json.dumps(value, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    temp.replace(path)


class JsonStream:
    """Incremental top-level object reader; never loads a whole audit array at once."""
    def __init__(self, f):
        self.f, self.buf, self.pos, self.eof = f, '', 0, False
        self.decoder = json.JSONDecoder()

    def more(self):
        self.buf = self.buf[self.pos:]
        self.pos = 0
        part = self.f.read(262144)
        self.eof = not part
        self.buf += part

    def char(self):
        while True:
            while self.pos < len(self.buf) and self.buf[self.pos].isspace(): self.pos += 1
            if self.pos < len(self.buf): return self.buf[self.pos]
            if self.eof: return ''
            self.more()

    def take(self, expected):
        if self.char() != expected: raise ValueError('Malformed report: expected ' + repr(expected))
        self.pos += 1

    def value(self):
        self.char()
        while True:
            try:
                value, end = self.decoder.raw_decode(self.buf, self.pos)
                if not self.eof and (end == len(self.buf) or (isinstance(value,(int,float)) and self.buf[end] not in ' \t\r\n,]}')):
                    self.more(); continue
                self.pos = end
                return value
            except json.JSONDecodeError:
                if self.eof: raise
                if len(self.buf) - self.pos > 64 * 1024 * 1024: raise ValueError('Report item exceeds 64 MiB')
                self.more()

    def items(self):
        self.take('{')
        if self.char() == '}':
            self.take('}')
            if self.char(): raise ValueError('Trailing content in report')
            return
        while True:
            key = self.value()
            if not isinstance(key, str): raise ValueError('Non-string report key')
            self.take(':')
            if self.char() == '[':
                self.take('[')
                if self.char() != ']':
                    while True:
                        yield key, self.value()
                        if self.char() != ',': break
                        self.take(',')
                self.take(']')
            else:
                yield key, self.value()
            if self.char() != ',': break
            self.take(',')
        self.take('}')
        if self.char(): raise ValueError('Trailing content in report')


def read_report(path):
    """Accept a folder, report.json, or original ZIP/.zip.001; no extraction required."""
    path = Path(path)
    if path.is_dir(): path = path / 'report.json'
    z = None
    if zipfile.is_zipfile(path):
        z = zipfile.ZipFile(path)
        names = [x for x in z.infolist() if x.filename.replace('\\','/').split('/')[-1] == 'report.json']
        if len(names) != 1: raise ValueError('Archive must contain exactly one report.json')
        if names[0].file_size > 2 * 1024**3: raise ValueError('Report exceeds 2 GiB')
        raw = z.open(names[0])
    else: raw = path.open('rb')
    result = {'issues': [], 'dependency_edges': [], 'plugin_asset_requests': []}
    try:
        with io.TextIOWrapper(raw, encoding='utf-8-sig') as f:
            for key, value in JsonStream(f).items():
                if key in result and isinstance(result[key], list): result[key].append(value)
                elif key not in ('sources_low_to_high', 'plugins', 'config_paths'): result[key] = value
                else: result.setdefault(key, []).append(value)
    finally:
        if z: z.close()
    if result.get('schema') != 'openmw-asset-audit-1': raise ValueError('Unsupported audit report schema')
    return result


def jsonl(path):
    with Path(path).open(encoding='utf-8-sig') as f:
        for line in f:
            if line.strip(): yield json.loads(line)


def failure_paths(detail):
    paths = set()
    for line in detail.splitlines():
        if not re.search(r'Failed to open image|Error loading|Resource .*not found|Failed to load', line, re.I): continue
        for path in LITERAL_ASSET.findall(line): paths.add(norm(path))
    return paths


def cause_key(issue):
    asset = norm(issue.get('asset', ''))
    if issue['code'] in ('native_loader_error', 'asset_load_failed'):
        deps = failure_paths(issue.get('detail', '')) - {asset}
        if len(deps) == 1: return next(iter(deps))
    return asset or ('diagnostic:' + issue['code'])


def rkey(row):
    typ = row.get('type', row.get('record_type', ''))
    ident = norm(row.get('id', row.get('record_id', '')))
    if typ == 'INFO': ident = norm(row.get('dialogue', '')) + ':' + ident
    return (row.get('space', 'content'), typ, ident)


class UsageGraph:
    def __init__(self, path):
        self.records, self.cells, self.refs, self.palettes = {}, {}, {}, {}
        self.lua, self.lua_roots, self.saved, self.gaps = {}, [], [], []
        self.moves, self.leases = {}, {}
        self.adj, self.roots, self.evidence = defaultdict(list), [], {}
        self.asset_requests = defaultdict(list)
        self.ended = False
        for row in jsonl(path):
            event = row['event']
            if event == 'record': self.records[rkey(row)] = row
            elif event == 'palette': self.palettes.setdefault((row['space'], norm(row['source'])+':'+str(row['index'])), norm(row['id']))
            elif event == 'cell': self.cells[(row['space'], row['cell'])] = row
            elif event == 'reference':
                ident = (row['space'],row['original_cell'],row['ref'])
                if row['moved'] and row['space'] == 'content' and row['original_cell'].startswith('exterior:'):
                    previous = self.moves.get(ident)
                    if previous and previous['cell'] != row['cell']:
                        self.leases.pop((row['space'],previous['cell'],row['ref']),None)
                    self.moves[ident] = row
                    self.leases[(row['space'],row['cell'],row['ref'])] = row
                elif not row['moved']: self.refs[ident] = row
            elif event == 'lua_source': self.lua[norm(row['path'])] = row
            elif event == 'lua_root': self.lua_roots.append(row)
            elif event == 'save_candidate': self.saved.append(row)
            elif event == 'gap': self.gaps.append(row)
            elif event == 'end': self.ended = True
        if not self.ended: self.gaps.append({'reason':'Usage export did not finish'})
        self.refs = {k:r for k,r in self.refs.items() if k not in self.moves}
        self.refs.update(self.leases)
        self.structural_incomplete = any((Path(g.get('source','')).suffix.lower() in ('.esm','.esp','.omwgame','.omwaddon') and not g.get('reason','').startswith('Script source unavailable')) or g.get('reason','').startswith('Unconsumed CELL') for g in self.gaps) or not self.ended
        self.byid = defaultdict(list)
        for key, row in self.records.items():
            if not row['deleted']: self.byid[(key[0], key[2])].append(key)

    def edge(self, a, b, via, conditional=False):
        self.adj[a].append((b, via, conditional))

    def targets(self, space, kind, ident):
        ident = norm(ident)
        if kind == 'object': return [k for k in self.byid.get((space, ident), ()) if k[1] in OBJECTS]
        if kind == 'palette':
            kind, ident = 'LTEX', self.palettes.get((space, ident), '')
        key = (space, kind, ident)
        return [key] if key in self.records and not self.records[key]['deleted'] else []

    def root(self, key, why, conditional=False):
        self.roots.append((key, why, conditional))

    def build(self, report, historical_edges=(), engine_rules=()):
        structural_codes = {'missing_plugin','plugin_parse_failed','unsupported_plugin','archive_load_failed','source_index_diagnostic','missing_data_directory','data_directory_scan_failed','configuration_read_failed','input_read_failed','audit_aborted'}
        self.structural_incomplete |= any(i['code'] in structural_codes for i in report.get('issues',[]))
        request_identity = {(k[0],r['source'],r['offset']):k for k,r in self.records.items()}
        grass = {}
        for space in ('content','groundcover'):
            for request in report['plugin_asset_requests']:
                if request['record_type'] != 'STAT' or request['field'] != 'MODL' or not norm(request['declared_path']).startswith('grass/'): continue
                key = request_identity.get((space,request['source'],request['record_offset']))
                if key and not self.records[key]['deleted']: grass[norm(request['record_id'])] = key
        for ref in self.refs.values():
            if ref['deleted']: continue
            if ref['space'] == 'groundcover' and (ref['cell'].startswith('interior:') or ref.get('moved')): continue
            # A moved reference may target a cell with no explicit CELL record.
            candidates = self.targets(ref['space'], 'object', ref['id']) if ref['space'] == 'content' else ([grass[norm(ref['id'])]] if norm(ref['id']) in grass else [])
            for key in candidates:
                self.root(key, {'kind':'placed reference','cell':ref['cell'],'reference':ref['ref'],
                    'source':ref['source'],'record':ref['id']}, ref['space'] == 'groundcover' or len([k for k in self.byid.get((key[0],norm(ref['id'])),()) if k[1] in OBJECTS | {'BODY'}]) > 1)
                for field, kind in (('key','object'),('trap','SPEL')):
                    for target in self.targets(ref['space'], kind, ref.get(field,'')):
                        self.edge(key, target, field + ' on placed reference', True)
        for key, row in self.records.items():
            if row['deleted']: continue
            for link in row['links']:
                if link['kind'] == 'race':
                    for race in self.targets(key[0], 'RACE', link['id']):
                        self.edge(race, key, 'race-selected body candidate', True)
                else:
                    for target in self.targets(key[0], link['kind'], link['id']):
                        self.edge(key, target, link['via'], 'conditional' in link['via'])
            if row['type'] in ('LAND','SSCR','INFO','RACE','BSGN','SKIL'):
                self.root(key, {'kind': {'LAND':'landscape','SSCR':'startup script','INFO':'dialogue conditions',
                    'RACE':'character creation/race selection','BSGN':'birthsign selection','SKIL':'engine UI'}[row['type']],
                    'record':row['id'],'source':row['source']}, True)
            if row['id'] == 'player' and row['type'] == 'NPC_':
                self.root(key, {'kind':'player definition','source':row['source']}, True)
        for request in report['plugin_asset_requests']:
            request = dict(request)
            # Determine the namespace by exact native source/offset identity.
            candidates = []
            for space in ('content', 'groundcover'):
                request['space'] = space
                key = rkey(request)
                match = request_identity.get((space,request['source'],request['record_offset']))
                if match: candidates.append(match)
            for key in candidates:
                winner = self.records[key]
                if winner['deleted'] or winner['source'] != request['source'] or winner['offset'] != request['record_offset']: continue
                asset = norm(request['resolved_path'])
                self.asset_requests[asset].append(request)
                self.edge(key, 'asset:' + asset, 'engine-hidden marker model (not drawn by ordinary placement)' if winner.get('hidden_marker') and request['field']=='MODL' else request['field'], request['field'] != 'MODL' or key[1] == 'BODY' or winner.get('hidden_marker',False))
        # Current dependency results take priority; old edges are evidence only for unchanged validated sources.
        for edge in historical_edges:
            self.edge('asset:' + norm(edge['requester']), 'asset:' + norm(edge['resolved_path']),
                edge['role'], 'native' not in edge['role'].lower())
        for edge in report['dependency_edges']:
            self.edge('asset:' + norm(edge['requester']), 'asset:' + norm(edge['resolved_path']),
                edge['role'], 'native' not in edge['role'].lower())
        for rule in engine_rules:
            self.root('asset:' + norm(rule['path']), {'kind':'engine resource candidate','source':rule['source']}, True)
        for saved in self.saved:
            for target in self.targets('content', 'object', saved['id']):
                self.root(target, {'kind':'save reference candidate','source':saved['source']}, True)
        for root in self.lua_roots:
            self.root('lua:' + norm(root['path']), {'kind':'configured Lua script','source':root['source'],
                'path':root['path']}, True)
        # Literal analysis deliberately over-approximates script conditions; it never proves unusedness.
        for path, row in self.lua.items(): self.script('lua:' + path, row['text'], lua=True)
        for key, row in self.records.items():
            if row['deleted'] or not row['text']: continue
            if row['type'] in ('SCPT','INFO'): self.script(key, row['text'])
            elif row['type'] == 'BOOK':
                for value in re.findall(r'<img\b[^>]*\bsrc\s*=\s*[\"\']([^\"\']+)', row['text'], re.I):
                    path = norm(value)
                    if not path.startswith('bookart/'): path = 'bookart/' + path
                    self.edge(key, 'asset:' + path, 'book image (conditional)', True)
        self.walk()

    def script(self, key, source, lua=False):
        # Strip comments outside quoted strings; do not execute or evaluate expressions.
        quoted = r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\''
        tokens = re.compile(quoted + (r'|--\[\[.*?\]\]|--[^\n]*' if lua else r'|;[^\n]*'), re.S)
        clean = tokens.sub(lambda m: m[0] if m[0][0] in '\"\'' else ' ', source)
        for match in LITERAL_ASSET.findall(clean): self.edge(key, 'asset:' + norm(match), 'script literal path (conditional)', True)
        values = set()
        for match in re.finditer(quoted, clean): values.add(norm(match[0][1:-1]))
        if not lua: values.update(norm(x) for x in re.findall(r'[A-Za-z_][A-Za-z_0-9]*', clean))
        for value in values:
            for space in ('content','groundcover'):
                for target in self.byid.get((space, value), ()):
                    self.edge(key, target, 'script literal record ID (conditional)', True)
        if lua:
            for module in re.findall(r'\brequire\s*\(?\s*[\"\']([^\"\']+)', clean):
                path = norm(module.replace('.', '/')) + '.lua'
                self.edge(key, 'lua:' + path, 'Lua require literal', True)
            # Unknown concatenation, runtime values, storage, events and API-created records remain uncovered.

    def walk(self):
        queue = deque()
        for key, why, conditional in self.roots:
            old = self.evidence.get(key)
            if old is None or (old['conditional'] and not conditional):
                self.evidence[key] = {'root':why,'conditional':conditional,'parent':None,'via':'root'}
                queue.append(key)
        while queue:
            parent = queue.popleft()
            for child, via, conditional in self.adj.get(parent, ()):
                conditional |= self.evidence[parent]['conditional']
                old = self.evidence.get(child)
                if old is not None and (not old['conditional'] or conditional): continue
                self.evidence[child] = {'root':self.evidence[parent]['root'], 'conditional':conditional, 'parent':parent,'via':via}
                queue.append(child)

    def explain(self, asset):
        key = 'asset:' + norm(asset)
        if key not in self.evidence: return None
        evidence = self.evidence[key]
        path, seen = [], set()
        while key is not None and key not in seen:
            seen.add(key)
            e = self.evidence[key]
            path.append({'node':list(key) if isinstance(key, tuple) else key, 'via':e['via']})
            key = e['parent']
        return {'root':evidence['root'],'conditional':evidence['conditional'],'chain':list(reversed(path))}


def group_findings(issues, graph=None, observations=()):
    groups = {}
    observed = defaultdict(list)
    for row in observations:
        if row.get('asset'): observed[norm(row['asset'])].append(row)
    for issue in issues:
        key = cause_key(issue)
        group = groups.setdefault(key, {'cause':key,'issues':[],'assets':set(),'mods':set(),'evidence':[],
            'runtime_observations':[], 'classification':'Unresolved','reason':'No complete usage proof; absence of a reference is not proof of safety.'})
        group['issues'].append(issue)
        group['assets'].add(issue.get('asset',''))
        if issue.get('asset_provider'): group['mods'].add('Asset provider: '+issue['asset_provider'])
        for request in issue.get('requesters',[]):
            if request.get('kind') == 'plugin': group['mods'].add(request.get('group',request.get('source','')))
        if graph:
            evidence = graph.explain(issue.get('asset','')) or graph.explain(key)
            if evidence and evidence not in group['evidence']: group['evidence'].append(evidence)
        for observation in observed.get(key,[]) + observed.get(norm(issue.get('asset','')),[]):
            if observation not in group['runtime_observations']: group['runtime_observations'].append(observation)
        if group['classification'] != 'Needs fixing' and group['evidence']:
            direct = any(not e['conditional'] for e in group['evidence'])
            if direct and not graph.structural_incomplete and issue['severity'] == 'error' and issue['code'] in ('asset_load_failed','native_loader_error','missing_asset'):
                group['classification'], group['reason'] = 'Needs fixing', 'Failed resource has a path from an active placed object or landscape; runtime visibility still depends on visiting/using that content.'
            else:
                group['classification'], group['reason'] = 'Conditional', ('Reference coverage is incomplete; this usage chain is provisional.' if graph.structural_incomplete else 'Usage depends on the listed inventory, equipment, script, dialogue, engine or other trigger.')
        if group['classification'] == 'Unresolved' and group['runtime_observations']:
            group['classification'], group['reason'] = 'Conditional', 'This path failed in a captured gameplay log. That observation is not bound to the current asset bytes/profile; check its timestamp and origin.'
        if 'mip levels' in issue.get('detail',''):
            group['classification'], group['reason'] = 'Unresolved', 'Image base level loaded; mip-chain rejection needs quality/format investigation, not a claim of a wholly missing texture.'
    result = []
    for group in groups.values():
        group['assets'], group['mods'] = sorted(group['assets']), sorted(group['mods'])
        group['raw_findings'] = len(group['issues'])
        result.append(group)
    order = {'Needs fixing':0,'Conditional':1,'Unresolved':2}
    return sorted(result, key=lambda g:(order[g['classification']], -g['raw_findings'],g['cause']))


def make_html(report, path):
    # Script data is inert text/json; escape '<' to prevent filenames or logs closing the script element.
    data = json.dumps(report, ensure_ascii=False).replace('<','\\u003c').replace('&','\\u0026')
    body = '''<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenMW asset usage review</title><style>body{font:16px system-ui;margin:24px auto;max-width:1200px;padding:0 16px;background:#111b24;color:#e7edf1}h1{font-size:28px}input,select,button{font:inherit;padding:9px;margin:4px;background:#233443;color:inherit;border:1px solid #587284;border-radius:6px}article{padding:18px;border:1px solid #3c5362;border-radius:9px;margin:14px 0}pre{white-space:pre-wrap;overflow-wrap:anywhere;font:13px ui-monospace}summary{cursor:pointer}small{color:#becbd5}.warning{padding:16px;background:#3f3320;border-radius:8px}strong{color:#9bd7ff}</style>
<h1>Which asset issues need attention?</h1><p id="summary"></p><p class="warning" id="scope"></p>
<input id="query" placeholder="Search mod, asset, cell or message" size="42"><select id="category"><option>All categories</option><option>Needs fixing</option><option>Conditional</option><option>Unresolved</option></select><select id="mod"><option>All mods</option></select>
<p id="counts"></p><details id="prior"><summary>Prior findings not reproduced in this pass</summary><pre></pre></details><details id="gaps"><summary>Coverage limits and input changes</summary><pre></pre></details><div id="rows"></div><button id="prev">Previous</button><span id="page"></span><button id="next">Next</button>
<script id="data" type="application/json">DATA</script><script>
const R=JSON.parse(document.getElementById('data').textContent),G=R.groups;let page=0;
const $=id=>document.getElementById(id);$('summary').textContent=R.summary;
$('scope').textContent=R.scope;
$('prior').querySelector('pre').textContent=JSON.stringify(R.prior_findings_not_reproduced||[],null,2);
$('gaps').querySelector('pre').textContent=JSON.stringify({inputs_stable:R.inputs_stable,gaps:R.usage_gaps,notes:R.coverage_notes},null,2);
for(const mod of [...new Set(G.flatMap(g=>g.mods))].sort()){const o=document.createElement('option');o.textContent=mod;$('mod').append(o)}
function text(tag,s){const e=document.createElement(tag);e.textContent=s;return e}
function draw(){const q=$('query').value.toLowerCase(),cat=$('category').value,mod=$('mod').value;
const filtered=G.filter(g=>(cat==='All categories'||g.classification===cat)&&(mod==='All mods'||g.mods.includes(mod))&&JSON.stringify(g).toLowerCase().includes(q));
const max=Math.max(0,Math.ceil(filtered.length/30)-1);page=Math.min(max,page);$('rows').replaceChildren();
$('counts').textContent=`${filtered.length} cause groups / ${filtered.reduce((s,g)=>s+g.raw_findings,0)} raw findings shown`;
for(const g of filtered.slice(page*30,(page+1)*30)){const a=document.createElement('article');a.append(text('strong',g.classification+' · '+g.raw_findings+' finding(s)'),text('h3',g.cause),text('p',g.reason),text('small',g.mods.join(' · ')||'No plugin attribution established'));
const d=document.createElement('details');d.append(text('summary','Usage chain, files and exact diagnostics'),text('pre',JSON.stringify({evidence:g.evidence,runtime_observations:g.runtime_observations,assets:g.assets,findings:g.issues},null,2)));a.append(d);$('rows').append(a)}
$('page').textContent=` Page ${page+1} of ${max+1} `;$('prev').disabled=page===0;$('next').disabled=page===max;}
for(const id of ['query','category','mod'])$(id).addEventListener('input',()=>{page=0;draw()});$('prev').onclick=()=>{page--;draw()};$('next').onclick=()=>{page++;draw()};draw();
</script>'''
    Path(path).write_text(body.replace('DATA</script>', data+'</script>'), encoding='utf-8')


def validator_identity(exe):
    # Decoder DLLs/plugins and the native executable are part of the result identity.
    root = exe.parent
    paths = [exe] + sorted(p for p in root.rglob('*') if p.is_file() and p.suffix.lower() in ('.dll','.so'))
    return {str(p.relative_to(root)):sha(p) for p in paths}


def dependency_closure(targets, edges):
    adj = defaultdict(set)
    for e in edges: adj[norm(e['requester'])].add(norm(e['resolved_path']))
    seen, queue = set(targets), deque(targets)
    while queue:
        for child in adj.get(queue.popleft(), ()):
            if child not in seen: seen.add(child); queue.append(child)
    return seen


def cache_binding(fingerprint, hashes, validator):
    return {'validator':validator,'vfs_index_sha256':fingerprint.get('vfs_index_sha256'),
        'input_sha256':fingerprint.get('input_sha256'), 'asset_sha256':hashes}


def valid_cache(cache, binding):
    return bool(cache and cache.get('schema') == 'openmw-native-validation-cache-1'
        and cache.get('binding') == binding and binding.get('vfs_index_sha256')
        and cache.get('complete') is True)


def run_native(exe, profile, output, targets, extra):
    target_file = output.parent / (output.name + '-targets.txt')
    target_file.write_text(''.join(x+'\n' for x in sorted(targets)), encoding='utf-8')
    command = [str(exe),'--replace','config','--config',str(profile),'--resources',str(exe.parent/'resources'),
        '--output',str(output),'--targets',str(target_file),*extra]
    log = output.parent / (output.name + '.log')
    print('Running', output.name, 'for',len(targets),'selected paths.',flush=True)
    with log.open('w',encoding='utf-8') as f:
        result = subprocess.run(command,cwd=exe.parent,stdout=f,stderr=subprocess.STDOUT)
    if result.returncode not in (0,1,2) or not (output/'report.json').is_file():
        raise RuntimeError('Native pass failed or was cancelled. See '+str(log))
    report = read_report(output/'report.json')
    if report.get('status') == 'cancelled' or report.get('counts',{}).get('assets_not_finished',0):
        raise RuntimeError('Native pass did not finish selected assets. See '+str(log))
    return report, {'command':command,'returncode':result.returncode,'log_sha256':sha(log)}


def run(args):
    old = read_report(args.previous)
    targets = {norm(i['asset']) for i in old['issues'] if ASSET.match(norm(i.get('asset','')))}
    previous_cache = None
    if args.cache:
        previous_cache = json.loads(args.cache.read_text(encoding='utf-8'))
    prior_edges = previous_cache.get('edges',[]) if previous_cache else old['dependency_edges']
    reverse_edges = [{'requester':e['resolved_path'],'resolved_path':e['requester']} for e in prior_edges]
    targets = dependency_closure(dependency_closure(targets,reverse_edges), prior_edges)
    if not (args.profile/'openmw.cfg').is_file(): raise ValueError('Profile does not contain openmw.cfg')
    guard = [str(args.executable),'--replace','config','--config',str(args.profile),'--resources',str(args.executable.parent/'resources'), '--output',str(args.output),'--check-output']
    checked = subprocess.run(guard,cwd=args.executable.parent,capture_output=True,text=True,encoding='utf-8',errors='replace')
    if checked.returncode: raise ValueError('Output location was rejected before writing: '+checked.stdout+checked.stderr)
    args.output.mkdir(parents=True, exist_ok=False)
    validator = validator_identity(args.executable)
    extra = ['--usage','--fingerprint-only']
    if args.save: extra += ['--save',str(args.save)]
    fingerprint, first = run_native(args.executable,args.profile,args.output/'usage-pass',targets,extra)
    rows = {r['asset']:r for r in jsonl(args.output/'usage-pass/assets.jsonl')}
    hashes = {path: rows.get(path,{}).get('sha256') for path in targets}
    binding = cache_binding(fingerprint, hashes, validator)
    cache_hit = valid_cache(previous_cache,binding)
    commands = [first]
    validation_hashes = hashes
    inputs_stable = True
    if cache_hit:
        validation = previous_cache['validation']
        print('Reused native results: validator, VFS resolution, plugins/config and all selected dependency bytes match.',flush=True)
    else:
        validation, second = run_native(args.executable,args.profile,args.output/'validation-pass',targets,['--save',str(args.save)] if args.save else [])
        commands.append(second)
        validated_rows = {r['asset']:r for r in jsonl(args.output/'validation-pass/assets.jsonl')}
        validation_hashes = {path:validated_rows.get(path,{}).get('sha256') for path in targets}
        inputs_stable = (validation_hashes == hashes and fingerprint.get('vfs_index_sha256') == validation.get('vfs_index_sha256')
            and fingerprint.get('input_sha256') == validation.get('input_sha256'))
    # A load can discover additional native dependencies. Bind them on the NEXT run; never reuse an incomplete key.
    needed = dependency_closure(targets, validation['dependency_edges'])
    complete_binding = inputs_stable and needed <= targets and all(rows.get(p,{}).get('result') == 'pass' for p in rows)
    # Resource extraction issues come from the fresh plugin pass. Native results come from freshly validated/cached inputs.
    issues = [i for i in fingerprint['issues'] if i['code'] not in LOAD_CODES]
    issues += [i for i in validation['issues'] if i['code'] in LOAD_CODES or
        (i['code'] == 'missing_asset' and not any(x['code']==i['code'] and x['asset']==i['asset'] for x in issues))]
    combined = dict(fingerprint)
    combined['issues'] = issues
    combined['dependency_edges'] = validation['dependency_edges']
    graph = UsageGraph(args.output/'usage-pass/usage.jsonl')
    rules_path = Path(__file__).with_name('engine-resource-rules.json')
    rules = json.loads(rules_path.read_text(encoding='utf-8')) if rules_path.exists() else []
    # Old edges outside the validated closure are not promoted to current usage evidence.
    for path in fingerprint.get('config_paths',[]):
        try:
            for line in Path(path).read_text(encoding='utf-8-sig').splitlines():
                if line.strip().startswith('fallback='):
                    for resource in LITERAL_ASSET.findall(line): rules.append({'path':norm(resource),'source':path+' (fallback configuration)'})
        except OSError as e: graph.gaps.append({'source':path,'reason':'Could not reread fallback resource candidates: '+str(e)})
    graph.build(combined, engine_rules=rules)
    observations = [r for r in jsonl(args.trace) if r.get('event') == 'asset_load_failure'] if args.trace else []
    groups = group_findings(issues,graph if inputs_stable else None,observations)
    if not inputs_stable: graph.gaps.append({'reason':'Inputs changed between passes; usage classifications withheld and cache disabled. Run again with the mod setup unchanged.'})
    counts = Counter(g['classification'] for g in groups)
    current_signatures = {(i['code'],norm(i.get('asset',''))) for i in issues}
    not_reproduced = []
    for issue in old['issues']:
        asset = norm(issue.get('asset',''))
        if (issue['code'],asset) in current_signatures: continue
        checked = rows.get(asset)
        status = 'Not reproduced in the current extraction; former usage may be superseded or still unresolved.'
        if checked and issue['code'] == 'missing_asset': status = 'The previously missing path now exists in the effective VFS.'
        elif checked and issue['code'] in LOAD_CODES and inputs_stable: status = 'The selected asset was checked again and this prior diagnostic was not reproduced.'
        not_reproduced.append({'previous_finding':issue,'assessment':status})
    report = {'schema':SCHEMA,'previous_raw_errors':sum(i['severity']=='error' for i in old['issues']),
        'summary':f'{len(issues):,} current findings grouped into {len(groups):,} causes. '+', '.join(f'{k}: {v:,}' for k,v in counts.items()),
        'scope':'Selected-issue follow-up, not a new whole-installation scan. Static usage is conservative. Dynamic Lua, engine resource selection and optional saved-game reconstruction are not complete; no asset is automatically declared unused. Needs fixing means a validated load failure with an active placed-object path, not proof it caused a particular stutter.',
        'counts':dict(counts),'groups':groups,'prior_findings_not_reproduced':not_reproduced,'usage_gaps':graph.gaps,'inputs_stable':inputs_stable,'cache_reused':cache_hit,'commands':commands,
        'input_sha256':fingerprint.get('input_sha256'),'coverage_notes':[
            'The usage pass attempts all active native CELL refs and definitions; any structural gaps withhold direct certainty. Inventory, equipment, body/race, leveled lists, spells and landscape links are followed where extracted.',
            'Lua require and asset/record literals are conditional evidence, not executed scripts. Script-generated strings and saved Lua data remain unresolved.',
            'Runtime log observations establish attempted loads, not the exact object that requested them. No observation cannot establish non-use.',
            'No game, configuration, save or mod file is modified.']}
    atomic(args.output/'usage-review.json',report)
    make_html(report,args.output/'usage-review.html')
    atomic(args.output/'validation-cache.json', {'schema':'openmw-native-validation-cache-1','binding':binding,
        'complete':complete_binding and not any(i['code'] == 'dependency_capture_incomplete' for i in validation['issues']), 'validation':{k:validation[k] for k in ('schema','issues','dependency_edges','status','scan_complete','counts')},
        'edges':validation['dependency_edges'], 'additional_fingerprint_targets':sorted(needed-targets)})
    print('Report:', args.output/'usage-review.html',flush=True)
    print('Package this report folder if you want the findings reviewed.',flush=True)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--previous',type=Path,required=True,help='Old report folder, report.json or complete ZIP/.zip.001')
    p.add_argument('--profile',type=Path,required=True,help='Folder with the active openmw.cfg')
    p.add_argument('--executable',type=Path,default=Path(__file__).with_name('openmw-asset-audit.exe'))
    p.add_argument('--output',type=Path,default=Path.home()/'Desktop'/('OpenMW-Asset-Usage-'+time.strftime('%Y%m%d-%H%M%S')))
    p.add_argument('--cache',type=Path,help='Previous usage-review validation-cache.json; strict bindings required')
    p.add_argument('--save',type=Path,help='Optional .omwsave; supplemental candidates only')
    p.add_argument('--trace',type=Path,help='Captured asset-failures.jsonl')
    a=p.parse_args()
    for name in ('profile','previous','executable','output','cache','save','trace'):
        value=getattr(a,name)
        if value is not None:setattr(a,name,value.expanduser().resolve())
    try: run(a)
    except (OSError,ValueError,RuntimeError,subprocess.SubprocessError,zipfile.BadZipFile) as e:
        print('Asset usage follow-up failed:',e,file=sys.stderr);return 2
    return 0

if __name__=='__main__': raise SystemExit(main())
