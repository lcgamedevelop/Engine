import { Camera, Debug, Gameplay, Material, MeshRenderer, Render, Resources, Scene, Transform } from "engine";
import { paths, position, target } from "./glass-case.js";

const stages = ["opaque-first", "authored-glass", "opaque-repeat"] as const;
const scenePath = "scenes/interior.scene";
const modelPath = "models/bistro/BistroInterior_Wine.fbx";
const measureMs = 12000;

function check(value: unknown, message: string): asserts value {
    if (!value) throw new Error(message);
}

export default class BistroGlass extends Gameplay {
    private glass: Material[] = [];
    private camera!: Transform;
    private stage = 0;
    private phase: "warmup" | "fixed" | "motion" | "finished" = "warmup";
    private start = 0;
    private startFrame = 0;
    private ticks = 0;

    private mark(event: string, values: object = {}): void {
        Debug.Log("MOVING_TRANSPARENCY " + JSON.stringify({
            event, mode:stages[this.stage] + "-" + this.phase, timeMs:Date.now(), ...values
        }));
    }

    override OnInitialize(): boolean {
        const sceneInput = Resources.Load(scenePath);
        const modelInput = Resources.Load(modelPath);
        check(sceneInput && modelInput, "Cannot load Bistro Interior resources");
        const scene = Scene.Load(scenePath);
        const model = scene?.InstantiateModel(modelPath, "Bistro content", false);
        const cameraNode = scene?.FindNode("Render Camera");
        const pose = cameraNode?.GetComponent(Transform);
        const camera = cameraNode?.GetComponent(Camera);
        check(model && camera && pose, "Cannot instantiate Bistro Interior or fixed camera");
        this.camera = pose;
        const [dx,dy,dz] = target.map((value,index) => value - position[index]);
        const pitch = Math.atan2(dy, Math.hypot(dx,dz)) * 180 / Math.PI;
        const yaw = Math.atan2(-dx,-dz) * 180 / Math.PI;
        check(pose.SetPosition(...position) && pose.SetRotation(pitch,yaw,0) &&
              camera.SetPerspective(60,0.1,600) && scene!.SetActiveCamera(camera), "Cannot fix camera");
        for (const [path,slot] of paths) {
            const material = model.FindChild(path)?.GetComponent(MeshRenderer)?.GetMaterial(slot);
            check(material && material.GetBlendMode() === "alpha_blend", "Unexpected authored glass slot " + path);
            this.glass.push(material);
        }
        check(this.glass.length === 573, "Incomplete authored glass selection");
        check(Resources.Release(modelInput) && Resources.Release(sceneInput), "Cannot release bootstrap references");
        this.mark("setup", {slots:this.glass.length, originalBlend:"alpha_blend", viewport:Render.GetViewportSize(),
                  msaa:Render.GetMsaaSamples(),vsync:Render.GetVSync(),position,target,measureMs});
        this.configure(false);
        return true;
    }

    private configure(authored: boolean): void {
        const blend = authored ? "alpha_blend" : "opaque";
        let matched = 0;
        for (const mat of this.glass) {
            check(mat.SetBlendMode(blend), "Cannot update glass blend mode");
            if (mat.GetBlendMode() === blend) ++matched;
        }
        check(matched === this.glass.length, "Applied glass slots did not match");
        // Authored baseColor RGBA, all textures, material overrides, lights and postprocessing
        // remain loaded from the original resources. Only the draw blend mode changes.
        this.mark("applied", {matched,blend});
    }

    private begin(phase: "fixed" | "motion", now: number, frame: number): void {
        this.phase = phase;
        this.start = now;
        this.startFrame = frame;
        this.ticks = 0;
        this.mark("begin", {frameStart:frame,position:this.camera.GetWorldPosition()});
    }

    override Update(): void {
        if (this.phase === "finished") return;
        const now = Date.now();
        const frame = Render.GetFrameNumber();
        check(frame !== null, "Missing submitted-frame counter");
        if (this.start === 0) {
            this.start = now; this.startFrame = frame;
            this.mark("warmup", {frameStart:frame}); return;
        }
        if (this.phase === "warmup") {
            if (now - this.start >= 4000 && frame - this.startFrame >= 24) this.begin("fixed",now,frame);
            return;
        }
        ++this.ticks;
        const elapsed = now - this.start;
        if (elapsed < measureMs) {
            if (this.phase === "motion") {
                // Two identical left/right camera sweeps per measured window.
                check(this.camera.SetPosition(position[0] + 0.3 * Math.sin(elapsed * Math.PI / 3000),
                      position[1],position[2]), "Cannot update camera path");
            }
            return;
        }
        this.mark("end", {startMs:this.start,frameStart:this.startFrame,frameEnd:frame,updates:this.ticks});
        check(this.camera.SetPosition(...position), "Cannot restore fixed camera");
        if (this.phase === "fixed") { this.begin("motion",now,frame); return; }
        if (this.stage + 1 === stages.length) {
            this.phase = "finished";
            this.configure(true);
            this.mark("complete", {restored:this.glass.length});
            return;
        }
        ++this.stage;
        this.phase = "warmup"; this.start = 0;
        this.configure(this.stage === 1);
    }
}
