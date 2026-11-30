import { Camera, Debug, MeshRenderer, Render, Scene, SceneLoadRequest, Transform } from "engine";
import { targets } from "./material-targets.js";

const modes = ["original", "magenta", "restored"] as const;
const model = "models/bistro/BistroExterior.fbx";
const sentinel = "builtin://materials/default-unlit";

export class ExteriorProbe {
    private mode = 0;
    private request: SceneLoadRequest | null = null;
    private stage = "load";
    private submission = 0n;
    private entered = 0;
    private firstFrame = 0;

    // The test wrapper invokes this after the original exterior HUD has initialized.
    update(_current: Scene): void {
        if (this.mode === modes.length) return;
        const event = (kind: string, details: object = {}): void =>
            Debug.Log("MATERIAL_CONTROL " + JSON.stringify({event:kind, mode:modes[this.mode],
                      timeMs:Date.now(), submission:this.submission.toString(), ...details}));
        if (this.stage === "load") {
            this.request = Scene.BeginLoad("scenes/exterior.scene", [model, sentinel]);
            if (!this.request) throw new Error("Cannot stage exterior");
            this.stage = "prepare";
        }
        const request = this.request;
        const state = request?.GetStatus();
        if (!request || !state || state.state === "failed" || state.state === "cancelled")
            throw new Error("Exterior candidate failed: " + state?.error);
        if (this.stage === "prepare" && state.state === "staged") {
            const scene = request.GetScene();
            const root = scene?.InstantiateModel(model,"Bistro content",true);
            const cameraNode = scene?.FindNode("Render Camera");
            const transform = cameraNode?.GetComponent(Transform);
            const camera = cameraNode?.GetComponent(Camera);
            if (!root || !transform?.SetPosition(125,95,125) ||
                !transform.SetRotation(-28.617681555342486,41.18592516570965,0) ||
                !camera?.SetPerspective(55,0.1,600)) throw new Error("Cannot stage district camera or model");
            let slots=0;
            for (const [path,count] of targets) {
                const mesh=root.FindChild(path)?.GetComponent(MeshRenderer);
                if (!mesh || mesh.materialCount !== count) throw new Error("Staged material count differs: "+path);
                for (let i=0;i<count;++i) {
                    const mat=mesh.GetMaterial(i);
                    if (!mat) throw new Error("Missing authored material: "+path);
                    if (modes[this.mode]==="magenta") {
                        const blend=mat.GetBlendMode(), cull=mat.GetCullMode();
                        if (!blend || !cull || !mat.SetType(sentinel) || !mat.SetBlendMode(blend) ||
                            !mat.SetCullMode(cull) || !mat.SetV4("baseColor",1,0,1,1))
                            throw new Error("Failed to author staged sentinel: "+path);
                    }
                    ++slots;
                }
            }
            if (slots !== 1591 || !request.Prepare()) throw new Error("Cannot freeze staged materials");
            this.stage="activate";
            event("prepared",{slots,sceneId:state.sceneId});
        } else if (this.stage==="activate" && state.state==="ready") {
            if (!request.Activate()) throw new Error("Cannot publish prepared exterior");
            this.stage="submission";
        } else if (this.stage==="submission" && state.state==="active") {
            const id=BigInt(state.firstSceneSubmissionId);
            if (id<=this.submission) throw new Error("Missing new native scene submission");
            this.submission=id;
            this.entered=Date.now();
            this.firstFrame=Render.GetFrameNumber()??0;
            this.stage="warmup";
            event("warmup",{sceneId:state.sceneId});
        } else if (this.stage==="warmup" && Date.now()-this.entered>=4000 &&
                   (Render.GetFrameNumber()??0)-this.firstFrame>=3) {
            this.entered=Date.now();
            this.firstFrame=Render.GetFrameNumber()??0;
            this.stage="sample";
            event("begin",{frame:this.firstFrame});
        } else if (this.stage==="sample" && Date.now()-this.entered>=8000) {
            event("end",{frame:Render.GetFrameNumber(),startMs:this.entered});
            if (!request.Release()) throw new Error("Cannot release completed request");
            this.request=null;
            ++this.mode;
            this.stage="load";
        }
    }
}
