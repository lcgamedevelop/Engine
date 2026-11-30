# 视图提交、剔除与静态实例化

[渲染使用说明](../rendering.md#上游渲染能力与统一控制) · [现行渲染类图](render-system.md) · [统一功能接口](render-feature-controls.md)

状态：最小契约已获用户评审并接入实现。真实构建、像素和提交计数的验收结果集中在[测试文档](../../testing.md)。

主视图的不透明批次在收集后准备一次，深度、材质表面和不透明颜色共用分组、间接命令及可用的有序跨网格索引区间。各通道使用自己的覆盖和输出状态。 [Meshlet 剔除与索引合并](meshlet-culling.md)

透明子网格首次进入可见列表时，按基础级别的实际索引范围计算局部包围盒中心，并随几何对象缓存。每次收集视图都用当前物体与相机变换更新深度，按从远到近的顺序混合。几何替换或释放时一并丢弃缓存。

**2026-11-08：** [提交管线优化设计](#提交管线优化设计)已按确认契约实现，[对比测试记录](../../testing.md#渲染性能基线)集中维护实际结果。Shader / PSO 预热不在本批范围。

不增加 VisibilitySystem、BatchManager 或独立渲染框架。复用现有 GPU 拥有者、ECS 查询、正式 Shader/Mesh 资源及上游 bgfx/bx。

```mermaid
classDiagram
    direction TB
    class RenderSystem
    class SceneGpuResources
    class SceneDrawView {
        <<struct>>
        +id ViewId
        +renderer RenderSystem*
        +world float*
        +view float*
        +projection float*
        +lod_observer uint64_t[2]
    }
    class GpuMesh
    class GpuGeometry
    class GpuProgram
    class ShaderData {
        <<schema>>
        +instanced_vertex_code bytes
    }
    class RenderViewStats {
        <<struct>>
        +frame_number uint32_t
        +view_id uint16_t
        +candidate_meshes uint32_t
        +culled_meshes uint32_t
        +visible_meshes uint32_t
        +draw_calls uint32_t
        +direct_instance_batches uint32_t
        +direct_instances uint32_t
        +direct_triangles uint64_t
    }
    class BgfxUniformFreq["bgfx::UniformFreq"]
    class BxBounds["bx bounds"]
    RenderSystem *-- SceneGpuResources : owns
    SceneGpuResources *-- GpuMesh : owns
    SceneGpuResources *-- GpuProgram : owns
    GpuMesh o-- GpuGeometry : shares immutable geometry
    SceneGpuResources ..> SceneDrawView : borrows during draw
    SceneGpuResources ..> RenderViewStats : publishes frame snapshot
    SceneGpuResources ..> BgfxUniformFreq : Frame and View setters
    SceneGpuResources ..> BxBounds : frustum plane extraction
    GpuProgram ..> ShaderData : copies compiled variants
```

SceneGpuResources、GpuMesh、GpuGeometry 与 GpuProgram 的方法只在[渲染主图](render-system.md)维护，本页引用其职责关系。RenderViewStats 为普通值快照，不拥有 GPU、场景或组件；RenderSystem 的按值查询契约统一在功能控制图定义。

## 自动视锥剔除

- Camera::mesh_visible() 保留原有“手动隐藏名单”语义。自动剔除在场景提交阶段按实际 SceneDrawView 执行，不往 Camera 写可见列表。
- 使用固定 bx 的 buildFrustumPlanes，从实际 view/projection 和设备 homogeneousDepth 提取裁剪平面；覆盖透视、正交、偏心和反射斜近裁面。
- 几何边界使用 GpuMesh 已有 minimum/maximum；蒙皮采用现有 skinning_bounds，变形采用已更新的边界。世界边界转换必须保守支持负缩放、非均匀缩放和父子仿射变换。
- 边界不确定或数值退化时保守保留，不把视锥测试失败当作“不可见”。近面穿越、相机位于包围盒内部、裁剪平面相切均不得误删。
- 主视图、反射视图和每个捕获视图分别剔除；不能用主相机可见集剔掉阴影投射物或反射物。
- 深度/表面/颜色通道使用同一观察者矩阵作保守裁剪。此阶段不增加遮挡剔除、Hi-Z 可见性系统或 GPU 间接提交。

## Frame / View uniform

采用 [bgfx API 167 的正式 UniformFreq](https://github.com/bkaradzic/bgfx/blob/b2513038f4b753ebeced40821c193978daa0492f/include/bgfx/bgfx.h)，不建立自己的 UBO 管理框架。

| 频率 | 参数归属 |
| --- | --- |
| Frame | 仅同一 GPU 帧、所有视图真正相同的数据，例如分离后的时间参数 |
| View | 相机、viewport、雾、环境、IBL 参数、该视图的阴影/集群参数、捕获模式 |
| Draw | 模型/法线变换、材质、当前物体平面反射投影、逐物体贴图有效性、Lightmap/Probe 绑定 |

频率在 createUniform 时确定，同名 uniform 必须统一来源与频率；创建共享 handles 必须早于 Shader 反射并核对上游同名复用规则。不能保留另一处默认 Draw 创建同名 View handle。

每个 view 首次提交前使用 setViewUniform；Frame 参数每帧使用已安装 API 167 的 setFrameUniform。共同参数不能在每物体循环重复上传。材质与模型参数继续每 draw 绑定。

主视图的深度、表面和颜色是不同 bgfx view，均须建立各自值；反射及编辑器烘焙不得继承主视图值。仅在一次实际 GPU 帧内复用公共时间，不能在多个 draw_meshes 调用分别取时钟导致颜色/表面不同步。

这是后端参数频率契约升级，不作为可切换的画质效果；MCP 查询报告实际频率路径，不暴露无实现的布尔开关。

## 静态实例化

- 参照 [05-instancing](https://github.com/bkaradzic/bgfx/tree/b2513038f4b753ebeced40821c193978daa0492f/examples/05-instancing) 的 InstanceDataBuffer、能力检测和不足时回退；保留现有逐 draw 路径。
- ShaderData schema 追加可选 instanced_vertex_code；原 vertex_code、fragment_code 和 surface_fragment_code 不变。实例顶点变体与对应原变体输出相同 varying，复用原颜色/表面片元。未声明变体的项目 Shader 自动逐 draw，不按资源名字猜测能力。
- 正式 .shader 描述提供可选实例顶点源，经同一 shaderc、工具指纹、GUID 和缓存管线编译。引擎内置 PBR 提供标准变体；其他 Shader 可沿同一契约扩展。
- 批次须相同几何资源版本、所选 LOD/子网格索引区间、完整材质有效值与纹理、管线状态、兼容的 Lightmap 绑定/变换或实际 Probe SH 系数；相同材质路径不足以证明可合批。
- InstanceDataBuffer 保存每实例真实模型矩阵及法线变换。负行列式的剔面状态必须分批，不能直接把不同镜像方向混在一起；非均匀缩放仍保持标准 PBR 法线正确。
- 实例化覆盖不透明静态网格和内置阴影；蒙皮/变形、透明、捕获保持普通提交路径。主视图深度/表面/颜色必须选同一实例顶点语义，不能只优化颜色而使深度不一致。
- 逐帧瞬态缓冲不足时分块或将剩余对象逐 draw，不丢对象。支持查询同时考虑设备能力、Shader 变体与当前对象兼容性。
- 调试线框路径不兼容实例变体时仅该诊断视图回退，不能修改正式材质或篡改提交统计。将对应 MeshRenderer 的 `static_instancing_enabled` 设为 false 恢复该对象的逐 draw 提交。

## 提交统计和基准

RenderViewStats 每帧清零并按 view_id 发布；frame_number 为该快照对应的实际 bgfx 提交帧号，不表示 GPU 已完成。候选/可见/剔除数是每观察者 MeshRenderer 数，draw_calls 是该 view 的 CPU 提交调用数，含间接范围，direct_instances 为普通提交中累计的实例数，direct_triangles 按真实选层和普通实例数量累计。间接范围、候选上限及独立 GPU 快照见 [Meshlet 统计](meshlet-culling.md#观察错误与异步统计)。多通道合计不等于独立对象数，UI、扩展和上游总 draw 不混入这些字段。

查询与 MCP 给出采样提交帧，并明确不代表 GPU 完成；不将 CPU 墙钟帧间隔当作 GPU 工作时间。既有 bgfx/Tracy 的 CPU/GPU 数值另标来源、单位与有效性。

基准在公开 showcase 增加独立 TS 功能用例，通过现有项目脚本 MCP 调用；不把基准场景、对象数量、自动驾驶或计时业务放入渲染核心。保持相同相机、分辨率和资源，固定对象数量、预热后采样，每次只改变对应 Camera 或 MeshRenderer 的一项运行属性；诊断另由 MCP 临时控制。关闭 VSync 或调整呈现策略必须明确记录，不能自适应减少对象制造改善。

LOD 滞回使用稳定相机与反射组件身份区分观察者；临时 view id 复用会重置相应选择，相机连续移动则保留滞回。对象/组件回收时同时清理选择历史。

必测：视锥边界和变换、逐视图隔离、手动隐藏不变、实例与逐 draw 像素一致、材质覆盖/光照不兼容不合批、缓冲耗尽回退以及切场景/停机释放。

## 提交管线优化设计

**状态：2026-11-08 已按确认设计实现，Windows / DirectX 12 定向验收完成。** 目标是减少实际绘制链路的重复收集、材质解析和提交开销。已先扩展现有测试保存优化前二进制，再按本节阶段实现和比较；结果与未采集项目见[测试记录](../../testing.md#渲染性能基线)。资源加载速度、世界更新、脚本和动画只作为输入条件，不扩大为这些模块的优化。

### 优化前问题与实现范围

| 优化前实现 | 当前实现 | 保持的行为 |
| --- | --- | --- |
| [draw_meshes](../../../src/engine/runtime/render/scene_draw.cpp) 每次调用查询 MeshRenderer、读取变换和材质；[draw_scene](../../../src/engine/runtime/render/render_scene.cpp) 对主视图的深度、表面、颜色、透明分别调用 | 每次 render 收集一次公共数据（见 [scene_collect.cpp](../../../src/engine/runtime/render/scene_collect.cpp)）；同一观察视图只建立一次可见项与 LOD 选择 | 反射、阴影、捕获有独立可见集；透明保持子网格深度顺序 |
| sample_probe 为每个绘制项重建探针查询并重复求烘焙变换逆矩阵 | 帧内收集启用探针及逆矩阵、边界和体积；所有物体复用这些只读数据 | 最小有效体积优先、同体积按稳定节点身份选择、无效探针权重处理不变 |
| append_material_key 每个 Pass 重读具名参数、拼接字符串；GpuProgram 再次解析材质绑定 | 在现有脏节点准备流程解析材质绑定；使用结构化批次键 | 按 Shader 声明的有效值与实际资源版本匹配，不按材质路径猜测等价 |
| 主通道已有静态实例化，[ShadowPass](../../../src/engine/runtime/render/passes/shadow_pass.cpp) 逐投射物提交 | 统一静态实例的分批与不足时逐 draw 处理，扩展到阴影 | 对象显式启用实例化、alpha 裁切、镜像剔面、投影开关及设备能力限制保持 |
| Pass 各自拥有目标，部分 prepare 在绘制中调用 | 在现有准备入口根据实际视图尺寸与已启用效果准备目标；描述不变时复用 | 开关默认值、效果计算、bgfx 视图顺序与 GPU 资源拥有者不变 |

本批扩展 `SceneGpuResources`、`GpuMesh`、`GpuProgram`、`ShadowPass`，新增的组织数据均为渲染私有普通 struct。不增加 System、Manager、渲染后端、资源加载入口或业务设置。公开 `prepare_scope / render / release_scene` 及脚本 API 保持；改变的私有方法签名只在[渲染主图契约](render-system.md#提交管线私有契约)定义。

### 数据分层与所有权

```mermaid
classDiagram
    direction TB
    class RenderSystem
    class WorldSystem
    class ComponentStorage
    class NodeRuntime
    class WorldTransform
    class MeshRendererRuntime
    class CameraRuntime
    class SceneGpuResources
    class RenderPreparation
    class GpuMesh
    class GpuGeometry
    class GpuProgram
    class GpuTexture
    class ResourceHandle
    class Material
    class ShaderDataT
    class MaterialBinding {
        <<private struct>>
        +slot_identity uint64_t
        +content_hash size_t
        +pbr_opaque bool
    }
    class RenderFrameData {
        <<private struct>>
        +world_epoch uint64_t
    }
    class ViewDrawList {
        <<private struct>>
        +observer uint64_t[2]
    }
    class DrawBatchKey {
        <<private struct>>
        +program uint16_t
        +binding size_t
        +geometry uintptr_t
        +first uint32_t
        +count uint32_t
        +state uint64_t
    }
    class DrawBatch {
        <<private struct>>
        +items vector~size_t~
        +cursor size_t
    }
    class MeshletDrawRange
    class PassTargets
    class SceneDrawView
    class ShadowPass
    class RenderViewStats
    RenderSystem --> WorldSystem : 借用唯一场景状态
    RenderSystem *-- SceneGpuResources : 既有拥有者
    RenderSystem *-- RenderPreparation : 既有脏节点及资源准备
    SceneGpuResources *-- RenderFrameData : 工作数组拥有者
    SceneGpuResources *-- ViewDrawList : 主视图及各独立观察者列表
    SceneGpuResources ..> ComponentStorage : 读取已发布网格Data及身份
    SceneGpuResources ..> NodeRuntime : 读取有效激活与可见性
    SceneGpuResources ..> WorldTransform : 借用安全点世界矩阵
    SceneGpuResources ..> MeshRendererRuntime : 稳定阶段借用资源与姿态
    SceneGpuResources ..> CameraRuntime : 视图内借用隐藏名单
    RenderPreparation ..> SceneGpuResources : 按脏节点更新绑定
    SceneGpuResources *-- GpuMesh
    SceneGpuResources *-- GpuProgram
    SceneGpuResources *-- GpuTexture
    SceneGpuResources *-- PassTargets
    PassTargets *-- ShadowPass
    GpuMesh o-- GpuGeometry : 已有共享几何
    GpuMesh *-- MaterialBinding : 每材质槽的派生绑定
    GpuProgram ..> Material : 准备绑定时读取
    GpuProgram ..> MaterialBinding : 填写及提交时借用
    MaterialBinding ..> GpuProgram : 借用当前版本及uniform布局
    GpuProgram ..> ShaderDataT : 版本由所属GPU资源保活
    MaterialBinding ..> GpuTexture : 借用已就绪纹理身份
    MaterialBinding ..> ResourceHandle : 复制阴影裁切纹理的获取身份
    RenderFrameData ..> GpuMesh : 当前稳定阶段借用
    RenderFrameData ..> MaterialBinding : 当前稳定阶段借用
    ViewDrawList --> RenderFrameData : 本次视图期间借用
    ViewDrawList ..> SceneDrawView : 按实际观察者构建
    DrawBatch *-- DrawBatchKey
    DrawBatch *-- MeshletDrawRange : 三个主通道消费的间接区间
    DrawBatch ..> ViewDrawList : 索引本视图绘制项
    SceneGpuResources ..> DrawBatch : 按Pass生成及提交
    ShadowPass ..> RenderFrameData : 使用共同投射物输入
    ShadowPass ..> DrawBatch : 每级联或灯面独立选择与分批
    SceneGpuResources ..> RenderViewStats : 既有统计快照
```

新增 struct 均归 `engine::render_detail`；SceneGpuResources 仍为 RenderSystem 的私有嵌套类型，其他既有类只作跨图引用。以上字段标注身份与索引，不表示可以只凭这些字段合批。完整数据与相等规则如下：

ComponentStorage、NodeRuntime 与 WorldTransform 引用[场景 ECS 列](ecs-scene.md#3-真实数据按具体类型存储)；MeshRendererRuntime、CameraRuntime 为既有组件内部列，不在本图重复定义字段，也不向业务公开。

| 数据 | 保存内容 | 有效期 |
| --- | --- | --- |
| MaterialBinding | 槽实例身份、Shader 资源版本、按声明布局打包的数值、采样器和纹理身份、CullMode/BlendMode；标准阴影所用 alpha/UV 数据从同一具名参数解析 | 由 GpuMesh 拥有，随槽或依赖变化重建；不拥有场景材质、不自行加载或增加第二套引用计数 |
| RenderFrameData | 已发布网格的身份、模型/法线矩阵、更新后的边界、几何与材质绑定借用；灯、探针及其变换的只读记录 | 一次 render 的稳定结构阶段；退出即失效，工作数组容量可以复用 |
| ViewDrawList | 帧数据索引、视图可见性、实际 LOD/子网格范围、透明子网格深度、捕获筛选结果；保存值，不复制完整材质或几何 | 同一观察视图的深度/表面/颜色/透明使用；观察者或矩阵不同则独立构建 |
| DrawBatchKey | 实际 Program/顶点语义、几何版本与索引区间、LOD、完整有效状态、规范化材质绑定编号、Lightmap/Probe 或当前 Pass 实际使用的照明绑定 | 当前 Pass 内比较，不能把主颜色的键直接用于阴影 |
| DrawBatch | 完整键、有序绘制项索引及可用的 MeshletDrawRange。瞬态容量不足时按游标分块 | 主视图三通道复用同一组值。反射、透明、捕获及阴影根据各自的视图与覆盖准备批次 |

`MaterialBinding` 的数值按 GpuProgram 的 uniform 布局保存为 `std::vector<std::array<float, 4>>`，采样器按同一声明顺序保存来源、真实纹理身份和标志；GpuUniform 继续只拥有声明与句柄，删除其旧 `values` 临时字段，避免再维护一份材质数值。标准阴影的 alpha/UV 绑定在同次解析中生成。

`GpuProgram` 拥有随引擎目标预编译的内置不透明 PBR 颜色程序及对应实例程序。在准备材质绑定时，用完整有效参数判断是否为不透明混合、金属度／粗糙度模型、普通 UV 采样。匹配时在主相机和镜像相机的不透明颜色通道使用特化程序。该程序编入普通 UV 采样，烘焙标志恒为零。材质求值与环境光使用绑定已确认的光照模式。直接光沿用通用代码的材质条件与计算顺序。材质修改后随原槽重建流程重新选择。[Filament 的材质常量与变体](https://github.com/google/filament/blob/414602be0e255ac0045d684d7dd5299d760d0de5/docs/Materials.md.html#general-constants) · [Apple 的 Shader 常量特化说明](https://developer.apple.com/videos/play/wwdc2023/10127/?time=253)

常规级联阴影的不透明 PBR 变体保留完整的材质采样、聚簇灯光、光照贴图和探针。在无局部阴影、无需接收虚拟阴影与 RVT 的批次可选用该变体，由同一着色代码编译并省去这些通道的读取。条件变化时逐批切回完整程序。单方向光与最多两盏无阴影局部灯可在没有 IBL、探针、光照贴图或 AO 的实心材质批次直接读取视图常量，使用相同的材质、灯光衰减和级联阴影计算。

深度、阴影、材质表面预通道与烘焙使用各自的程序。通用烘焙程序通过视图常量启用烘焙输出。相机颜色与烘焙通道共用材质采样、裁切和光照实现，按所属通道分别输出。

不透明相机变体的金属度／粗糙度表面求值在编译时省去 Specular-Glossiness 贴图采样。金属度和基础色决定反射率，直接光和环境反射沿用现行计算。`GpuProgram` 创建时合并相机片元程序、普通顶点程序和实例顶点程序的反射输入，在提交该相机变体时只绑定对应材质输入。材质定义及其他绘制的绑定由所有程序的输入共同校验。[Khronos 的材质工作流](https://github.com/KhronosGroup/glTF-Tutorials/blob/main/gltfTutorial/gltfTutorial_010_Materials.md)

内置 PBR 材质在有效裁切阈值为零时，深度预通道复用实心阴影的顶点变换和空片元程序。普通绘制只读顶点位置，实例绘制沿用对应实例矩阵的乘法顺序。两者均省去深度绘制的材质输入与法线矩阵绑定。带裁切的材质使用原覆盖程序，以 base color 纹理及色值求 alpha。颜色通道继续消费既有的深度和模板覆盖。[WickedEngine 的深度预通道布局](https://github.com/turanszkij/WickedEngine/blob/62d913606e8ee2aa2958e83f7bbb8c07d81ae8c9/WickedEngine/shaders/objectHF.hlsli#L62-L71)

内置不透明 PBR 颜色变体省去场景颜色、深度、平面反射的参数准备与 uniform 写入。只有实际采样探针的批次提交九组球谐系数，使用 Lightmap 的批次执行原有优先级。自定义着色和使用帧纹理的绘制维持其完整参数契约。

`content_hash` 仅用于快速定位；共享绑定编号必须在完整数值、类型、纹理与 Shader 版本相等后分配。`DrawBatchKey::binding` 是颜色 Pass 的完整材质规范化编号；阴影不比较颜色编号，直接比较其实际 alpha/UV/纹理字段。哈希冲突不能合并对象；不得直接哈希含未初始化 padding 的 struct。动态帧纹理按既有 sampler source 在视图提交时补齐，不能把上一帧颜色、深度或平面反射句柄固化进跨帧缓存。

普通阴影在同一次 `draw` 中组织级联和局部灯的页描述，再把发生变化的页交给 `draw_pages`。该调用只构造一次投射物边界，各页独立裁剪、组批、清理与提交。投射物和 ECS 借用在本次提交结束时释放。

### 普通阴影 atlas 复用

`ShadowPass` 保存当前深度 atlas 中每个有效区域的绘制原点、投影矩阵、尺寸和生产视图。投射物签名逐值比较，包含世界代次、目标、筛选后的几何版本、变换与边界、实例化状态、剔面和 alpha 裁切输入。运行时匹配双精度世界变换，离线捕获匹配实际提交的模型矩阵。变形、动态帧纹理或无法确定的裁切资源触发重绘。缓存记录只保存值。

- 级联和局部灯单独检查每个页。图集位置、尺寸和投影完全相同的页在多个视图间共用，包括多个视图顺序写入同一区域的布局。每个消费者继续读自己原来的采样矩形。分辨率、投影、灯的挑选顺序及各视图预算沿用原值。
- 点光和聚光页在未变更的图集位置复用。镜头坐标原点变化时，按光源世界位置、朝向、实际视图旋转、深度投影和投射物判断是否复用。绘制和受光着色沿用原观察者坐标及采样矩阵。级联和离线捕获的缓存同时匹配绘制原点。[Flax 按光源状态管理阴影复用](https://github.com/FlaxEngine/FlaxEngine/blob/ded00bc8689ed427ae84f82065d23a9224a2bac5/Source/Engine/Renderer/Lighting/ShadowsPass.cpp#L908-L970)
- 只清理和提交需更新的页，成功提交后记录其位置与投影。任意普通阴影写入使重叠的记录失效，换场景或重建 atlas 清空记录。按反射、主视图及捕获的 GPU 顺序消费；捕获使用自己的投影物筛选。VSM 继续管理自己的深度 atlas。
- 普通阴影和 VSM 页复用同一投射物提交。实心投射物使用原顶点阶段与空片元程序，只写深度。裁切投射物使用原有 UV、采样器、alpha 与阈值。
- 普通阴影可将几何未变、世界矩阵精确相同、剔面一致的实心非实例化投射物打包。同一份缓冲只有 12 字节 FP32 位置和 16 位索引，按投射物空间位置排序；只接收原索引范围完整连续的对象。各页继续逐对象裁剪，直接合并连续可见范围，用原模型视图投影矩阵和剔面状态绘制。缓存归 `ShadowPass`，按投射物签名失效。签名跨连续两次主视图提交保持一致、且有页待画时才上传，驻留上限 16 MiB。按状态组织阴影提交参考 [SpartanEngine 的阴影切片批次](https://github.com/PanosK92/SpartanEngine/blob/d1ccb5efcec2f06c4715200b01df5afc9d6f980b/source/rendering/Renderer_Passes_Geometry.cpp#L651-L787)。

复用其他观察视图已有页的设计参考 Flax，投影物变化导致内容失效的边界参考 O3DE，实心和裁切阴影按 WickedEngine 的思路选择实际需要的片元程序。 [Flax 阴影页关联](https://github.com/FlaxEngine/FlaxEngine/blob/ded00bc8689ed427ae84f82065d23a9224a2bac5/Source/Engine/Renderer/Lighting/ShadowsPass.cpp#L1623-L1645) · [O3DE 阴影失效](https://github.com/o3de/o3de/blob/f9cf6109955246c88df90e475b50826d425a36e1/Gems/Atom/Feature/Common/Code/Source/CoreLights/ShadowmapPass.cpp#L166-L189) · [WickedEngine 阴影片元选择](https://github.com/turanszkij/WickedEngine/blob/62d913606e8ee2aa2958e83f7bbb8c07d81ae8c9/WickedEngine/wiRenderer.cpp#L660-L685)

`RenderFrameData` 是派生快照，ECS 仍是唯一持久场景状态。几何、程序和纹理继续由既有 GPU 拥有者管理；帧数据不借用可跨结构修改的 ECS 列地址。所有 GPU/材质借用在 `prepare_scope` 完成后建立，在本次同步提交结束前使用完；资源回收、绑定表修改和结构发布不得插入这段消费过程。扩展回调沿用现有只读提交边界。

### 收集、更新与失效

1. `prepare_scope` 复用现有 Published + Node/Component 通知与脏节点集合，准备唯一 GPU 资源并更新受影响的材质槽绑定。现有 Material setter 已通知 MeshRenderer 修改，不新增公开 revision getter 或第二套全世界监听器。
2. 公共帧收集先刷新已有世界派生状态，再直接查询 Published 网格的 Data、ComponentState 和 NodeRuntime，在稳定阶段短期借用 MeshRendererRuntime 与 WorldTransform。网格身份仍以世界代次、实体及组件实例匹配 GPU 准备索引，资源版本不匹配时拒绝绘制。变形/蒙皮更新直接消费同一 Runtime 列；没有 Lightmap 引用时跳过绑定校验，有引用时复用 MeshRenderer 的完整烘焙有效性规则。不增加第二份场景状态或跨帧 ECS 指针缓存，公开句柄继续逐次校验身份。
3. 灯和探针从已发布 ECS 列各收集一次。探针逆矩阵、体积和资源有效性在收集时求出；逐物体只做选择与插值。同一静态物体在主视图多个 Pass 的采样结果复用。
4. 主观察视图只做一次手动隐藏、视锥、LOD 与子网格筛选。相机身份在进入视图收集时校验，隐藏名单只在本次稳定阶段借用一次，逐物体直接查询；不跨视图或帧保存借用。反射、阴影和捕获独立建列表；主相机看不到的阴影投射物不能被提前丢弃。阴影保持现有拓扑/选层语义，不顺带改变 LOD 策略。
5. 每个 Pass 从列表选择所需项，用有效状态键建立批次并提交。透明按原子网格深度稳定排序，保持普通提交；不以不透明批次排序改变透明混合结果。

| 变化 | 处理 |
| --- | --- |
| 材质参数、纹理、Shader、材质槽变化 | 现有脏节点准备重建对应槽绑定；帧内规范化绑定编号随之更新 |
| Mesh 资源、子网格、蒙皮或变形变化 | 原 GPU 几何/姿态路径处理；重新取得范围和边界，禁止复用旧实例身份 |
| 父子变换、激活、可见性、灯或探针变化 | 下一次公共帧收集读取最新值；本帧之后不保留 ECS 数据指针 |
| 相机移动、镜面变化、捕获请求变化 | 为实际观察者重建列表；LOD 滞回继续用相机/反射组件稳定身份 |
| 分辨率、MSAA、效果开关变化 | 原准备入口检查受影响目标描述，只重建变化目标；旧目标不当作当前结果 |
| 场景移除、组件删除重建、世界换代、设备重建 | 先撤销相关绑定与帧工作数据，再按现有资源引用和 bgfx 规则释放；老索引不能复活 |

失败采用现有 bool / RenderPrepareStatus：生成输出失败时输出清空，已发布的 GPU 资源仍由原拥有者清理；不发布半份可见列表。已变更却未完成准备的内容继续拒绝绘制，避免以旧材质缓存掩盖调用顺序错误。

### 合批范围

- 实例化仍由 MeshRenderer 的已有 `static_instancing_enabled` 显式启用。支持同一几何版本与索引范围的静态实例；具名材质参数不同，只有其当前 Pass 实际绑定完全一致时才能合批。
- 主深度、表面和颜色复用相同实例变换与选层结果，分别使用对应 Program。Lightmap、Probe 系数、镜像剔面、alpha 裁切、纹理和 sampler 状态都参与需要它们的 Pass 的兼容性判断。
- 阴影扩展引擎内置阴影 Shader 的实例顶点变体，并沿用正式 Shader 工具构建。每个级联/灯面单独筛选投射物；批次键使用该阴影 Pass 的几何、剔面、alpha/UV/纹理状态，不因为颜色不同而拆分完全等价的阴影。
- 蒙皮、变形、透明和烘焙捕获继续使用其当前正确路径；缺少实例能力或瞬态缓冲不足时完整提交剩余对象。这是当前设备与内容的能力处理，不是历史版本兼容代码。
- 批次采用连续索引和推进游标，避免每提交一个块从组头重复扫描。单对象组直接普通提交，不创建多余实例缓冲；保留所需工作数组容量，不按每对象分配临时容器。
- 本批沿用现有 Frame/View uniform、共享几何和变形 revision。材质只在脏节点准备时重新解析，每次实际 draw 仍按 bgfx 契约绑定必要状态。不引入 Bindless、GPU 指针、间接绘制或新的持久 GPU 对象数据表。

### Pass 资源与顺序

本批先把已有 Pass 的需求收敛为明确顺序和目标描述检查，复用各 Pass 的 prepare/release；不新增通用渲染图编译器或跨 Pass 显存别名分配器。

```mermaid
flowchart LR
    F[公共帧数据] --> S[各观察者阴影与灯簇]
    S --> M[平面反射颜色]
    S --> D[主视图深度与表面]
    D --> A[已启用的 AO]
    D --> O[不透明颜色]
    Z[可复用的 MSAA 深度] --> O
    A --> O
    M --> O
    O --> R[已启用的 SSR]
    O --> T[冻结颜色与深度供透明读取]
    R --> T
    T --> P[扩展与 HDR Bloom 合成]
    P --> U[UI 与最终呈现]
```

图表示已有算法的数据关系；以现行 bgfx view 顺序和附件语义为准。AO、SSR、Bloom 未开启时跳过对应步骤，但深度/表面可能仍被透明或其他消费者使用，不能仅凭一个开关删除共享输入。反射、捕获与主视图独立拥有需要同时存活的目标。

SSR 与 MSAA 同时开启时，HDR 通道在合成后复用不透明颜色附件。内置材质覆盖和顶点提交一致时，可先写入主视图实际使用的 MSAA 深度，再按深度和模板测试限制着色范围。[HDR 通道](render-system.md#hdr-与-bloom-通道) · [WickedEngine 深度附件读取](https://github.com/turanszkij/WickedEngine/blob/62d913606e8ee2aa2958e83f7bbb8c07d81ae8c9/WickedEngine/wiRenderPath3D.cpp#L1503-L1526)

必需目标的创建纳入 `prepare_scope` 的既有预算与失败契约，稳定尺寸和设置下不在逐对象/逐 Pass 提交循环重复分配。实际读写、MSAA resolve、尺寸变更和并行在途帧须满足现有 bgfx 生命周期；CPU 一帧结束不构成 GPU 已完成的证明。跨 Pass 临时目标池与完整渲染图是否值得加入，等本批目标数量、显存和耗时证据再单独评审。

这里的资源准备不包含 Shader/PSO 预热、管线磁盘缓存，也不承诺首次驱动管线创建已经消除。

当前主视图、反射、漫反射捕获及阴影共用本页契约；不保留旧的逐 Pass 世界查询或 Material 绑定入口。基准与实际结果只在[测试文档](../../testing.md#渲染性能基线)维护。
