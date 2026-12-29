"""Run the upstream integration suite against exact published Windows packages.
Software graphics, public example content; not an RTX 5080 performance benchmark.
Does not touch installed user configuration, saves, or release binaries.
"""
import argparse, configparser, hashlib, json, os, pathlib, re, subprocess, sys, time

root = pathlib.Path.cwd()
out = root / "runtime-evidence"
out.mkdir(exist_ok=True)
parser=argparse.ArgumentParser()
parser.add_argument("variant", choices=["baseline","candidate","rollback","full"])
variant=parser.parse_args().variant
exe=root/"packages"/"playtest"/"openmw.exe"
expected="fe859d60b13457fbfb09a5ad017c272a63d02d4e68b7ec3331fdeb0af77e25db"
assert hashlib.file_digest(exe.open("rb"),"sha256").hexdigest()==expected
suite=root/"example-suite"
cfg=suite/"settings.cfg"
original=cfg.read_bytes() if cfg.exists() else None
settings=configparser.ConfigParser(interpolation=None,strict=False)
settings.optionxform=str
if original: settings.read_string(original.decode("utf-8-sig"))
def setv(section,key,value):
    if not settings.has_section(section): settings.add_section(section)
    settings.set(section,key,value)
if variant in ("candidate", "rollback", "full"):
    for k,v in {
        "occlusion culling":"true",
        "occlusion culling terrain":"true",
        "occlusion culling planes":"true",
        "occlusion culling early planes":"true",
        "occlusion culling supplemental meshes":"true",
        "occlusion culling paged chunks":"true",
        "occlusion culling async terrain":"true",
        "occlusion culling shadow casters":"true",
        "occlusion culling diagnostics":"true",
    }.items(): setv("Camera",k,v)
    setv("Shaders","force shaders","true")
    setv("Models","use vertex buffers","true")
    setv("Shadows","enable shadows","true")
    setv("Shadows","terrain shadows","true")
    setv("Terrain","distant terrain","true")
with cfg.open("w",encoding="utf-8") as f: settings.write(f)
(root/"runtime-evidence"/f"{variant}-settings.cfg").write_bytes(cfg.read_bytes())
report={"variant":variant,"exe_sha256":expected,"example_suite_revision":"a1ba6fc9d7315c2158ef4c60349fc4e71b7ca343","graphics":"Mesa llvmpipe software","cases":[]}
import wave, csv
assets=root/"playback-fixtures"
(assets/"sound").mkdir(parents=True,exist_ok=True)
for width in [1,2]:
    with wave.open(str(assets/"sound"/f"playback{width}.wav"),"wb") as wavefile:
        wavefile.setnchannels(1)
        wavefile.setframerate(22050)
        wavefile.setsampwidth(width)
        wavefile.writeframes((bytes([128]) if width==1 else bytes(2))*22050)
try:
    for n,filter_value in enumerate(["effects and playback","teleport","save and load","player forward running","player approaches and attacks a creature","equipped weapon damages a stationary target"]):
        dest=out/variant/f"case-{n}"
        dest.mkdir(parents=True,exist_ok=True)
        cmd=[sys.executable,str(root/"scripts/integration_tests.py"),"--verbose","--omw",str(exe),"--workdir",str(dest),
             "--config",str(suite),"--resolution","640x480","--test_filter",filter_value]
        for sub in ["game_template","example_animated_creature","the_hub","integration_tests","example_static_props"]:
            cmd.extend(["--data",str(suite/sub/"data")])
        cmd.extend(["--data",str(assets)])
        cmd.append(str(root/"scripts/data/integration_tests"))
        env=dict(os.environ,GALLIUM_DRIVER="llvmpipe",LIBGL_ALWAYS_SOFTWARE="1",PYTHONUTF8="1")
        env["ALSOFT_DRIVERS"]="null"
        selected={}
        features=['OPENMW_FRAME_HANDOFF', 'OPENMW_FRAME_UPLOADS', 'OPENMW_FRAME_SCENE', 'OPENMW_FRAME_LUA']
        states={key:"1" if variant=="full" or (variant=="candidate" and key in selected) else "0" for key in features}
        if variant=="rollback":
            for name in features:
                env.pop(name,None)
        else:
            env.update(states)
        report["overrides"]={key:env[key] for key in features if key in env}
        report["features"]=states
        if n==0:
            env["OPENMW_TIMING_FILE"]=str(dest/"timings.csv")
        start=time.monotonic()
        log=dest/"test-output.txt"
        with log.open("w",encoding="utf-8") as stream:
            try:
                proc=subprocess.run(cmd,stdout=stream,stderr=subprocess.STDOUT,env=env,timeout=300)
                rc=proc.returncode
            except subprocess.TimeoutExpired:
                rc=124
                stream.write("\nTEST HARNESS TIMEOUT\n")
        s=log.read_text(encoding="utf-8",errors="replace")
        passed=re.findall(r"\[       OK \]\s+(.+)",s)
        failed=re.findall(r"\[  FAILED  \]\s+(.+)",s)
        events=[line for line in s.splitlines() if "Occlusion culling:" in line or "OcclusionPlanes:" in line or "occlusion:" in line.lower()]
        renderer=[line for line in s.splitlines() if any(term in line.lower() for term in ["llvmpipe","opengl renderer","gl_renderer"])]
        row={"filter":filter_value,"exit":rc,"passed":passed,"failed":failed,"seconds":round(time.monotonic()-start,2),
             "occlusion_log":events[:60],"renderer_log":renderer[:20],
             "passed_nonzero":rc==0 and bool(passed) and not failed}
        if n==0 and variant!="baseline":
            with (dest/"timings.csv").open(encoding="utf8",errors="replace") as f:
                timers=list(csv.DictReader(f))
            routes={name:[x["callback"] for x in timers if x["source"]=="sound/"+name+".wav"] for name in ("playback1","playback2")}
            fx=[x for x in timers if x["category"]=="effect"]
            row["routes"]=routes
            row["effects"]=len(fx)
            fg=routes["playback2"]
            direct=True
            routes_ok=(("readPcm" in fg)==direct and ("decode" in fg)!=direct and "upload" in fg
                and "decode" in routes["playback1"] and "upload" in routes["playback1"] and bool(fx))
            row["passed_nonzero"] &= routes_ok
            samples = {k: sum(int(t["calls"]) for t in timers if t["category"]=="thread-sample" and t["callback"]==k) for k in ("wall","cpu")}
            samples["playerFrame"] = sum(int(t["calls"]) for t in timers if t["category"]=="lua-sync" and t["callback"]=="playerFrame")
            samples["insert"] = sum(int(t["calls"]) for t in timers if t["category"]=="model-asset" and t["callback"].startswith("insert"))
            for phase in ("sceneGraph","renderTraversal"):
                clocks = {k:sum(int(t["calls"]) for t in timers if t["category"]=="thread-sample" and t["source"]==phase and t["callback"]==k) for k in ("wall","cpu")}
                assert clocks["wall"]==clocks["cpu"] and clocks["wall"]>0
                samples[phase]=clocks["wall"]
            row["streaming"] = samples
            row["passed_nonzero"] &= samples["wall"]==samples["cpu"] and min(samples.values())>0
        print(json.dumps(row),flush=True)
        report["cases"].append(row)
        (out/f"{variant}-report.json").write_text(json.dumps(report,indent=2))
        if rc!=0: print(s[-6000:],flush=True)
finally:
    if original is None: cfg.unlink(missing_ok=True)
    else: cfg.write_bytes(original)
if not all(c["passed_nonzero"] for c in report["cases"]): sys.exit(1)
