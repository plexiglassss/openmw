#!/usr/bin/env python3
"""End-to-end native usage, cache, grouping and trace regressions with binary TES3 fixtures."""
import argparse
import copy
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

import asset_usage as U
import asset_trace as T
import test_asset_audit as A


class LogicTests(unittest.TestCase):
    def test_stream_boundaries_unicode_and_malformed(self):
        class Tiny(io.StringIO):
            def read(self,n=-1): return super().read(min(7,n))
        value={'schema':'x','items':[{'s':'a\\"测试'*5},123,True,None], 'meta':{'a':3},'empty':[]}
        self.assertEqual(list(U.JsonStream(Tiny(json.dumps(value))).items()), [('schema','x')]+[('items',x) for x in value['items']]+[('meta',{'a':3})])
        with self.assertRaises(ValueError):list(U.JsonStream(io.StringIO('{"items":[1,2')).items())
        with self.assertRaises(ValueError):list(U.JsonStream(io.StringIO('{} trailing')).items())

    def test_shared_causes_do_not_group_unrelated_casts(self):
        issues=[{'asset':f'meshes/a{i}.nif','code':'native_loader_error','severity':'error',
            'detail':"Failed to open image: Resource 'textures/d:/original/art.dds' not found"} for i in range(26)]
        issues += [{'asset':'textures/d:/original/art.dds','code':'missing_asset','severity':'error','detail':'absent'}]
        groups=U.group_findings(issues)
        self.assertEqual(len(groups),1);self.assertEqual(groups[0]['raw_findings'],27)
        self.assertEqual(groups[0]['classification'],'Unresolved')
        more=[{'asset':f'meshes/b{i}.nif','code':'asset_load_failed','severity':'error','detail':'Bad NiProperty cast'} for i in range(2)]
        self.assertEqual(len(U.group_findings(more)),2)

    def test_cache_requires_every_binding(self):
        binding={'validator':{'engine':'123'},'vfs_index_sha256':'index','input_sha256':{'plugin':'x'},'asset_sha256':{'mesh':'sha','missing':None}}
        cache={'schema':'openmw-native-validation-cache-1','complete':True,'binding':binding}
        self.assertTrue(U.valid_cache(cache,binding))
        for k in binding:
            changed=copy.deepcopy(binding);changed[k]='other';self.assertFalse(U.valid_cache(cache,changed),k)
        cache['complete']=False;self.assertFalse(U.valid_cache(cache,binding))

    def test_historical_trace_retains_provenance(self):
        issue={'asset':'textures/old.dds','code':'missing_asset','severity':'error','detail':'absent'}
        trace={'event':'asset_load_failure','asset':'textures/old.dds','origin':'historical import','message':'old run failure','log_session':2}
        group=U.group_findings([issue],observations=[trace])[0]
        self.assertEqual(group['classification'],'Conditional')
        self.assertEqual(group['runtime_observations'],[trace])

    def test_trace_partial_repeat_rotation_and_origin(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);log=p/'openmw.log';out=p/'trace';out.mkdir()
            message=b"[12:00 E] Failed to open image: Resource 'textures/missing.dds' not found\n"
            log.write_bytes(message)
            c=T.Collector(out);tail=T.Tail(log,c)
            tail.poll();self.assertEqual(len(c.entries),0)
            with log.open('ab') as f:f.write(message[:25])
            tail.poll();self.assertEqual(len(c.entries),0)
            with log.open('ab') as f:f.write(message[25:]+message)
            tail.poll();self.assertEqual(next(iter(c.entries.values()))['count'],2)
            log.write_bytes(b'[new session]\n'+message*4)
            tail.poll();self.assertEqual(c.session,1)
            c.save();self.assertEqual(next(U.jsonl(out/'asset-failures.jsonl'))['origin'],'live')
            history=T.Collector(out);T.Tail(log,history,True).poll()
            self.assertEqual(next(iter(history.entries.values()))['origin'],'historical import')

    def test_trace_limit_and_unparsed(self):
        with tempfile.TemporaryDirectory() as tmp:
            c=T.Collector(tmp,max_unique=1)
            c.line('Failed to open image: opaque decoder error','live')
            c.line("Failed to load 'meshes/new.nif': bad cast",'live')
            self.assertEqual(c.dropped_unique,1);self.assertEqual(next(iter(c.entries.values()))['asset'],'')


def with_masters(records, masters):
    header=struct.pack('<fI',1.3,0)+b'Usage fixture'.ljust(32,b'\0')+b''.ljust(256,b'\0')+A.u32(len(records))
    fields=[('HEDR',header)]
    for name in masters:fields.extend([('MAST',name),('DATA',b'\0'*8)])
    return A.record('TES3',fields)+b''.join(records)


def cell(refs,name='',xy=(0,0),deleted=False):
    return A.record('CELL',[('NAME',name),('DATA',struct.pack('<3i',1 if name else 0,*xy))]+([('DELE',A.u32(0))] if deleted else [])+refs)


def ref(index,id,deleted=False):
    return [('FRMR',A.u32(index)),('NAME',id)]+([('DELE',b'\0')] if deleted else [('DATA',b'\0'*24)])


def integration(exe,base):
    base.mkdir(parents=True,exist_ok=False)
    engine=base/'engine';profile=base/'profile-è-测试';data=base/'data';resources=base/'resources/vfs'
    for p in (engine,profile,data,resources,engine/'resources/vfs'):p.mkdir(parents=True,exist_ok=True)
    # Use an isolated installed copy so this fixture cannot load the user's profile or alter package files.
    for p in exe.parent.iterdir():
        dest=engine/p.name
        if p.is_file():
            try:dest.hardlink_to(p)
            except OSError:shutil.copy2(p,dest)
        elif p.name.startswith('osgPlugins'):shutil.copytree(p,dest)
    exe=engine/exe.name
    (engine/'openmw.cfg').unlink(missing_ok=True)
    A.write(engine/'openmw.cfg','data="'+str(data)+'"\n')
    A.write(profile/'openmw.cfg','data="'+str(data)+'"\ncontent=base.esm\ncontent=patch.esp\ncontent=late.esp\ncontent=test.omwscripts\ngroundcover=ground.esp\n')
    records=[A.record('STAT',[('NAME',name),('MODL',name+'.nif')]) for name in ('placed','deleted','moved','wrong_after_move','cell_tombstone','old','new','unused','prisonmarker','ambiguous')]
    records += [A.record('STAT',[('NAME','grass_base'),('MODL','grass/base.nif')]),
        A.record('BODY',[('NAME','ambiguous'),('MODL','ambiguous-body.nif')]),
        A.record('MISC',[('NAME','loot'),('MODL','loot.nif')]),
        A.record('MISC',[('NAME','leveled'),('MODL','leveled.nif')]),
        A.record('LEVI',[('NAME','table'),('DATA',A.u32(0)),('NNAM',b'\0'),('INDX',A.u32(2)),('INAM','leveled'),('INTV',struct.pack('<h',1)),('INAM','table'),('INTV',struct.pack('<h',2))]),
        A.record('CONT',[('NAME','chest'),('MODL','chest.nif'),('NPCO',A.i32(1)+b'loot'.ljust(32,b'\0')),('NPCO',A.i32(1)+b'table'.ljust(32,b'\0'))]),
        A.record('LTEX',[('NAME','land_name'),('INTV',A.u32(0)),('DATA','land-old.tga')]),
        A.record('LAND',[('INTV',struct.pack('<2i',0,0)),('DATA',A.u32(4)),('VTEX',struct.pack('<256H',*([1]*256)))]),
        A.record('LUAL',[('LUAS','scripts/test/embedded.lua'),('LUAF',A.u32(4))]),
        cell(ref(1,'placed')+ref(2,'deleted')+ref(3,'moved')+ref(4,'chest')+ref(6,'prisonmarker')+ref(7,'ambiguous')),
        cell(ref(5,'cell_tombstone'),name='Tombstone test')]
    A.write(data/'base.esm',with_masters(records,[]))
    patch=[cell(ref(0x01000002,'deleted',True)+[('MVRF',A.u32(0x01000003)),('CNDT',struct.pack('<2i',2,3))]+ref(0x01000003,'moved')),
        A.record('LTEX',[('NAME','land_name'),('INTV',A.u32(8)),('DATA','land-new.tga')]),
        A.record('STAT',[('NAME','old'),('MODL','new.nif')])]
    A.write(data/'patch.esp',with_masters(patch,['base.esm']))
    late=[cell(ref(0x01000003,'wrong_after_move',True)),cell([],name='Tombstone test',deleted=True)]
    A.write(data/'late.esp',with_masters(late,['base.esm','patch.esp']))
    A.write(data/'ground.esp',with_masters([cell(ref(1,'grass_base')),cell(ref(2,'grass_base'),name='Ignored interior')],[]))
    A.write(data/'test.omwscripts','PLAYER: scripts/test/player.lua\n')
    A.write(data/'scripts/test/player.lua','local m=require("scripts.test.module")\nlocal x="unused" -- literal, conditional\n')
    A.write(data/'scripts/test/embedded.lua','return {image="textures/embedded-only.tga"}\n')
    A.write(data/'scripts/test/module.lua','return {image="textures/script-only.tga"}\n')
    # One actual NIF failure gives a reusable decoder result; healthy image and unselected MP3 prove bounded payload work.
    A.write(data/'meshes/placed.nif',A.nif('textures/shared-missing.dds'))
    A.write(data/'music/never-read.mp3',b'not scanned audio'*10000)
    A.write(data/'textures/healthy.tga',A.tga())
    selected={'meshes/placed.nif','textures/shared-missing.dds','textures/healthy.tga'}
    target=base/'targets.txt';target.write_text('\ufeff'+'\n'.join(sorted(selected)),encoding='utf-8')
    command=[str(exe),'--replace','config','--config',str(profile),'--resources',str(base/'resources'),
        '--output',str(base/'native'),'--targets',str(target),'--usage']
    completed=subprocess.run(command,cwd=engine,capture_output=True,text=True,encoding='utf-8',errors='replace',timeout=120)
    A.write(base/'native.log',completed.stdout+completed.stderr)
    assert completed.returncode in (1,2),(completed.returncode,completed.stdout,completed.stderr)
    report=U.read_report(base/'native/report.json');graph=U.UsageGraph(base/'native/usage.jsonl');graph.build(report)
    assert not graph.gaps,graph.gaps
    assert report['targeted'] and report['counts']['assets_finished']==2,report['counts']
    assert report['counts']['selected_missing_assets']==1
    assert {r['asset'] for r in U.jsonl(base/'native/assets.jsonl')}==selected-{'textures/shared-missing.dds'}
    assert graph.explain('meshes/placed.nif')['root']['cell']=='exterior:0,0'
    assert graph.explain('meshes/deleted.nif') is None
    assert graph.explain('meshes/moved.nif')['root']['cell']=='exterior:2,3'
    assert graph.explain('meshes/wrong_after_move.nif') is None
    assert graph.explain('meshes/cell_tombstone.nif') is not None
    assert graph.explain('meshes/ambiguous.nif')['conditional']
    assert graph.explain('meshes/prisonmarker.nif')['conditional']
    assert graph.explain('meshes/loot.nif')['conditional']
    assert graph.explain('meshes/leveled.nif')['conditional']
    assert graph.explain('textures/land-new.dds') is not None, [r for r in report['plugin_asset_requests'] if r['record_type']=='LTEX']
    assert graph.explain('textures/land-old.dds') is None
    assert graph.explain('meshes/grass/base.nif')['conditional']
    assert graph.explain('meshes/unused.nif')['conditional']
    assert graph.explain('textures/script-only.tga')['conditional']
    assert graph.explain('textures/embedded-only.tga')['conditional']
    provisional=U.UsageGraph(base/'native/usage.jsonl');provisional.build(dict(report,issues=[{'code':'missing_plugin'}]))
    assert not any(g['classification']=='Needs fixing' for g in U.group_findings(report['issues'],provisional))
    before=A.snapshot(data)
    blocked=subprocess.run([str(exe),'--replace','config','--config',str(profile),'--output',str(data/'should-not-exist'),'--check-output'],cwd=engine,capture_output=True)
    assert blocked.returncode==2 and not (data/'should-not-exist').exists()
    args=argparse.Namespace(previous=base/'native',profile=profile,executable=exe,output=base/'followup',cache=None,save=None,trace=None)
    U.run(args)
    first_review=json.loads((args.output/'usage-review.json').read_text())
    assert any(g['classification']=='Needs fixing' and g['cause']=='textures/shared-missing.dds' for g in first_review['groups'])
    assert not any(i['code'] in ('missing_data_directory','plugin_parse_failed') for g in first_review['groups'] for i in g['issues'])
    # Exact cache replay; changed dependency bytes and changed VFS/provider identities are tested separately below.
    args.cache=base/'followup/validation-cache.json';args.output=base/'cached';U.run(args)
    cached=json.loads((args.output/'usage-review.json').read_text())
    assert cached['cache_reused'],json.loads(args.cache.read_text())['complete']
    assert A.snapshot(data)==before,'Tool modified a mod input'
    # Read-only save supplementation binds the same save in both phases.
    save=base/'sample.omwsave';A.write(save,with_masters([A.record('CSTA',[('NAME','unused')])],[]))
    args.save=save;args.output=base/'with-save';args.cache=None;U.run(args)
    saved=json.loads((args.output/'usage-review.json').read_text())
    assert any(g['classification']=='Needs fixing' and g['cause']=='textures/shared-missing.dds' for g in saved['groups'])
    assert saved['inputs_stable'] and any('Save supplement' in g['reason'] for g in saved['usage_gaps'])
    args.save=None
    A.write(data/'textures/shared-missing.dds',A.dds())
    args.cache=base/'cached/validation-cache.json';args.output=base/'changed';U.run(args)
    changed=json.loads((args.output/'usage-review.json').read_text())
    assert not changed['cache_reused'],'New dependency did not invalidate negative cache'
    assert not any(i['code']=='native_loader_error' and i['asset']=='meshes/placed.nif' for g in changed['groups'] for i in g['issues'])
    A.write(data/'meshes/placed.nif',A.nif('textures/different-missing.dds'))
    args.cache=base/'changed/validation-cache.json';args.output=base/'changed-bytes';U.run(args)
    assert not json.loads((args.output/'usage-review.json').read_text())['cache_reused']
    receipt={'result':'PASS','native_command':command,'native_returncode':completed.returncode,'checks':[
        'BOM targets and selected payload only','native master remapping','reference deletion','MVRF lease survives plain FRMR tombstone',
        'CELL tombstone parity','inventory','leveled cycle termination','global LTEX NAME override','grass content fallback',
        'Lua require, embedded LUAL and conditional literals','save binding and partial coverage disclosure','pre-write output safety guard','exact cache reuse','new dependency invalidates cache','changed existing bytes invalidate cache','hidden engine marker stays conditional','BODY/object ID ambiguity stays conditional','structural gaps withhold direct certainty','input read-only snapshots']}
    U.atomic(base/'usage-regression-receipt.json',receipt)
    print(json.dumps(receipt,indent=2))


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--executable',type=Path);parser.add_argument('--output',type=Path)
    args=parser.parse_args()
    result=unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(LogicTests))
    if not result.wasSuccessful():return 1
    if args.executable:
        if args.output:integration(args.executable.resolve(),args.output.resolve())
        else:
            with tempfile.TemporaryDirectory() as tmp:integration(args.executable.resolve(),Path(tmp)/'fixture')
    return 0

if __name__=='__main__':raise SystemExit(main())
