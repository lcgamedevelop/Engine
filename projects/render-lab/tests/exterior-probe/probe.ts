import { Debug, EnvironmentComponent, Light, Node, PostProcessComponent, Render, Scene } from "engine";

const phases = ["original-1", "shadows-off", "original-2", "ao-off", "original-3",
                "meshlets-off", "original-4", "geometry-hidden", "original-5"] as const;
const warmMs = 4000;
const measureMs = 8000;

// Original values come from the exact shipped, decoded Exterior scene. The bindings' optional
// defaults differ from these numbers, so send the original parameters on both edges.
export class ExteriorProbe {
    private phase = -1;
    private entered = 0;
    private begin = 0;
    private firstFrame = 0;
    private shadows = true;
    private ao = true;
    private sun!: Light;
    private post!: PostProcessComponent;
    private env!: EnvironmentComponent;
    private model!: Node;

    private log(event: string, details: object): void {
        Debug.Log("NORMAL_CASE " + JSON.stringify({event, mode:phases[this.phase] ?? null,
                  timeMs:Date.now(), ...details}));
    }

    update(scene: Scene): void {
        if (this.phase === phases.length) return;
        if (this.phase < 0) {
            const sun = scene.FindNode("Sun")?.GetComponent(Light);
            const post = scene.FindNode("Render Camera")?.GetComponent(PostProcessComponent);
            const env = scene.FindNode("Environment")?.GetComponent(EnvironmentComponent);
            const model = scene.FindNode("Bistro content");
            if (!sun || !post || !env?.meshletCullingEnabled || !model?.visibleInHierarchy)
                throw new Error("Exterior probe could not resolve active production components");
            this.sun = sun; this.post = post; this.env = env; this.model = model;
            this.log("setup", {scene:"exterior", camera:"street-overview", viewport:Render.GetViewportSize(),
                     msaa:Render.GetMsaaSamples(), vsync:Render.GetVSync(), warmMs, measureMs, phases});
            this.advance();
        }
        const now = Date.now();
        if (!this.begin && now - this.entered >= warmMs) {
            this.begin = now;
            this.firstFrame = Render.GetFrameNumber() ?? 0;
            this.log("begin", {frameStart:this.firstFrame, startMs:now});
        } else if (this.begin && now - this.begin >= measureMs) {
            this.log("end", {frameStart:this.firstFrame, frameEnd:Render.GetFrameNumber(), startMs:this.begin});
            this.advance();
        }
    }

    private advance(): void {
        ++this.phase;
        if (this.phase === phases.length) {
            this.log("complete", {restored:this.shadows && this.ao && this.env.meshletCullingEnabled &&
                                          this.model.visibleInHierarchy});
            return;
        }
        const mode = phases[this.phase];
        const shadows = mode !== "shadows-off", ao = mode !== "ao-off";
        const meshlets = mode !== "meshlets-off", visible = mode !== "geometry-hidden";
        if (this.shadows !== shadows && !this.sun.SetShadows(shadows,4096,0.001))
            throw new Error("Cannot switch directional shadows");
        if (this.ao !== ao && !this.post.SetAmbientOcclusion(ao,0.35,0.8,1.5,80,150))
            throw new Error("Cannot switch ambient occlusion");
        if (this.env.meshletCullingEnabled !== meshlets && !this.env.SetMeshletCulling(meshlets))
            throw new Error("Cannot switch meshlet culling");
        if (this.model.visible !== visible && !this.model.SetVisible(visible))
            throw new Error("Cannot switch Bistro visibility");
        if (this.env.meshletCullingEnabled !== meshlets || this.model.visibleInHierarchy !== visible)
            throw new Error("Cannot verify exterior state");
        this.shadows = shadows;
        this.ao = ao;
        this.entered = Date.now();
        this.begin = 0;
        this.log("warmup", {shadows, ao, meshlets, visible, sunActive:this.sun.active,
                 shadowResolution:4096, shadowBias:0.001, aoParams:[0.35,0.8,1.5,80,150]});
    }
}
