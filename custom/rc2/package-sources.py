"""RC2 current evidence plus separately verified historical cumulative evidence."""
from pathlib import Path
import hashlib
import json
import importlib.util
import subprocess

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
    load_rc1(Path(__file__).resolve().parents[2]).require_rc1_cases(evidence_root)
