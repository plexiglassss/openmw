"""Run the upstream integration suite against exact published Windows packages.
Software graphics, public example content; not an RTX 5080 performance benchmark.
Does not touch installed user configuration, saves, or release binaries.
"""
import argparse, configparser, hashlib, json, os, pathlib, re, subprocess, sys, time

root = pathlib.Path.cwd()
out = root / "runtime-evidence"
out.mkdir(exist_ok=True)
parser=argparse.ArgumentParser()
parser.add_argument("variant", choices=["base","moc-default","moc-on"])
a=parser.parse_args()
variant=a.variant
engine_dir=root / "packages" / ("base" if variant=="base" else "moc")
exe=engine_dir/"openmw.exe"
expected={"base":"de2f95b890c4be89587b1d0b4b543e8957a64c36f92d7750e41635083b3f0473",
          "moc-default":"0850d701b2150dee479bfbfb9acbc1eb10cf475552e443fa7407c04c1fd43c58",
          "moc-on":"0850d701b2150dee479bfbfb9acbc1eb10cf475552e443fa7407c04c1fd43c58"}[variant]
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
if variant=="moc-on":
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
    setv("Models","use vertex buffers","true")
    setv("Shadows","enable shadows","true")
    setv("Shadows","terrain shadows","true")
    setv("Terrain","distant terrain","true")
with cfg.open("w",encoding="utf-8") as f: settings.write(f)
(root/"runtime-evidence"/f"{variant}-settings.cfg").write_bytes(cfg.read_bytes())
report={"variant":variant,"exe_sha256":expected,"example_suite_revision":"a1ba6fc9d7315c2158ef4c60349fc4e71b7ca343","graphics":"Mesa llvmpipe software","cases":[]}
try:
    for n,filter_value in enumerate(["teleport","save and load","player forward running"]):
        dest=out/variant/f"case-{n}"
        dest.mkdir(parents=True,exist_ok=True)
        cmd=[sys.executable,str(root/"scripts/integration_tests.py"),"--verbose","--omw",str(exe),"--workdir",str(dest),
             "--config",str(suite),"--resolution","640x480","--test_filter",filter_value]
        for sub in ["game_template","example_animated_creature","the_hub","integration_tests","example_static_props"]:
            cmd.extend(["--data",str(suite/sub/"data")])
        cmd.append(str(root/"scripts/data/integration_tests"))
        env=dict(os.environ,GALLIUM_DRIVER="llvmpipe",LIBGL_ALWAYS_SOFTWARE="1",PYTHONUTF8="1")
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
        print(json.dumps(row),flush=True)
        report["cases"].append(row)
        (out/f"{variant}-report.json").write_text(json.dumps(report,indent=2))
        if rc!=0: print(s[-6000:],flush=True)
finally:
    if original is None: cfg.unlink(missing_ok=True)
    else: cfg.write_bytes(original)
if not all(c["passed_nonzero"] for c in report["cases"]): sys.exit(1)
