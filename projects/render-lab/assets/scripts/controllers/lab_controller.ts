import { UiController } from "engine";
import { LabModel, cases } from "../models/lab_model.js";

export class LabController extends UiController<LabModel> {
    protected override OnBind(): boolean {
        for (const item of cases) {
            const button = this.view.FindElement(`scene-${item.id}`);
            if (!button || !this.Listen(button,"click",()=> {
                if (!this.model.loading && this.model.selected !== item.id) {
                    this.model.pending = item.id;
                    this.model.error = "";
                }
            })) return false;
        }
        for (let index=0; index<3; ++index) {
            const button = this.view.FindElement(`camera-${index}`);
            if (!button || !this.Listen(button,"click",()=> {
                if (!this.model.loading) this.model.pendingCamera = index;
            })) return false;
        }
        const apply = this.view.FindElement("apply-camera");
        return !!apply && this.Listen(apply,"click",()=> {
            const fields = ["x","y","z","pitch","yaw","roll","fov"];
            const values = fields.map(name => {
                const text = this.view.FindElement(`camera-${name}`)?.value ?? "";
                return text.trim() ? Number(text) : Number.NaN;
            });
            if (!values.every(Number.isFinite) || values[6] < 1 || values[6] > 170) {
                this.model.error = "Camera values must be finite; FOV must be 1 to 170 degrees.";
                this.Refresh();
                return;
            }
            this.model.position = values.slice(0,3);
            this.model.rotation = values.slice(3,6);
            this.model.fov = values[6];
            this.model.pendingCamera = "custom";
        });
    }

    SetCameraFields(): boolean {
        const values = [...this.model.position,...this.model.rotation,this.model.fov];
        return ["x","y","z","pitch","yaw","roll","fov"].every((name,index)=>
            this.view.FindElement(`camera-${name}`)?.SetValue(values[index].toFixed(2)) === true);
    }

    protected override OnRefresh(): boolean {
        const current = this.model.current;
        const title = this.view.FindElement("scene-title");
        const status = this.view.FindElement("scene-status");
        const content = this.view.FindElement("content-source");
        if (!title?.SetText(current.title) || !content?.SetText(current.content) ||
            !status?.SetText(this.model.error || this.model.status)) return false;
        for (const item of cases) {
            const button = this.view.FindElement(`scene-${item.id}`);
            if (!button?.SetEnabled(!this.model.loading) || !button.SetClass("active", item.id === this.model.selected)) return false;
        }
        for (let index=0; index<3; ++index) {
            const button = this.view.FindElement(`camera-${index}`);
            if (!button?.SetText(current.cameras[index].title) || !button.SetEnabled(!this.model.loading) ||
                !button.SetClass("active",this.model.cameraIndex===index)) return false;
        }
        return this.view.FindElement("apply-camera")?.SetEnabled(!this.model.loading) === true;
    }
}
