#!/usr/bin/env python3
"""Real native CLI regression: exact plugin/NIF/BSA/image bytes and output readback.

No installed Morrowind content is required. Invoke with --executable PATH.
The fixture contains a real TES3 BSA, TES3 records, 4.0.0.2 NIF and TGA images;
expected values are independently checked with Python's struct/hashlib/json.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time


RUNS = []

def u32(n): return struct.pack('<I', n)
def i32(n): return struct.pack('<i', n)
def string(s):
    b=s.encode('ascii');return u32(len(b))+b

def sub(name, data):
    if isinstance(data,str):data=data.encode('ascii')+b'\0'
    return name.encode('ascii')+u32(len(data))+data

def record(name, fields):
    payload=b''.join(sub(k,v) for k,v in fields)
    return name.encode('ascii')+u32(len(payload))+b'\0'*8+payload

def plugin(records):
    header=struct.pack('<fI',1.3,0)+b'Asset audit regression'.ljust(32,b'\0')+b''.ljust(256,b'\0')+u32(len(records))
    return record('TES3',[('HEDR',header)])+b''.join(records)

def nif(texture='textures\\missing-leaves.tga'):
    # Actual 4.0.0.2 records: NiNode -> NiTexturingProperty -> NiSourceTexture.
    net=string('root')+i32(-1)+i32(-1)
    transform=struct.pack('<3f9ff3f',0,0,0,1,0,0,0,1,0,0,0,1,1,0,0,0)
    root=net+struct.pack('<H',0)+transform+u32(1)+i32(1)+u32(0)+u32(0)+u32(0)
    prop=string('')+i32(-1)+i32(-1)+struct.pack('<HII',0,2,1)
    prop+=u32(1)+i32(2)+u32(3)+u32(1)+u32(0)+b'\0'*6
    tex=string('leaf map')+i32(-1)+i32(-1)+b'\1'+string(texture)+struct.pack('<IIIb',5,2,3,1)
    return b'NetImmerse File Format, Version 4.0.0.2\n'+u32(0x04000002)+u32(3)+string('NiNode')+root+string('NiTexturingProperty')+prop+string('NiSourceTexture')+tex+u32(1)+i32(0)

def tga(rgb=(10,90,20)):
    return struct.pack('<BBBHHBHHHHBB',0,0,2,0,0,0,0,0,2,2,24,0)+bytes((rgb[2],rgb[1],rgb[0]))*4

def particle_nif(hidden=True, connected=True):
    # Self-authored 4.0.0.2 scene; no mod or game assets. Record1 is an emitter
    # with a visibility controller. Detaching it leaves a valid record pointer
    # but no scene node, which must still produce the lost-emitter diagnostic.
    def av(name, flags=0, controller=-1):
        transform=struct.pack('<3f9ff3f',0,0,0,1,0,0,0,1,0,0,0,1,1,0,0,0)
        return string(name)+i32(-1)+i32(controller)+struct.pack('<H',flags)+transform+u32(0)+u32(0)
    def node(name, children, flags=0, controller=-1):
        return av(name,flags,controller)+u32(len(children))+b''.join(i32(c) for c in children)+u32(0)
    def controller(target):
        return i32(-1)+struct.pack('<H4fi',8,1,0,0,2,target)
    # Empty initial particle state; emission is configured by the controller.
    data=struct.pack('<HII4fIHIHfHII',0,0,0,0,0,0,1,0,0,0,0,1,0,0,0)
    particles=controller(2)+struct.pack('<6f3f4f3f',1,0,0,0,0,0,0,0,1,1,1,1,1,1,0,2)
    particles+=struct.pack('<B3fH3fiHfH2fHHiiiB',0,1,1,0,1,0,0,0,1,0,0,0,0,0,0,0,-1,-1,-1,0)
    blocks=[('NiNode',node('root',[1,2] if connected else [2])),
            ('NiNode',node('animated emitter',[],int(hidden),5)),
            ('NiRotatingParticles',av('particles',controller=4)+i32(3)+i32(-1)),
            ('NiRotatingParticlesData',data),
            ('NiParticleSystemController',particles),
            ('NiVisController',controller(1)+i32(6)),
            ('NiVisData',u32(2)+struct.pack('<fBfB',0,0,1,1))]
    return (b'NetImmerse File Format, Version 4.0.0.2\n'+u32(0x04000002)+u32(len(blocks))
            +b''.join(string(kind)+payload for kind,payload in blocks)+u32(1)+i32(0))

def dds(mip_levels=1):
    # DDS_HEADER + DXT1 blocks: independent binary fixture, no image-library writer.
    flags=0x81007 | (0x20000 if mip_levels>1 else 0)
    header=struct.pack('<7I',124,flags,4,4,8,0,mip_levels)+b'\0'*44
    header+=struct.pack('<II4s5I',32,4,b'DXT1',0,0,0,0,0)
    header+=struct.pack('<5I',0x401008 if mip_levels>1 else 0x1000,0,0,0,0)
    return b'DDS '+header+(b'\xff\xff\x00\x00\x00\x00\x00\x00'*mip_levels)

def bgem(texture):
    base=b'BGEM'+struct.pack('<II5fBII',2,3,0,0,1,1,1,0,1,0)
    base+=b'\0'*12+struct.pack('<fBfB',0,0,1,0)
    base+=string(texture)+u32(0)*4
    return base+b'\0'*6+struct.pack('<3ff4ffBf',1,1,1,1,0,1,0,1,1,0,0)

def bsa(files):
    names=b'';entries=[];name_offsets=[];data=b''
    for name,value in files:
        name_offsets.append(len(names));names+=name.encode('ascii')+b'\0'
        entries.append(struct.pack('<II',len(value),len(data)));data+=value
    count=len(files);directory=b''.join(entries)+b''.join(u32(x) for x in name_offsets)+names
    return struct.pack('<III',0x100,len(directory),count)+directory+b'\0'*(8*count)+data

def write(p,data):
    p.parent.mkdir(parents=True,exist_ok=True)
    if isinstance(data,str):p.write_text(data,encoding='utf-8')
    else:p.write_bytes(data)

def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()
def snapshot(root):
    return {str(p.relative_to(root)):sha(p) if p.is_file() else '<directory>' for p in root.rglob('*')}

def run(exe, base, output, extra=(), expected=1, profile=None):
    command=[str(exe),'--replace','config','--config',str(profile or base/'profile-è-测试'),'--resources',str(base/'resources'),
             '--output',str(output),*extra]
    result=subprocess.run(command,cwd=base/'engine',text=True,encoding='utf-8',errors='replace',stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=120)
    process_log=output.parent/(output.name+'-process.txt')
    write(process_log,result.stdout)
    RUNS.append({'command':command,'returncode':result.returncode,'expected_returncode':expected,
                 'log':str(process_log),'log_sha256':sha(process_log)})
    if result.returncode!=expected:
        raise AssertionError(f'{command}: exit {result.returncode}, expected {expected}\n{result.stdout}')
    return json.loads((output/'report.json').read_text(encoding='utf-8'))

def main():
    if sys.flags.optimize:raise SystemExit('Refusing optimized Python: regression assertions must remain enabled')
    parser=argparse.ArgumentParser();parser.add_argument('--executable',type=Path,required=True)
    parser.add_argument('--output',type=Path);args=parser.parse_args();exe=args.executable.resolve()
    temp=tempfile.TemporaryDirectory(prefix='openmw-asset-audit-fixture-') if not args.output else None
    base=(args.output or Path(temp.name)).resolve();base.mkdir(parents=True,exist_ok=True)
    engine=base/'engine';profile=base/'profile-è-测试';low=base/'data-low';high=base/'data-high';archive_data=base/'archive-source'
    for d in (engine,profile,low,high,archive_data,base/'resources/vfs'):d.mkdir(parents=True,exist_ok=True)
    # Native FixedPath resolves beside the executable, not merely the working directory.
    original_exe=exe
    isolated_exe=engine/exe.name
    if not isolated_exe.exists():
        try:os.link(exe,isolated_exe)
        except OSError:shutil.copy2(exe,isolated_exe)
    exe=isolated_exe
    os.environ['PATH']=str(original_exe.parent)+os.pathsep+os.environ.get('PATH','')
    plugin_paths=[str(p) for p in original_exe.parent.glob('osgPlugins-*') if p.is_dir()]
    if plugin_paths:os.environ['OSG_LIBRARY_PATH']=os.pathsep.join(plugin_paths+[os.environ.get('OSG_LIBRARY_PATH','')])
    write(engine/'openmw.cfg','# isolated audit fixture\n')
    write(profile/'openmw.cfg',f'data="{archive_data}"\ndata="{low}"\ndata="{high}"\nfallback-archive=fixture.bsa\ncontent=one.esp\ncontent=two.esp\nuser-data="{profile / "must-not-be-created"}"\n')
    write(low/'meshes/shared.nif',nif())
    write(low/'meshes/broken.nif',b'not a nif\n')
    write(low/'meshes/detached-emitter.nif',particle_nif(connected=False))
    write(low/'meshes/non-nif.osgt','#Ascii Scene\n#Version 161\n#Generator OpenSceneGraph 3.6.5\nosg::Group {\n  UniqueID 1\n  StateSet TRUE {\n    osg::StateSet {\n      UniqueID 2\n      TextureAttributeList 1 {\n        Data 1 {\n          osg::Texture2D {\n            UniqueID 3\n            Image TRUE {\n              ClassName osg::Image\n              UniqueID 4\n              FileName "textures/non-nif-missing.tga"\n              WriteHint 1 2\n              DataVariance STATIC\n            }\n          }\n          Value OFF\n        }\n      }\n    }\n  }\n}\n')
    write(low/'textures/bad.tga',b'not an image')
    write(low/'textures/valid-dxt1.dds',dds())
    write(low/'textures/valid-mips.dds',dds(3))
    write(low/'textures/truncated-dxt1.dds',dds()[:-1])
    write(low/'textures/truncated-mips.dds',dds(3)[:-1])
    write(low/'materials/test.bgem',bgem('textures/material-absent.tga'))
    write(low/'materials/broken.bgsm',b'not a material')
    write(low/'textures/precedence.tga',b'wrong old loose provider')
    write(high/'Textures/Precedence.TGA',tga((30,120,60)))
    write(archive_data/'fixture.bsa',bsa([('textures\\precedence.tga',b'wrong archive provider'),
                                       ('textures\\archive-only.tga',tga()),('meshes\\fromarchive.nif',nif('textures\\archive-only.tga'))]))
    write(low/'one.esp',plugin([
        record('STAT',[('NAME','shared_one'),('MODL','shared.nif')]),
        record('STAT',[('NAME','absent'),('MODL','absent.nif')]),
        record('STAT',[('NAME','later_replaced'),('MODL','old-absent.nif')]),
        record('STAT',[('NAME','fromarchive'),('MODL','fromarchive.nif')]),
        record('BSGN',[('NAME','bad_sign'),('TNAM','textures\\birth-sign.tga')]),
        record('MGEF',[('INDX',u32(7)),('ITEX','old-effect.tga'),('PTEX','old-particle.tga')]),
        record('LTEX',[('NAME','first_palette_name'),('INTV',u32(0)),('DATA','textures\\palette-first.tga')]),
        record('LTEX',[('NAME','replacement_palette_name'),('INTV',u32(0)),('DATA','textures\\palette-replacement.tga')]),
        record('SOUN',[('NAME','missing_sound'),('FNAM','absent.wav')]),
        record('DIAL',[('NAME','Test topic'),('DATA',b'\0')]),
        record('INFO',[('INAM','info-one'),('SNAM','voice\\absent.wav')]),
    ]))
    write(high/'two.esp',plugin([
        record('STAT',[('NAME','shared_two'),('MODL','SHARED.NIF')]),
        record('STAT',[('NAME','later_replaced'),('MODL','shared.nif')]),
        record('STAT',[('NAME','broken_mesh'),('MODL','broken.nif')]),
        record('STAT',[('NAME','non_nif_image_request'),('MODL','non-nif.osgt')]),
        record('MGEF',[('INDX',u32(7)),('ITEX','new-effect.tga'),('PTEX','new-particle.tga')]),
        record('LTEX',[('NAME','same_local_zero_other_plugin'),('INTV',u32(0)),('DATA','textures\\palette-other-plugin.tga')]),
    ]))
    # Independent SHA-256 vectors include padding and block-boundary lengths.
    for n in (0,3,55,56,63,64,65,1000,65536,65537):write(high/f'hash-vectors/{n}.bin',bytes(i%251 for i in range(n)))
    before={str(d):snapshot(d) for d in (engine,profile,low,high,archive_data,base/'resources')}
    report=run(exe,base,base/'report-full')
    assert report['status']=='complete' and report['scan_complete']
    assert not (profile/'must-not-be-created').exists(), 'read-only config created profile directories'
    for d in (engine,profile,low,high,archive_data,base/'resources'):assert before[str(d)]==snapshot(d),f'Input changed: {d}'
    issues=report['issues']
    def find(asset,code='missing_asset'):
        found=[x for x in issues if x['asset']==asset and x['code']==code]
        assert len(found)==1,(asset,code,found);return found[0]
    shared=find('textures/missing-leaves.dds')
    assert {'one.esp','two.esp'} <= {r['group'] for r in shared['requesters']}
    assert any(r['kind']=='asset provider' and r['source']==str(low) and r['record_id']=='meshes/shared.nif' for r in shared['requesters'])
    assert shared['asset_provider'] is None and shared['asset_sha256'] is None
    assert any(r['declared_path']=='textures\\missing-leaves.tga' for r in shared['requesters'])
    assert any(r['record_id']=='shared_two' and r['chain'][1]=='meshes/shared.nif' for r in shared['requesters'])
    assert all(r['source_sha256']==sha(Path(r['source'])) for r in shared['requesters'] if r['kind']=='plugin')
    assert any(c['sha256']==sha(low/'meshes/shared.nif') for r in shared['requesters'] for c in r['chain_asset_sources'])
    assert any(r['status']=='overridden declaration' for r in find('meshes/old-absent.nif')['requesters'])
    assert any(r['status']=='overridden declaration' for r in find('icons/old-effect.dds')['requesters'])
    assert any(r['status']=='winning explicit declaration' for r in find('icons/new-effect.dds')['requesters'])
    assert any(r['status']=='overridden declaration' for r in find('textures/palette-first.dds')['requesters'])
    assert any(r['status']=='winning explicit declaration' for r in find('textures/palette-other-plugin.dds')['requesters'])
    find('textures/birth-sign.dds');find('textures/new-particle.dds');find('sound/absent.mp3');find('sound/voice/absent.mp3')
    find('meshes/broken.nif','asset_load_failed');find('textures/bad.tga','asset_load_failed')
    detached=find('meshes/detached-emitter.nif','native_loader_diagnostic')
    assert detached['severity']=='warning',detached
    assert 'Failed to find particle emitter emitter node (node record index 1)' in detached['detail'],detached
    find('textures/truncated-dxt1.dds','asset_load_failed');find('textures/truncated-mips.dds','asset_load_failed')
    material_missing=find('textures/material-absent.dds')
    assert any(r['record_id']=='materials/test.bgem' and r['source']==str(low) for r in material_missing['requesters'])
    find('materials/broken.bgsm','asset_load_failed')
    non_nif=find('meshes/non-nif.osgt','native_loader_error')
    assert 'non-nif-missing.tga' in non_nif['detail'],non_nif
    assert any(r['group']=='two.esp' and r['record_id']=='non_nif_image_request' for r in non_nif['requesters'])
    inventory=[json.loads(x) for x in (base/'report-full/assets.jsonl').read_text(encoding='utf-8').splitlines()]
    assert len(inventory)==report['winning_assets']==report['counts']['assets_finished']
    inv={x['asset']:x for x in inventory}
    expected_providers=[str(archive_data/'fixture.bsa'),str(low),str(high)]
    assert [x['path'] for x in inv['textures/precedence.tga']['providers_low_to_high']]==expected_providers
    assert inv['textures/precedence.tga']['provider']==str(high) and inv['textures/precedence.tga']['result']=='pass'
    assert inv['textures/precedence.tga']['sha256']==sha(high/'Textures/Precedence.TGA')
    assert inv['meshes/fromarchive.nif']['result']=='pass',inv['meshes/fromarchive.nif']
    assert inv['textures/archive-only.tga']['result']=='pass'
    assert inv['materials/test.bgem']['result']=='pass',inv['materials/test.bgem']
    for name,levels in [('valid-dxt1',1),('valid-mips',3)]:
        image=inv[f'textures/{name}.dds']
        assert image['result']=='pass',image
        assert image['image']['compressed_storage'] and image['image']['mip_levels']==levels,image
        assert not image['image']['gpu_validated'] and not image['image']['compressed_texels_decompressed']
    for p in (high/'hash-vectors').iterdir():assert inv['hash-vectors/'+p.name]['sha256']==sha(p)
    clean_profile=base/'clean-profile';clean_data=base/'clean-data'
    write(clean_profile/'openmw.cfg',f'data="{clean_data}"\ncontent=clean.esp\nuser-data="{clean_profile / "unused-user-data"}"\n')
    write(clean_data/'meshes/clean.nif',nif('textures/clean.tga'))
    write(clean_data/'meshes/hidden-emitter.nif',particle_nif())
    write(clean_data/'meshes/visible-emitter.nif',particle_nif(hidden=False))
    write(clean_data/'textures/clean.tga',tga())
    write(clean_data/'clean.esp',plugin([record('STAT',[('NAME','clean'),('MODL','clean.nif')])]))
    clean_before={str(d):snapshot(d) for d in (clean_profile,clean_data)}
    clean_report=run(exe,base,base/'report-clean',expected=0,profile=clean_profile)
    assert clean_report['scan_complete'] and not clean_report['issues']
    clean_assets={x['asset']:x for x in map(json.loads,(base/'report-clean/assets.jsonl').read_text(encoding='utf-8').splitlines())}
    for name in ('hidden-emitter','visible-emitter'):
        assert clean_assets[f'meshes/{name}.nif']['result']=='pass',clean_assets[f'meshes/{name}.nif']
        assert clean_assets[f'meshes/{name}.nif']['check']=='native_nif_parse_and_scene',clean_assets[f'meshes/{name}.nif']
        assert clean_assets[f'meshes/{name}.nif']['sha256']==sha(clean_data/f'meshes/{name}.nif')
    for d in (clean_profile,clean_data):assert clean_before[str(d)]==snapshot(d)
    partial=run(exe,base,base/'report-limited',('--max-assets','1'),expected=2)
    assert partial['status']=='incomplete' and not partial['scan_complete'] and partial['counts']['assets_finished']==1
    # Unknown native plugin formats cannot silently pass dependency coverage.
    write(high/'later.esm',b'TES4'+b'\0'*40)
    with (profile/'openmw.cfg').open('a') as f:f.write('content=later.esm\n')
    unsupported=run(exe,base,base/'report-unsupported',expected=2)
    assert any(x['code']=='unsupported_plugin' for x in unsupported['issues'])
    # Output cannot corrupt source trees or the input profile.
    for d in (low,profile):
        out=d/'should-not-exist';command=[str(exe),'--replace','config','--config',str(profile),'--output',str(out)]
        r=subprocess.run(command,cwd=engine,text=True,encoding='utf-8',errors='replace',stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)
        assert r.returncode==2 and not out.exists(),r.stdout
    if os.name=='nt':
        # Windows filesystem casing must not bypass the read-only output boundary.
        out=Path(str(low).swapcase())/'should-not-exist-casefold'
        r=subprocess.run([str(exe),'--replace','config','--config',str(profile),'--output',str(out)],
                         cwd=engine,text=True,encoding='utf-8',errors='replace',stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)
        assert r.returncode==2 and not out.exists(),r.stdout
    # Ctrl+C is a real signal delivered after the tool has opened its report.
    if os.name!='nt':
        huge=high/'z-cancel.bin'
        with huge.open('wb') as f:f.truncate(256*1024*1024)
        out=base/'report-cancelled';log=(base/'cancelled-process.txt').open('w')
        process=subprocess.Popen([str(exe),'--replace','config','--config',str(profile),'--output',str(out)],cwd=engine,stdout=log,stderr=subprocess.STDOUT)
        deadline=time.monotonic()+30
        reading_large_asset=False
        while process.poll() is None and time.monotonic()<deadline:
            try:reading_large_asset=json.loads((out/'current-asset.json').read_text(encoding='utf-8'))['asset']=='z-cancel.bin'
            except (FileNotFoundError,json.JSONDecodeError):pass
            if reading_large_asset:break
            time.sleep(.02)
        assert process.poll() is None and reading_large_asset,'Cancellation did not reach a partial asset read'
        process.send_signal(signal.SIGINT);assert process.wait(timeout=30)==3
        log.close();cancelled_report=json.loads((out/'report.json').read_text(encoding='utf-8'))
        assert cancelled_report['status']=='cancelled' and not cancelled_report['scan_complete']
        assert cancelled_report['counts']['assets_not_finished']==1
        assert cancelled_report['counts']['assets_cancelled']==1
        assert cancelled_report['counts']['assets_finished']<cancelled_report['winning_assets']
        rows=[json.loads(x) for x in (out/'assets.jsonl').read_text(encoding='utf-8').splitlines()]
        partial_asset=next(x for x in rows if x['asset']=='z-cancel.bin')
        assert partial_asset['result']=='cancelled' and partial_asset['sha256'] is None
        assert partial_asset['bytes_read']<huge.stat().st_size
    source_root=Path(__file__).resolve().parents[2]
    source_files=['apps/assetaudit/main.cpp','apps/assetaudit/sha256.hpp','apps/assetaudit/test_asset_audit.py',
                  'components/files/configurationmanager.cpp','components/files/configurationmanager.hpp',
                  'components/resource/sceneloader.hpp']
    receipt={'result':'PASS','executable':str(exe),'executable_sha256':sha(exe),
             'audit_sources_sha256':{name:sha(source_root/name) for name in source_files},
             'fixture_root':str(base),'commands':RUNS,'full_counts':report['counts'],
             'full_issues':len(issues),'checks':['native NIF scene and nested missing texture','multiple plugin requesters',
             'missing model, malformed NIF and malformed image','DDS compressed metadata and truncated base/mip payload rejection',
             'native material parse and nested texture attribution','non-NIF missing image diagnostic keeps requesting plugin',
             'initially hidden animated particle emitter loads without false warning; detached emitter still warns',
             'BSA/loose/case winner precedence',
             'MGEF numeric override and LTEX plugin-local index','birthsign and particle texture fields',
             'sound/voice path normalization','SHA-256 independent hashlib vectors','non-ASCII profile path','no profile or input writes',
             'fully valid native asset fixture exits zero','bounded run remains incomplete','unsupported ESM4 remains incomplete','unsafe output rejected',
             'actual cancellation partial report' if os.name!='nt' else 'Windows signal cancellation not exercised']}
    write(base/'regression-receipt.json',json.dumps(receipt,indent=2)+'\n');print(json.dumps(receipt,indent=2))
    if temp:temp.cleanup()

if __name__=='__main__':main()
