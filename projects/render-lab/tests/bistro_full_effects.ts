import {
    Light, MeshRenderer, PlanarReflectionComponent, Resources, Time, Transform,
    type Node, type Scene,
} from "engine";

const prefix = "Performance fixture / ";
const names = ["RVT pavement", "Water mirror", "Point light", "Sphere A", "Sphere B"];

interface ProfileGameplay {
    scene: Scene | null;
    Update(): void;
    profileMotion?: { update: () => void; restore: () => boolean };
}

function accepted(value: unknown, description: string): asserts value {
    if (!value) throw new Error(`Cannot ${description}`);
}

function clear(scene: Scene) {
    for (const name of names) {
        const node = scene.FindNode(prefix + name);
        if (node) accepted(node.Destroy(), `remove the ${name} fixture`);
    }
}

function geometry(scene: Scene, name: string, meshPath: string, materialPath: string,
                  position: [number, number, number], scale: [number, number, number]): Node {
    const node = scene.CreateNode(prefix + name);
    accepted(node, `create ${name}`);
    const transform = node.GetComponent(Transform);
    const renderer = node.AddComponent(MeshRenderer);
    accepted(transform?.SetPosition(...position) && transform.SetScale(...scale),
             `place ${name}`);
    accepted(renderer?.SetMesh(meshPath) && renderer.material.SetType(materialPath),
             `bind ${name} mesh and material`);
    return node;
}

function stopMotion(gameplay: ProfileGameplay) {
    const motion = gameplay.profileMotion;
    if (motion) {
        gameplay.Update = motion.update;
        delete gameplay.profileMotion;
        accepted(motion.restore(), "restore the camera position");
    }
}

export default function(args: { operation: string; pointShadows?: boolean }, gameplay: ProfileGameplay) {
    const scene = gameplay.scene;
    accepted(scene, "find the active Bistro scene");
    accepted(scene.IsValid(), "access the active Bistro scene");
    if (args.operation === "start_motion") {
        stopMotion(gameplay);
        const transform = scene.FindNode("Render Camera")?.GetComponent(Transform);
        accepted(transform, "find the active camera transform");
        const position = transform.GetWorldPosition();
        accepted(position, "read the active camera position");
        const update = gameplay.Update;
        const initial = [position.x, position.y, position.z] as const;
        let seconds = 0;
        gameplay.profileMotion = { update, restore: () => transform.SetPosition(...initial) };
        gameplay.Update = function() {
            update.call(gameplay);
            seconds += Time.deltaTime;
            accepted(transform.SetPosition(initial[0] + 0.6 * Math.sin(seconds), initial[1],
                                           initial[2] + 0.4 * Math.sin(seconds * 0.75)),
                     "move the active camera");
        };
        return { started: true };
    }
    if (args.operation === "stop_motion") {
        stopMotion(gameplay);
        return { stopped: true };
    }
    if (args.operation === "cleanup") {
        stopMotion(gameplay);
        clear(scene);
        return { removed: true };
    }
    if (args.operation !== "setup") throw new Error("Unsupported profile fixture operation");
    clear(scene);
    const pointShadows = args.pointShadows ?? true;
    const cube = "meshes/cube.mesh";
    const sphere = "meshes/suite-sphere.mesh";
    const grey = "materials/suite/grey.material";
    const water = "materials/suite/water.material";
    const handles = [];
    try {
        for (const path of [cube, sphere, grey, water]) {
            const handle = Resources.Load(path);
            accepted(handle, `acquire ${path}`);
            handles.push(handle);
        }
        const pavement = geometry(scene, names[0], cube, grey, [-10, 0.2, -4.2], [2.4, 0.08, 1.8]);
        accepted(pavement.GetComponent(MeshRenderer)?.SetRvtRole(3), "enable pavement RVT");

        const mirror = geometry(scene, names[1], cube, water, [-9.1, 0.31, -0.45], [2.2, 0.045, 1.35]);
        accepted(mirror.AddComponent(PlanarReflectionComponent)?.SetSettings(0.5, 0.02),
                 "enable planar reflection for water");

        const light = scene.CreateNode(prefix + names[2]);
        accepted(light, "create a shadowed local light");
        accepted(light.GetComponent(Transform)?.SetPosition(-8.6, 3.2, -1.8), "place the local light");
        const point = light.AddComponent(Light);
        accepted(point?.SetPoint(12) && point.SetColor(0.92, 0.79, 0.64) &&
                 point.SetIntensity(22) && point.SetShadows(pointShadows, 512), "configure the local light");

        for (const [index, name] of names.slice(3).entries()) {
            const node = geometry(scene, name, sphere, grey,
                                  [-10.5 + index * 1.8, 0.65, -3.8], [0.5, 0.5, 0.5]);
            const renderer = node.GetComponent(MeshRenderer);
            accepted(renderer?.SetStaticLod(true) && renderer.SetStaticInstancing(true),
                     `enable LOD and instancing for ${name}`);
        }
    } catch (error) {
        clear(scene);
        throw error;
    } finally {
        for (const handle of handles) accepted(Resources.Release(handle), "release a fixture resource");
    }
    return { pavement: true, planarWater: true, localShadow: pointShadows, lodInstances: 2 };
}
