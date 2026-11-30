export type SceneId = "exterior" | "interior";
export type Vector3 = readonly [number, number, number];
export interface Bookmark {
    id: string;
    title: string;
    position: Vector3;
    rotation: Vector3;
    fov: number;
    techniques: readonly string[];
}
export interface LabCase {
    id: SceneId;
    title: string;
    path: string;
    model: string;
    content: string;
    cameras: readonly Bookmark[];
}
export const cases: readonly LabCase[] = [
    {
        "id": "exterior",
        "title": "Bistro Exterior",
        "path": "scenes/exterior.scene",
        "model": "models/bistro/BistroExterior.fbx",
        "content": "Original Bistro / PBR textures / alpha cutout / HDR environment",
        "cameras": [
            {
                "id": "street-overview",
                "title": "District overview",
                "position": [
                    125,
                    95,
                    125
                ],
                "rotation": [
                    -28.617681555342486,
                    41.18592516570965,
                    0
                ],
                "fov": 55,
                "techniques": [
                    "Geometry",
                    "CSM",
                    "Frustum"
                ]
            },
            {
                "id": "street-level",
                "title": "Courtyard view",
                "position": [
                    -7,
                    13,
                    -8
                ],
                "rotation": [
                    -26.73863287072519,
                    -130.91438322002512,
                    0
                ],
                "fov": 55,
                "techniques": [
                    "PBR",
                    "MSAA",
                    "Texture filtering"
                ]
            },
            {
                "id": "street-reverse",
                "title": "Reverse overview",
                "position": [
                    -105,
                    80,
                    -130
                ],
                "rotation": [
                    -22.580727609918416,
                    -136.12330271407544,
                    0
                ],
                "fov": 55,
                "techniques": [
                    "VSM",
                    "SSR",
                    "LOD"
                ]
            }
        ]
    },
    {
        "id": "interior",
        "title": "Bistro Interior",
        "path": "scenes/interior.scene",
        "model": "models/bistro/BistroInterior_Wine.fbx",
        "content": "Original Bistro / PBR textures / warm lighting / raster glass",
        "cameras": [
            {
                "id": "room-entry",
                "title": "Restaurant overview",
                "position": [
                    10,
                    3.5,
                    5
                ],
                "rotation": [
                    -7.307989590175903,
                    4.085616779974877,
                    0
                ],
                "fov": 55,
                "techniques": [
                    "GI",
                    "IBL",
                    "Local shadows"
                ]
            },
            {
                "id": "bar-detail",
                "title": "Bar detail",
                "position": [
                    15,
                    3.2,
                    -9
                ],
                "rotation": [
                    -11.90691192131115,
                    97.1250163489018,
                    0
                ],
                "fov": 55,
                "techniques": [
                    "Glass",
                    "SSR",
                    "AO"
                ]
            },
            {
                "id": "room-reverse",
                "title": "Room reverse",
                "position": [
                    6,
                    3.5,
                    -15
                ],
                "rotation": [
                    -7.209120586689089,
                    -161.565051177078,
                    0
                ],
                "fov": 55,
                "techniques": [
                    "SH9",
                    "Transparency",
                    "Forward+"
                ]
            }
        ]
    }
];

export class LabModel {
    selected: SceneId = "exterior";
    pending: SceneId | null = null;
    target: SceneId | null = null;
    loading = false;
    loadState = "active";
    status = "Ready";
    error = "";
    visits = 1;
    cameraIndex = 0;
    cameraRevision = 0;
    position: number[] = [25,20,32];
    rotation: number[] = [-27,38,0];
    fov = 55;
    pendingCamera: number | "custom" | null = null;
    readonly history: {from: SceneId; to: SceneId; state: string}[] = [];
    get current(): LabCase { return cases.find(item => item.id === this.selected)!; }
}
