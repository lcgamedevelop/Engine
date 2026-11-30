"""Repeatable native rendering comparisons using the existing editor MCP session."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
from pathlib import Path
import subprocess
import sys
import time
import uuid

PROJECT = Path(__file__).resolve().parents[1]
ROOT = PROJECT.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_output, record_path, record_root

sys.path.insert(0, str(ROOT / "projects/showcase/tests"))
from mcp_interaction_test import (EditorMcpSession, click, execute, get_status,
                                  lifecycle, require, wait_for, ui_element)

NATIVE = '''
import RenderLab from "./game.js";
import { Camera, Transform, MeshRenderer, Render, Engine, Window } from "engine";
export default function(args: any, gameplay: unknown) {
    if (!(gameplay instanceof RenderLab) || !gameplay.scene) throw new Error("No active Bistro scene");
    const scene = gameplay.scene;
    const cameraNode = scene.FindNode("Render Camera");
    if (!cameraNode) return {...gameplay.Inspect(),accepted:[],nodes:{},actualSceneId:null};
    const camera = cameraNode.GetComponent(Camera)!;
    const accepted: boolean[] = [];
    let selectedDisplayMode = null;
    if (args.camera) {
        const p = args.camera.position, r = args.camera.rotation;
        accepted.push(cameraNode.GetComponent(Transform)!.SetPosition(p[0],p[1],p[2]));
        accepted.push(cameraNode.GetComponent(Transform)!.SetRotation(r[0],r[1],r[2]));
        accepted.push(camera.SetPerspective(args.camera.fov ?? 60, 0.1, 600));
    }
    for (const a of args.actions ?? []) {
        const node = a.child ? scene.FindNode("Bistro content")?.FindChild(a.child) : scene.FindNode(a.node);
        const mesh = node?.GetComponent(MeshRenderer);
        const mat = mesh?.GetMaterial(a.slot ?? 0);
        if (a.op === "materials") {
            const content = scene.FindNode("Bistro content");
            for (const target of a.targets) {
                const material = content?.FindChild(target.child)?.GetComponent(MeshRenderer)?.GetMaterial(target.slot);
                accepted.push(!!(a.property === "blend" ? material?.SetBlendMode(a.value) : material?.SetFloat(a.property,a.value)));
            }
        } else if (a.op === "culling") accepted.push(camera.SetFrustumCulling(a.value));
        else if (a.op === "visible") accepted.push(!!node?.SetVisible(a.value));
        else if (a.op === "float") accepted.push(!!mat?.SetFloat(a.name, a.value));
        else if (a.op === "v4") accepted.push(!!mat?.SetV4(a.name, a.value[0],a.value[1],a.value[2],a.value[3]));
        else if (a.op === "blend") accepted.push(!!mat?.SetBlendMode(a.value));
        else if (a.op === "shader") accepted.push(!!mat?.SetShader(a.value));
        else if (a.op === "msaa") accepted.push(Render.SetMsaaSamples(a.value));
        else if (a.op === "anisotropy") accepted.push(Render.SetMaxAnisotropy(a.value));
        else if (a.op === "resolution") {
            const mode = Window.GetDisplayModes()?.filter(candidate =>
                Math.round(candidate.width * candidate.pixelDensity) === a.width &&
                Math.round(candidate.height * candidate.pixelDensity) === a.height)
                .sort((left, right) => right.refreshRate - left.refreshRate)[0];
            selectedDisplayMode = mode ?? null;
            accepted.push(!!mode && Window.SetMode("fullscreen", mode));
        } else if (a.op === "timing") {
            accepted.push(Render.SetVSync(a.vsync));
            accepted.push(Engine.SetTargetFrameRate(a.fps));
        } else throw new Error("Unknown native suite action");
    }
    const names = ["Render Camera","Sun","Environment", ...(args.names ?? [])];
    const nodes: any = {};
    for (const name of names) {
        const n = scene.FindNode(name);
        if (n) nodes[name] = {sceneId:n.sceneId.toString(),nodeId:n.id.toString()};
    }
    const pos = cameraNode.GetComponent(Transform)?.GetWorldPosition();
    const forward = cameraNode.GetComponent(Transform)?.GetWorldForward();
    const viewport = Render.GetViewportSize();
    return {...gameplay.Inspect(), accepted, nodes, actualSceneId:cameraNode.sceneId.toString(),
        position:pos ? [pos.x,pos.y,pos.z] : null,
        forward:forward ? [forward.x,forward.y,forward.z] : null,
        cameraCulling:camera.frustumCullingEnabled,window:Window.GetSize(),
        selectedDisplayMode,windowMode:Window.GetMode(),
        render:{size:viewport ? [viewport.x,viewport.y] : null,vsync:Render.GetVSync(),msaa:Render.GetMsaaSamples(),
            anisotropy:Render.GetMaxAnisotropy(),targetFps:Engine.GetTargetFrameRate()}};
}
'''


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.replace(path)


def camera_pose(position, target, fov=60):
    d = [target[i] - position[i] for i in range(3)]
    length = math.sqrt(sum(v*v for v in d))
    return {"position":position, "rotation":[math.degrees(math.asin(d[1]/length)),
        math.degrees(math.atan2(-d[0],-d[2])),0], "fov":fov}


class Suite:
    def __init__(self, session, output):
        self.session, self.output = session, output
        status = get_status(session)
        self.run = status["runId"] if status.get("running") else lifecycle(session,"start_project","running")["runId"]
        self.nodes = {}
        self.scope = None
        self.scene_baseline = {}
        self.hud = []
        schema=[]
        cursor=None
        while True:
            listing=session.rpc("tools/list",{"cursor":cursor} if cursor else {})
            schema.extend(listing.get("tools",[]))
            cursor=listing.get("nextCursor")
            if not cursor:break
        write_json(output/("tool-schema-"+str(time.time_ns())+".json"),schema)
        self.setting_keys = next(t for t in schema if t["name"]=="set_render_settings")["inputSchema"]["properties"]
        self.original_render = self.native()["render"]
        binary=ROOT/"output/macos/arm64/release/editor/editor_app"
        fingerprint=hashlib.sha256()
        with binary.open("rb") as stream:
            for block in iter(lambda:stream.read(1024*1024),b""):fingerprint.update(block)
        self.metadata={"binarySha256":fingerprint.hexdigest(),"backend":"Metal",
            "head":subprocess.check_output(["git","rev-parse","HEAD"],cwd=ROOT,text=True).strip(),
            "manifestSha256":hashlib.sha256((PROJECT/"tests/render_cases.json").read_bytes()).hexdigest()}

    def native(self, **args):
        state = execute(self.session,self.run,NATIVE,args,"render-suite.ts")
        require(all(state["accepted"]), f"Native action rejected: {args}, {state}")
        self.nodes = state["nodes"]
        return state

    def hud_visible(self, visible):
        if not self.hud:
            self.hud = [ui_element(self.session,i)[0]["handle"] for i in ["toolbar","camera-editor"]]
        for handle in self.hud:
            self.session.call("set_ui_element", {"target":handle,"operation":"visible","value":visible})

    def settle(self, frames=10):
        first = self.session.call("get_render_submission_stats")["frameNumber"]
        return wait_for("new submitted frames", lambda:self.session.call("get_render_submission_stats"),
                        lambda r:r["frameNumber"]>=first+frames, 60)

    def scene(self, name):
        current = self.native()
        if current["selected"]!=name:
            self.hud_visible(True)
            click(self.session,"scene-"+name)
        state = wait_for("Bistro scene activation", self.native,
            lambda r:r["selected"]==name and not r["loading"] and r["sceneValid"],150)
        require(not state["error"], f"Scene failed: {state}")
        st = wait_for("matching submitted scene", lambda:get_status(self.session),
            lambda r:r.get("frame",{}).get("kind")=="scene" and r["frame"]["sceneId"]==state["actualSceneId"],150)
        self.scope = {"worldEpoch":st["frame"]["worldEpoch"],"value":state["actualSceneId"]}
        self.hud_visible(False)
        if name not in self.scene_baseline:
            settings = self.session.call("get_render_settings")
            self.scene_baseline[name] = {k:v for k,v in settings.items() if k in self.setting_keys}
        # Re-entering a scene creates new native node identities.
        self.scene_baseline[name]["atmosphereSunNodeId"] = self.nodes["Sun"]["nodeId"]
        self.restore_settings(name)
        return state

    def restore_settings(self, name):
        self.session.call("set_render_settings",self.scene_baseline[name])

    def actions(self, actions):
        for action in actions:
            if "frames" in action:
                self.settle(action["frames"])
                continue
            if "op" in action:
                self.native(actions=[action])
                continue
            args = dict(action.get("args",{}))
            if action.get("target"):
                if action["target"] not in self.nodes:
                    self.native(names=[action["target"]])
                args.update(self.nodes[action["target"]])
            self.session.call(action["tool"],args)

    def ready(self, case, phase):
        self.settle(case.get("settleFrames",10))
        if case.get("opaqueCandidates"):
            expected=case["opaqueCandidates"][phase]
            return wait_for("material blend publication",lambda:self.session.call("get_render_submission_stats"),
                lambda r:next((v["candidateMeshes"]==expected for v in r["views"] if v["viewId"]==113),False),120)
        if case.get("submission")=="meshlet" and phase=="on":
            return wait_for("completed meshlet visibility sample",lambda:self.session.call("get_render_submission_stats"),
                lambda r:next((v["meshletGpu"]["state"]=="ready" for v in r["views"] if v["viewId"]==113),False),60)
        if case.get("ready") in ["vsm","vsm_debug"]:
            enabled = phase=="on" or case["ready"]=="vsm_debug"
            return wait_for("VSM convergence",lambda:self.session.call("get_vsm_status"),
                lambda r:(r["state"]=="ready" and r["demandedPages"]>0 and r["fallbackPages"]==0 and
                          r["redrawnPages"]==0 and r["frame"]["ready"]) if enabled else
                         r["state"]=="disabled" and r["residentBytes"]=="0",90)
        if case.get("ready")=="rvt":
            return wait_for("RVT convergence",lambda:self.session.call("get_rvt_status"),
                lambda r:(r["effective"] and r["requiredPages"]>0 and r["readyPages"]==r["requiredPages"])
                    if phase=="on" else not r["requested"] and r["residentBytes"]=="0",90)
        return None

    def snapshot(self):
        return {"native":self.native(),"settings":self.session.call("get_render_settings"),
                "features":self.session.call("get_render_features"),
                "submissions":self.session.call("get_render_submission_stats"),
                "status":get_status(self.session)}

    def capture(self, folder, phase):
        path = folder/f"{phase}.png"
        capture = self.session.capture(str(path.relative_to(record_root())),inspect_black=True,scope=self.scope)
        require(capture.get("state")=="complete" and capture.get("opaqueBlack") is False and
                capture["frame"]["meshDraws"]>0 and capture["frame"]["uiDraws"]==0,
                f"Invalid scene screenshot: {capture}")
        # Compression changes the container only; retain exactly the captured RGBA pixels.
        from PIL import Image
        with Image.open(path) as source:
            source.save(path,compress_level=3)
        capture["archivePath"] = str(path.relative_to(self.output))
        capture["sha256"] = hashlib.sha256(path.read_bytes()).hexdigest()
        return capture


def difference(first, second):
    from PIL import Image
    import numpy as np
    with Image.open(first) as a, Image.open(second) as b:
        require(a.size==b.size,"Comparison image sizes differ")
        delta = np.abs(np.array(a.convert("RGB"),dtype=np.int16)-np.array(b.convert("RGB"),dtype=np.int16))
    max_channel = delta.max(axis=2)
    return {"meanAbsoluteError":float(delta.mean()),"changedFraction":float((max_channel>2).mean()),
            "maximumChannelError":int(delta.max())}


def visual_case(suite, case):
    folder = suite.output/case["id"]
    attempt=1
    while folder.exists():
        attempt+=1
        folder=suite.output/(case["id"]+f"-attempt-{attempt}")
    folder.mkdir()
    record = {"case":case,"status":"failed","phases":[],"issues":[],"build":suite.metadata}
    try:
        suite.scene(case["scene"])
        suite.native(names=case.get("names",[]))
        suite.native(camera=camera_pose(case["position"],case["target"],case.get("fov",60)))
        suite.actions(case.get("prepare",[]))
        for phase,actions in [("off",case["off"]),("on",case["on"]),("restored",case["off"])]:
            suite.actions(actions)
            ready = suite.ready(case,"on" if phase=="on" else "off")
            capture = suite.capture(folder,phase)
            record["phases"].append({"phase":phase,"capture":capture,"ready":ready,"state":suite.snapshot()})
        record["effectDifference"] = difference(folder/"off.png",folder/"on.png")
        record["restoreDifference"] = difference(folder/"off.png",folder/"restored.png")
        delta,restore = record["effectDifference"],record["restoreDifference"]
        if restore["meanAbsoluteError"]>0.15 or restore["changedFraction"]>0.01:
            raise RuntimeError("Disabled-again image did not return to the original baseline")
        if case["expectation"]=="changed" and delta["changedFraction"]<case.get("minimumChangedFraction",0.0001):
            record["issues"].append("The enabled image has no measurable effect at this camera")
        if case["expectation"]=="equivalent" and (delta["meanAbsoluteError"]>0.15 or delta["changedFraction"]>0.01):
            record["issues"].append("Rendering optimization changed the image beyond tolerance")
            require(delta["meanAbsoluteError"]<=5 and delta["changedFraction"]<=.1,
                    "Rendering optimization substantially changed the scene image")
        if case.get("submission"):
            off,on=main_view(record,0),main_view(record,1)
            if case["submission"]=="instancing":
                require(on["directInstanceBatches"]>off["directInstanceBatches"] and on["drawCalls"]<off["drawCalls"],
                        "Instancing did not merge actual native draw submissions")
            if case["submission"]=="culling":
                require(on["culledMeshes"]>off["culledMeshes"],"Frustum culling did not reject any offscreen meshes")
            if case["submission"]=="lod":
                require(on["directTriangles"]<off["directTriangles"],"Static LOD did not reduce native triangle submissions")
            if case["submission"]=="meshlet":
                require(on["indirectBatches"]>0 and on["meshletGpu"]["state"]=="ready",
                        "Meshlet rendering has no indirect submission or completed GPU visibility sample")
        record["status"] = "passed" if not record["issues"] else "needs_review"
    except Exception as error:
        record["issues"].append(str(error))
    finally:
        try:
            suite.actions(case.get("cleanup",case["off"]))
            suite.restore_settings(case["scene"])
        except Exception as error:
            record["issues"].append("Restoration failed: "+str(error))
            record["status"]="failed"
        write_json(folder/"result.json",record)
    print(f'{record["status"].upper()} {case["id"]}: {record["issues"]}',flush=True)
    return record


def main_view(record, index):
    views=record["phases"][index]["state"]["submissions"]["views"]
    return next(v for v in views if v["viewId"]==113)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server",type=Path,default=ROOT/"build/ninja-engine-test-release/mcp_app")
    parser.add_argument("--runtime-dir",type=Path,default=record_path("records/logs/render-lab/runtime"))
    parser.add_argument("--output",type=Path)
    parser.add_argument("--resume",type=Path,help="Continue an archive without repeating complete cases")
    parser.add_argument("--only",help="Comma-separated case IDs")
    parser.add_argument("--retry",help="Re-run these complete case IDs while retaining earlier evidence")
    parser.add_argument("--close-editor",action="store_true")
    args = parser.parse_args()
    output = args.resume or args.output or record_path("records/validation/render-lab/render-suite")/(datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")+"-"+uuid.uuid4().hex[:6])
    output = record_output(output)
    output.mkdir(parents=True,exist_ok=bool(args.resume))
    manifest = json.loads((PROJECT/"tests/render_cases.json").read_text())
    known={c['id'] for c in manifest['cases']}
    for selection in [args.only,args.retry]:
        if selection:
            unknown=set(selection.split(','))-known
            require(not unknown,'Unknown rendering case IDs: '+', '.join(sorted(unknown)))
    cases = [c for c in manifest["cases"] if not args.only or c["id"] in args.only.split(",")]
    require(bool(cases),"No rendering cases selected")
    result = {"started":datetime.now(timezone.utc).isoformat(),"cases":[],"gaps":manifest["gaps"],
              "caseManifestSha256":hashlib.sha256((PROJECT/"tests/render_cases.json").read_bytes()).hexdigest(),
              "note":"Automated evidence checks do not replace visual review or prove physical correctness"}
    if args.resume:
        result=json.loads((output/"result.json").read_text())
        result.pop("ended",None)
        result["passed"]=False
        result["gaps"]=manifest["gaps"]
        result["caseManifestSha256"]=hashlib.sha256((PROJECT/"tests/render_cases.json").read_bytes()).hexdigest()
        retry=set(args.retry.split(",")) if args.retry else set()
        retired = [c for c in result["cases"] if c["case"]["id"] not in known]
        if retired:
            result.setdefault("priorAttempts", []).extend(retired)
            result["cases"] = [c for c in result["cases"] if c["case"]["id"] in known]
        complete={c["case"]["id"] for c in result["cases"] if c["status"] in ["passed","needs_review"] and c["case"]["id"] not in retry}
        cases=[c for c in cases if c["id"] not in complete]
    ledger=output/(f"receipts-resume-{time.time_ns()}.jsonl" if args.resume else "receipts.jsonl")
    with EditorMcpSession(args.server,PROJECT,args.runtime_dir,ledger,timeout=150) as session:
        suite = Suite(session,output)
        try:
            for case in cases:
                previous=[c for c in result["cases"] if c["case"]["id"]==case["id"]]
                result.setdefault("priorAttempts",[]).extend(previous)
                result["cases"]=[c for c in result["cases"] if c["case"]["id"]!=case["id"]]
                result["cases"].append(visual_case(suite,case))
                write_json(output/"result.json",result)
                if result["cases"][-1]["status"]=="failed":
                    raise RuntimeError("Rendering case failed; repair it before resuming the preserved archive")
        finally:
            # A fatal renderer exit must retain the original failure, not replace it with
            # errors from restoring controls in a process that has already stopped.
            if get_status(session).get("running"):
                suite.hud_visible(True)
                original=suite.original_render
                suite.native(actions=[{"op":"timing","vsync":original["vsync"],"fps":original["targetFps"]},
                                      {"op":"msaa","value":original["msaa"]},
                                      {"op":"anisotropy","value":original["anisotropy"]}])
            if args.close_editor and get_status(session).get("editorAlive"):
                session.call("close_editor",{"delayMs":500})
                wait_for("owned editor closed",lambda:get_status(session),lambda r:not r.get("editorAlive"),30)
    result["ended"]=datetime.now(timezone.utc).isoformat()
    result["passed"]=all(c["status"]=="passed" for c in result["cases"])
    write_json(output/"result.json",result)
    (record_path("records/logs/render-lab/session-files/latest-render-suite.txt")).write_text(str(output)+"\n")
    print(f"Rendering archive: {output}",flush=True)
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
