"""Run the project's real scene, camera and screenshot workflow through existing MCP."""
import argparse
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import subprocess
import sys
import uuid

PROJECT = Path(__file__).resolve().parents[1]
ROOT = PROJECT.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_path, record_root

sys.path.insert(0, str(ROOT / "projects/showcase/tests"))
from mcp_interaction_test import (EditorMcpSession, click, execute, get_status,
                                  lifecycle, require, wait_for, ui_element, finish_input)

READ = '''
import RenderLab from "./game.js";
import { Transform, MeshRenderer } from "engine";
export default function(_args: unknown, gameplay: unknown) {
    if (!(gameplay instanceof RenderLab)) throw new Error("Unexpected project Gameplay instance");
    const node = gameplay.scene?.FindNode("Render Camera");
    const position = node?.GetComponent(Transform)?.GetWorldPosition();
    const probes = (_args as Record<string, { name: string; child: string; slot: number }[]>)[gameplay.model.selected] ?? [];
    const content = gameplay.scene?.FindNode("Bistro content");
    const materialBindings = probes.map(probe => {
        const material = content?.FindChild(probe.child)?.GetComponent(MeshRenderer)?.GetMaterial(probe.slot);
        return { name: probe.name, valid: material?.IsValid() ?? false,
            baseColorTexture: material?.GetTexture("baseColorTexture") ?? null,
            normalTexture: material?.GetTexture("normalTexture") ?? null,
            ormTexture: material?.GetTexture("ormTexture") ?? null,
            blendMode: material?.GetBlendMode() ?? null };
    });
    return { ...gameplay.Inspect(), materialBindings, actualSceneId: node?.sceneId.toString() ?? null,
             actualCameraPosition: position ? [position.x,position.y,position.z] : null };
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server",type=Path,default=ROOT/"build/ninja-engine-test-release/mcp_app")
    parser.add_argument("--runtime-dir",type=Path,default=record_path("records/logs/render-lab/runtime"))
    parser.add_argument("--close-editor",action="store_true")
    parser.add_argument("--restart",action="store_true")
    args=parser.parse_args()
    label=datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")+"-"+uuid.uuid4().hex[:6]
    output=record_path("records/validation/render-lab/workflow")/label
    output.mkdir(parents=True,exist_ok=False)
    probes=json.loads((PROJECT/"tests/material_probes.json").read_text())
    result={"passed":False,"phase":"material-restoration","captures":[],"cleanCaptures":[],
            "transitions":[],"issues":[]}
    try:
        with EditorMcpSession(args.server,PROJECT,args.runtime_dir,output/"receipts.jsonl",timeout=150) as session:
            try:
                status=get_status(session)
                require(status.get("editorAlive"),"Start this project's editor first")
                if status.get("running") and args.restart:
                    lifecycle(session,"stop_project","idle")
                status=get_status(session)
                run=status["runId"] if status.get("running") else lifecycle(session,"start_project","running")["runId"]
                def inspect():
                    state=execute(session,run,READ,probes,"workflow-state.ts")
                    require(not state["error"],f"Project reported an error: {state}")
                    return state
                def set_hud_visible(visible):
                    for element_id in ["toolbar","camera-editor"]:
                        element,_=ui_element(session,element_id)
                        session.call("set_ui_element",{"target":element["handle"],"operation":"visible","value":visible})
                def matches_camera(value):
                    position=value.get("actualCameraPosition")
                    return position is not None and all(abs(position[i]-value["camera"]["position"][i])<1e-5 for i in range(3))
                def scene_scope(scene_id):
                    # Gameplay owns and releases its load requests; use the surviving scene identity.
                    status=wait_for("target scene frame",lambda:get_status(session),
                        lambda value:value.get("frame",{}).get("kind")=="scene" and
                            value["frame"].get("sceneId")==scene_id and value.get("windowDrawable",True),150)
                    require(not status.get("hostErrorCode"),f"Runtime host failed: {status}")
                    return {"worldEpoch":status["frame"]["worldEpoch"],"value":scene_id}
                for case in ["exterior","interior","exterior"]:
                    previous=inspect()
                    if previous["selected"] != case:
                        click(session,f"scene-{case}")
                    current=wait_for("scene activation",inspect,
                        lambda value:value["selected"]==case and not value["loading"] and value["sceneValid"],150)
                    scope=scene_scope(current["actualSceneId"])
                    require(len(current["materialBindings"]) == len(probes[case]),
                            "Material probes are missing from the active scene")
                    for actual,expected in zip(current["materialBindings"],probes.get(case,[])):
                        require(actual["valid"] and actual["name"]==expected["name"],f"Material handle is invalid: {actual}")
                        require(all(actual[sampler]==path for sampler,path in expected["expected"].items()),
                                f"Native material texture mapping did not match: {actual}, {expected}")
                    result["transitions"].append(current)
                    count=3 if len(result["transitions"])<=2 else 1
                    for index in range(count):
                        revision=inspect()["camera"]["revision"]
                        click(session,f"camera-{index}")
                        state=wait_for("camera update",inspect,
                            lambda value:value["camera"]["index"]==index and value["camera"]["revision"]>revision and matches_camera(value),30)
                        serial=len(result["captures"])
                        captures=[session.capture(str((output/f"{serial:02d}-{case}-camera-{index}.png").relative_to(record_root())),
                                                  inspect_black=True,scope=scope)]
                        for capture in captures:
                            require(capture["state"]=="complete" and capture["frame"]["kind"]=="scene" and
                                    capture["frame"]["meshDraws"]>0 and capture["opaqueBlack"] is False,
                                    f"Expected a drawable scene frame: {capture}")
                            result["captures"].append({**capture,"case":case,"camera":state["camera"],"content":state["content"]})
                        if len(result["transitions"])<=2 and (
                                case=="exterior" and index==1 or case=="interior" and index in [0,1]):
                            set_hud_visible(False)
                            try:
                                clean=session.capture(str((output/f"clean-{case}-camera-{index}.png").relative_to(record_root())),
                                                      inspect_black=True,scope=scope)
                                require(clean["frame"]["meshDraws"]>0 and clean["frame"]["uiDraws"]==0,
                                        f"Clean capture still contains UI: {clean}")
                                result["cleanCaptures"].append({**clean,"case":case,"camera":state["camera"],"content":state["content"]})
                            finally:
                                set_hud_visible(True)
                before=inspect()
                def enter_value(element_id, text):
                    element,_=ui_element(session,element_id)
                    handle=element["handle"]
                    events=[{"type":"focus","target":handle},
                            {"type":"key_down","key":"End","target":handle},
                            {"type":"key_up","key":"End","target":handle}]
                    for _ in element["value"]:
                        events.extend([{"type":"key_down","key":"Backspace","target":handle},
                                       {"type":"key_up","key":"Backspace","target":handle}])
                    events.append({"type":"text","text":text,"target":handle})
                    finish_input(session,session.call("ui_input",{"documentId":handle["documentId"],"events":events}))
                    actual=session.call("get_ui_element",{"target":handle})
                    require(actual["value"]==text,f"Camera input did not match: {actual}")
                expected_position=[-17.0,4.5,-1.0]
                expected_fov=65
                target=[-1.0,3.0,-2.0]
                direction=[target[i]-expected_position[i] for i in range(3)]
                length=math.sqrt(sum(value*value for value in direction))
                rotation=[math.degrees(math.asin(direction[1]/length)),
                          math.degrees(math.atan2(-direction[0],-direction[2])),0.0]
                for key,value in zip(["camera-x","camera-y","camera-z","camera-pitch","camera-yaw","camera-roll"],
                                     expected_position+rotation):
                    enter_value(key,str(value))
                enter_value("camera-fov",str(expected_fov))
                click(session,"apply-camera")
                custom=wait_for("manual camera apply",inspect,
                    lambda value:value["camera"]["index"]==-1 and value["camera"]["revision"]>before["camera"]["revision"] and matches_camera(value),30)
                require(all(abs(custom["camera"]["position"][i]-expected_position[i])<1e-5 for i in range(3)) and
                        custom["camera"]["fov"]==expected_fov,
                        "Camera did not use the values entered through actual UI input")
                result["manualCamera"]=custom
                for capture in [session.capture(str((output/f'{len(result["captures"]):02d}-exterior-custom-camera.png').relative_to(record_root())),
                                                inspect_black=True,scope=scene_scope(custom["actualSceneId"]))]:
                    require(capture["frame"]["meshDraws"]>0 and not capture["opaqueBlack"],"Custom camera did not render the scene")
                    result["captures"].append({**capture,"case":"exterior","camera":custom["camera"],"content":custom["content"]})
                set_hud_visible(False)
                try:
                    clean=session.capture(str((output/"clean-exterior-custom.png").relative_to(record_root())),
                                          inspect_black=True,scope=scene_scope(custom["actualSceneId"]))
                    require(clean["frame"]["meshDraws"]>0 and clean["frame"]["uiDraws"]==0,
                            f"Clean street capture still contains UI: {clean}")
                    result["cleanCaptures"].append({**clean,"case":"exterior","camera":custom["camera"],"content":custom["content"]})
                finally:
                    set_hud_visible(True)
                lifecycle(session,"stop_project","idle")
                run=lifecycle(session,"start_project","running")["runId"]
                restarted=inspect()
                require(restarted["selected"]=="exterior" and restarted["visits"]==1 and not restarted["loading"],
                        f"Restart did not reset the project state: {restarted}")
                result["restart"]=restarted
                result["passed"]=True
            except Exception as error:
                result["issues"].append({"classification":"untriaged","error":str(error)})
                raise
            finally:
                (output/"result.json").write_text(json.dumps(result,indent=2)+"\n")
                if args.close_editor:
                    session.call("close_editor",{"delayMs":500})
                    wait_for("owned editor closed",lambda:get_status(session),lambda value:not value.get("editorAlive"),30)
    finally:
        print(f"Workflow archive: {output}",flush=True)

if __name__=="__main__":
    main()
