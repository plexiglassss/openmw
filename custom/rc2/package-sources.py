"""RC2 current evidence plus separately verified historical cumulative evidence."""
from pathlib import Path
import hashlib
import json
import importlib.util
import subprocess
import xml.etree.ElementTree as ET

def load_rc1(source):
    path=Path(source)/"custom/rc1/package-sources.py"
    spec=importlib.util.spec_from_file_location("rc1_package_sources",path)
    obj=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(obj)
    return obj

def verify(source_root,evidence_root,commit):
    source_root,evidence_root=Path(source_root),Path(evidence_root)
    path=source_root/"custom/rc2/source-plan.json"
    plan=json.loads(path.read_text())
    digest=hashlib.sha256(path.read_bytes()).hexdigest()
    current,historical={},{}
    for name,phase in (("rc2-source-manifest.json","source"),("rc2-build-source-manifest.json","build")):
        doc=json.loads((evidence_root/name).read_text())
        if (doc.get("result")!="PASS" or doc.get("phase")!=phase or doc.get("commit")!=commit
            or doc.get("source_plan_sha256")!=digest
            or doc.get("upstream_rc2")!=plan["upstream_rc2"]
            or doc.get("custom_rc1")!=plan["custom_rc1"]
            or doc.get("preserved_ancestry_verified") is not True):
            raise ValueError("RC2 source evidence not bound to this merge: "+name)
        final_path=source_root/"custom/final52/source-plan.json"
        if final_path.exists():
            final=json.loads(final_path.read_text())
            if (doc.get("upstream_final")!=final["upstream_final"]
                or doc.get("final_merge")!=final["final_merge"]
                or doc.get("previous_custom")!=final["custom_rc2"]
                or doc.get("final_upstream_paths")!=len(final["merged_blobs"])
                or doc.get("final_source_plan_sha256")!=hashlib.sha256(final_path.read_bytes()).hexdigest()):
                raise ValueError("Final release evidence not bound to this merge: "+name)
        moc_path=source_root/"custom/final52/moc-plan.json"
        if moc_path.exists():
            moc=json.loads(moc_path.read_text())
            if (doc.get("moc_baseline")!=moc["baseline"]
                or doc.get("moc_source_plan_sha256")!=hashlib.sha256(moc_path.read_bytes()).hexdigest()
                or doc.get("moc_changed_paths")!=len(moc["candidate_blobs"])+1):
                raise ValueError("MOC source evidence not bound to this candidate: "+name)
        launcher_path=source_root/"custom/final52/launcher-plan.json"
        if launcher_path.exists():
            launcher=json.loads(launcher_path.read_text())
            if (doc.get("launcher_baseline")!=launcher["baseline"]
                or doc.get("launcher_source_plan_sha256")!=hashlib.sha256(launcher_path.read_bytes()).hexdigest()
                or doc.get("launcher_changed_paths")!=len(launcher["candidate_blobs"])+1):
                raise ValueError("Launcher source evidence not bound to this candidate: "+name)
        cache_path=source_root/"custom/final52/occlusion-cache-plan.json"
        if cache_path.exists():
            cache=json.loads(cache_path.read_text())
            if (doc.get("occlusion_cache_baseline")!=cache["baseline"]
                or doc.get("occlusion_cache_source_plan_sha256")!=hashlib.sha256(cache_path.read_bytes()).hexdigest()
                or doc.get("occlusion_cache_changed_paths")!=len(cache["candidate_blobs"])+1):
                raise ValueError("Occlusion cache evidence not bound to this candidate: "+name)
        scene_path=source_root/"custom/final52/scene-lua-plan.json"
        if scene_path.exists():
            scene=json.loads(scene_path.read_text())
            if (doc.get("scene_lua_baseline")!=scene["baseline"]
                or doc.get("scene_lua_source_plan_sha256")!=hashlib.sha256(scene_path.read_bytes()).hexdigest()
                or doc.get("scene_lua_changed_paths")!=len(scene["candidate_blobs"])+1):
                raise ValueError("Scene and Lua evidence not bound to this candidate: "+name)
        effects_path=source_root/"custom/final52/effects-audio-plan.json"
        if effects_path.exists():
            effects=json.loads(effects_path.read_text())
            if (doc.get("effects_audio_baseline")!=effects["baseline"]
                or doc.get("effects_audio_source_plan_sha256")!=hashlib.sha256(effects_path.read_bytes()).hexdigest()
                or doc.get("effects_audio_changed_paths")!=len(effects["candidate_blobs"])+1):
                raise ValueError("Effects and audio evidence not bound to this candidate: "+name)
        current[name]=doc
    rc1=json.loads((source_root/"custom/rc1/source-plan.json").read_text())
    union=rc1["custom_union"]
    prior=subprocess.check_output(["git","show",union+":custom/town-performance/source-plan.json"],cwd=source_root)
    prior_hash=hashlib.sha256(prior).hexdigest()
    for name,phase in (("town-performance-source-manifest.json","committed_source"),
                       ("town-performance-build-source-manifest.json","after_lookup")):
        doc=json.loads((evidence_root/name).read_text())
        if (doc.get("result")!="PASS" or doc.get("phase")!=phase or doc.get("commit")!=union
            or doc.get("source_plan_sha256")!=prior_hash
            or doc.get("accepted_heads_are_ancestors_of_commit") is not True):
            raise ValueError("Historical cumulative evidence changed: "+name)
        historical[name]=doc
    return current,historical,json.loads(prior)

def require_rc2_cases(evidence_root):
    source = Path(__file__).resolve().parents[2]
    load_rc1(source).require_rc1_cases(evidence_root)
    if (source/"custom/final52/source-plan.json").exists():
        required = {
            ("GpuSkinning", "AffineSimdMatchesScalarAndPreservesProjectiveFallback"),
            ("GpuSkinning", "OptionalModelVertexBuffersSkipDynamicAndSpecialGeometry"),
            ("LuaScriptsContainerTest", "TimerSetUpByTimerCallbackShouldRunAtNextUpdate"),
            ("LuaScriptsContainerTest", "GameTimerSchedulingSimulationTimerPreservesNextPassOrdering"),
        }
        if (source/"custom/final52/moc-plan.json").exists():
            required |= {
                ("OcclusionCulling", "RasterizationAndFrameReset"),
                ("OcclusionCulling", "InvalidProjectionWireframeAndGeometryFailOpen"),
                ("OcclusionCulling", "AsyncTerrainMergesAndClearsBeforeNextFrame"),
            }
        if (source/"custom/final52/occlusion-cache-plan.json").exists():
            required |= {
                ("OcclusionDiskCacheTest", "GeometryAndEmptyResultsSurviveRestart"),
                ("OcclusionDiskCacheTest", "ChangedContentMissesWithoutDiscardingOtherMeshes"),
                ("OcclusionDiskCacheTest", "RejectsStaleCorruptAndTruncatedData"),
                ("OcclusionDiskCacheTest", "FailedReplacementPreservesPreviousCache"),
            }
        if (source/"custom/final52/scene-lua-plan.json").exists():
            required.add(("LuaStateTest", "ArrivalAsyncIsPrivateAndRequiresOnce"))
        if (source/"custom/final52/effects-audio-plan.json").exists():
            required |= {
                ("SoundResidency", "AliasesStayPinnedUntilLastRelease"),
                ("SoundResidency", "LegacyIsolationRetryAndEvictionOrder"),
                ("PcmWave", "ReadSimpleAndRejectUnsupportedWithoutPublishing"),
            }
        cases = {(c.get("classname"), c.get("name")): c
                 for c in ET.parse(Path(evidence_root)/"components-tests.xml").getroot().iter("testcase")}
        for key in required:
            case = cases.get(key)
            if case is None or case.get("status")!="run" or case.get("result")!="completed" or any(
                    child.tag in {"failure","error","skipped"} for child in case):
                raise ValueError("Final release native regression missing or failed: " + repr(key))
