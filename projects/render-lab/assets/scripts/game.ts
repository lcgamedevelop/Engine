import { Camera, Debug, Gameplay, Node, ResourceHandle, Resources, Scene, SceneLoadRequest, Transform, UiComponent } from "engine";
import { LabController } from "./controllers/lab_controller.js";
import { LabCase, LabModel, SceneId, cases } from "./models/lab_model.js";

function instantiateCaseModel(scene: Scene | null, definition: LabCase): boolean {
    if (!scene) return false;
    return scene.InstantiateModel(definition.model, "Bistro content", definition.id === "exterior") !== null;
}

export default class RenderLab extends Gameplay {
    readonly model = new LabModel();
    scene: Scene | null = null;
    private request: SceneLoadRequest | null = null;
    private controller: LabController | null = null;
    private uiRoot: Node | null = null;
    private readonly resources: ResourceHandle[] = [];

    override OnInitialize(): boolean {
        for (const path of [cases[0].path,"ui/lab.rml",cases[0].model]) {
            const resource = Resources.Load(path);
            if (!resource) return false;
            this.resources.push(resource);
        }
        this.scene = Scene.Load(cases[0].path);
        if (!instantiateCaseModel(this.scene, cases[0])) return false;
        this.uiRoot = this.scene?.CreateNode("Persistent lab navigation") ?? null;
        const view = this.uiRoot?.AddComponent(UiComponent);
        if (!this.scene || !this.uiRoot?.SetPersistent(true) || !view?.SetDocument("ui/lab.rml")) return false;
        this.controller = new LabController(view,this.model);
        if (!this.controller.Bind() || !this.applyCamera(0)) return false;
        this.model.status = "Scene active / choose a scene or a fixed camera";
        if (!this.controller.Refresh()) return false;
        // Components retain their own dependencies after construction. Bootstrap
        // acquisitions must not pin the first scene and model across every later scene.
        for (const resource of this.resources.splice(0)) {
            if (!Resources.Release(resource)) return false;
        }
        return true;
    }

    override Update(): void {
        if (this.model.pending && !this.request) {
            const target = this.model.pending;
            this.model.pending = null;
            this.navigate(target);
        }
        if (this.request) {
            const status = this.request.GetStatus();
            if (!status || status.state === "failed" || status.state === "cancelled") {
                this.model.error = status?.error || "Scene request is unavailable";
                this.finishFailed();
            } else {
                this.model.loadState = status.state;
                this.model.status = `Preparing ${this.model.target}: ${status.state}`;
                if (status.state === "staged") {
                    const candidate = this.request.GetScene();
                    const definition = cases.find(item=>item.id===this.model.target)!;
                    if (!instantiateCaseModel(candidate, definition)) {
                        this.model.error = "Cannot instantiate the imported Bistro model";
                        this.finishFailed();
                    } else if (!this.request.Prepare()) {
                        this.model.error = "Cannot prepare the candidate scene";
                        this.finishFailed();
                    }
                } else if (status.state === "ready") {
                    if (!this.request.Activate()) {
                        this.model.error = "Cannot activate the prepared scene";
                        this.finishFailed();
                    }
                } else if (status.state === "active") {
                    this.scene = this.request.GetScene();
                    this.model.history.push({from:this.model.selected,to:this.model.target!,state:"active"});
                    this.model.selected = this.model.target!;
                    this.model.target = null;
                    this.request.Release();
                    this.request = null;
                    this.model.loading = false;
                    ++this.model.visits;
                    this.model.status = "Scene active / native preparation completed";
                    if (!this.applyCamera(0)) this.model.error = "Cannot select the first camera";
                }
            }
        }
        const camera = this.model.pendingCamera;
        this.model.pendingCamera = null;
        if (camera !== null && !this.model.loading && !this.applyCamera(camera))
            this.model.error = "Cannot apply the requested camera";
        if (this.controller && !this.controller.Refresh())
            throw new Error("Cannot refresh the lab navigation");
    }

    private navigate(target: SceneId): void {
        const item = cases.find(value=>value.id===target);
        if (!item) return;
        this.request = Scene.BeginLoad(item.path, [item.model]);
        this.model.loading = this.request !== null;
        this.model.target = this.request ? target : null;
        this.model.error = this.request ? "" : "Scene load was not accepted";
        this.model.loadState = this.request ? "loading" : "failed";
    }

    private finishFailed(): void {
        this.request?.Cancel();
        this.request?.Release();
        this.request = null;
        this.model.target = null;
        this.model.loading = false;
        this.model.loadState = "failed";
        Debug.LogError(this.model.error);
    }

    private applyCamera(value: number | "custom"): boolean {
        const transform = this.scene?.FindNode("Render Camera")?.GetComponent(Transform);
        const camera = this.scene?.FindNode("Render Camera")?.GetComponent(Camera);
        if (!transform || !camera) return false;
        if (value !== "custom") {
            const bookmark = this.model.current.cameras[value];
            if (!bookmark) return false;
            this.model.position = [...bookmark.position];
            this.model.rotation = [...bookmark.rotation];
            this.model.fov = bookmark.fov;
        }
        if (!transform.SetPosition(this.model.position[0],this.model.position[1],this.model.position[2]) ||
            !transform.SetRotation(this.model.rotation[0],this.model.rotation[1],this.model.rotation[2]) ||
            !camera.SetPerspective(this.model.fov,0.1,600)) return false;
        this.model.cameraIndex = value === "custom" ? -1 : value;
        ++this.model.cameraRevision;
        this.model.error = "";
        return this.controller?.SetCameraFields() ?? false;
    }

    Inspect() {
        return { selected:this.model.selected, loading:this.model.loading, loadState:this.model.loadState,
            target:this.model.target, error:this.model.error, visits:this.model.visits,
            sceneValid:this.scene?.IsValid() ?? false, content:this.model.current.content,
            camera:{index:this.model.cameraIndex,revision:this.model.cameraRevision,
                position:[...this.model.position],rotation:[...this.model.rotation],fov:this.model.fov},
            history:[...this.model.history] };
    }

    override OnShutdown(): void {
        this.request?.Cancel();
        this.request?.Release();
        this.request = null;
        this.controller?.Unbind();
        this.controller = null;
        this.uiRoot = null;
        this.scene = null;
        for (const resource of this.resources.splice(0)) Resources.Release(resource);
    }
}
