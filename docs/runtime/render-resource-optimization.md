# 渲染与资源优化盘点

代码基线为 `08ababc2`（2026-11-29），包含主干 `7dd868c8` 和 Android 渲染功能分支的 13 个提交。盘点按一个资源从美术源文件到屏幕呈现的路径组织。优先级取决于当前目标：Render Lab 的画面保持一致，在 Android 真机上稳定呈现 60 FPS；项目启动同时关注首张完整画面、包体和内存峰值。

实施排期、各项验收条件和已有回退结果见[尚未实施的优化](render-resource-optimization-backlog.md)。

## 先处理哪几项

| 顺序 | 目前能确定的事 | 第一个能决定是否改代码的结果 |
| --- | --- | --- |
| 1 · 手机切镜头慢帧 | vivo V2353A，Adreno 710，2408×1080。三个固定机位为 59.32、59.15、60.00 FPS；13 次书签切换含驻留为 39.00 FPS，P95 为 116.68 ms。街区平均接近 60 FPS 仍出现 14/1214 个超过 25 ms 的间隔。 | 先结合归档的切换批次和实际上屏时间戳找慢帧，现有记录没有每次点击的精确时戳。现有发行包缺少这些慢帧的逐通道计时。若需补采，用一次相同操作的同步记录，将不透明重画、表面深度、AO、阴影、透明拷贝、CPU 等待对应到各慢帧。持续移镜和移动人物淡出另有负载，书签成绩只代表该条路线。[真机基线](../testing.md#android-真机不透明绘制基线) · [工具用法](android-profiling-tools.md#同窗录制) |
| 2 · 重复导出是否重复压缩 | 正式构建器在计算组键和尝试复用成品前，对选中且启用纹理 Zstd、网格 Zstd 或静态烘焙的资源执行打包处理。即使项目未改，命中旧包也可能产生 CPU 与内存开销。 | 同一 Release 编辑器、同一项目及输出根连续两次导出，核对第二次执行的编码次数、输入字节、CPU 时间及峰值。确认开销后，派生缓存键应含输入摘要、平台、算法版本和设置，再验证改一项只使依赖项失效。[构建器](../../src/engine/plugins/editor/asset_build/asset_build_system.cpp) |
| 3 · 精确识别显式全白顶点色 | Showcase 当前编辑器缓存中，576 个启用优化的静态网格有 568 个显式保存全白 RGBA，共 169,864 个顶点。已有白色布局每顶点用 4 B，显式颜色用 16 B。各网格加载一次，差额上限为 2,038,368 B（1.94 MiB）。Bistro 的这批网格本来就缺省颜色。 | 将真实颜色流全部四分量逐值核对，包括 Alpha。候选仅改变 GPU 表示，保留供编辑和烘焙使用的原始颜色。比较正常上传、烘焙上传及自定义着色器输入，同时看共享页容量。计数从项目缓存 SQLite 取得 Mesh GUID 并去重，读取 EMS2 顶点颜色，筛选无蒙皮、开启优化且显式颜色全部为白的网格。发布场景按引用闭包另算。[格式选择](../../src/engine/runtime/resource/mesh_render_data.cpp) |
| 4 · 首帧与峰值的取舍 | QHD Android 模拟器强停进程、保留系统文件缓存的试验中，离线网格方案把玩法就绪从 7.372 s 缩到 3.88 s，首张完整外景在 4.076–4.410 s，启动峰值 PSS 从 480.9 到 556.5 MiB。 | 先确定是资源读取、解码、上传还是首帧提交占了剩余时间。一起记录首张完整外景与峰值，对目标手机的预算单独决策。[启动对照与包体](../testing.md#android-网格存储与资源准备) |
| 5 · 渲染目标的真实成本 | 按上述手机路径的创建参数核算，四级阴影共用的一张 4096² D32F 占 64 MiB；阴影、HDR、Bloom、AO 及隔离深度合计约 167.93 MiB，含单相机大气 LUT 约 168.23 MiB。旧版固定机位曾测得不透明逐块绘制 222.35 ms、同期总线忙 1.67%。 | 先按物理图像列所有者、格式、尺寸、mip、层、采样和最后读者，区分逻辑量、驱动分配、实际写回和 pass 耗时。优先复核有昂贵读写和明确消费者的图。当前切镜头时的实测带宽仍缺数据。[内存观测口径](performance.md#分段与内存) · [旧版计数的适用范围](../testing.md#android-真机不透明绘制基线) |

## 统计范围

下表是固定版本的 Git 文件名录。C++ 计 `.cpp` 与 `.hpp`，着色器计 `.sc` 与 `.sh`，schema 计 `.fbs`。每个文件只归一组。表内各目录同时匹配 `src/engine/` 与 `include/engine/` 下的同名路径；schema 单独计数。用 `git ls-tree -r --name-only 08ababc2` 可复核。文件数描述静态覆盖面；下面的优化条目按实际调用链及消费者划分。

| 所有者和计数目录 | CPP | HPP | 着色器 | Schema | 小计 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `runtime/render` | 47 | 69 | 99 | 0 | 215 |
| `runtime/resource` | 31 | 61 | 0 | 0 | 92 |
| `plugins/runtime/resource_graph` | 1 | 1 | 0 | 0 | 2 |
| `editor/{asset_pipeline,mesh,render,scene}`、`plugins/editor/{asset_build,asset_import,asset_sync,scene_bake}` | 74 | 84 | 6 | 0 | 164 |
| `runtime/{animation,font,ui,movie,gameplay,frame,scene}` | 40 | 78 | 0 | 0 | 118 |
| 运行与编辑插件各自的 `terrain,effects,destruction`，以及编辑插件 `modeling,animation_tools,ui` | 67 | 74 | 0 | 0 | 141 |
| `runtime/performance` | 3 | 6 | 0 | 0 | 9 |
| `include/schemas/{runtime,editor}` | 0 | 0 | 0 | 33 | 33 |
| **合计** | **263** | **373** | **105** | **33** | **774** |

Android 打包脚本、宿主和平台适配、MCP、调试工具、构建与测试作为验证入口另查。第三方库、生成物、私有项目以及其他工作树的未合并改动均在这组文件数之外。性能数字有三种依据：**设备实测**限同场景、版本和采样条件；**资源计数**给出所选内容的字节或数量；**代码可证**说明确实执行的工作。标为“待测”的是优化机会，收益由对应验证给出。

## 每帧渲染

| 环节与代码入口 | 已固化在引擎的行为 | 待测机会、适用条件与验证 |
| --- | --- | --- |
| 01 帧图、视图与输出。[计划编译](../../src/engine/runtime/render/frame_graph_plan.cpp) · [执行契约](class-diagrams/render-graph.md) | 从输出与副作用回溯活跃工作，按依赖组织视图，可缓存相同结构。效果负责拥有物理资源。 | 分开计结构复用、内容复用和真正提交的 GPU 工作。引入物理别名或丢弃附件前，须证明生命周期无重叠，覆盖调试、截图、扩展及跨帧保留。 |
| 02 场景收集、观察者与批次。[场景收集](../../src/engine/runtime/render/scene_collect.cpp) · [按视图提交](../../src/engine/runtime/render/scene_draw.cpp) | 稳定阶段直接读 ECS 列，按观察者处理裁剪、LOD、排序及批次。Windows/DX12 的 4,096 对象历史受控用例中，含可能等待的 render 调用 P50 曾由 20.443 降到 3.799 ms。 | 移动时按视图记候选、可见物、重建批次、CPU 工作/等待。先查重复观察者、状态失效范围与实例分组失败原因，保留相机遮罩和排序。[CPU 对照](../testing.md#cpu-分段诊断) |
| 03 Meshlet、LOD、间接绘制。[GPU 剔除](../../src/engine/runtime/render/passes/meshlet_cull_pass.cpp) · [LOD 选择](../../src/engine/runtime/render/mesh_lod_selection.cpp) | 剔除不可见工作、按投影选择离线 LOD，匹配条件的批次保序压紧可见索引、合并同状态绘制；间接提交使用预定命令数。 | 分开记预留槽、活跃命令、可见三角形、剔除和绘制时间。当前帧额外 Hi-Z、以及在静态复用上叠加保序合批，在已有手机 A/B 中出现回退；再次评估要有新的负载证据。LOD 轮廓和切换距离由项目验收。 |
| 04 网格共享、顶点页与取数。[GPU 几何](../../src/engine/runtime/render/resources/gpu_geometry.cpp) | 不可变几何可共享。设备支持双流时位置与属性分开，纯深度可只读位置。缺省颜色和符合模型开关的缺省 UV1 精确压紧。 | 顶点有效字节、页容量、运行时峰值和 GPU 取数分别核算。已有真机数据仅证实顶点载荷少 11.06 MiB，进程 GPU 单次快照 +1.17 MiB。显式全白候选见第 3 优先项。 |
| 05 动画、蒙皮与可形变网格。[姿态与几何](../../src/engine/runtime/render/resources/gpu_mesh.cpp) · [GPU 蒙皮](../../src/engine/runtime/render/passes/skinning_pass.cpp) | 姿态或变形修订变化后才更新实例输出，主视图、深度和阴影可复用。 | 按角色计 CPU 姿态计算、矩阵上传、GPU dispatch、视图重复使用及蒙皮边界。共享姿态须同时匹配骨架、绑定姿势和输入网格，隐藏后重显仍应正确。 |
| 06 材质、Shader 变体与 PSO。[GPU 程序](../../src/engine/runtime/render/resources/gpu_program.cpp) · [后端缓存](../../src/engine/runtime/render/renderer_callbacks.cpp) | 材质、纹理和着色器按资源身份准备，GPU 管线缓存有独立读写入口。 | 统计实际创建/使用的变体、准备时间、首次使用卡顿、包体及缓存命中。模拟器已有 16 项管线成功持久化，整包重启收益仍不稳定。延迟创建时要测首次显示特效的帧。 |
| 07 不透明 PBR、Forward+ 与局部灯。[分簇](../../src/engine/runtime/render/passes/clustered_lighting_pass.cpp) · [着色](../../src/engine/runtime/render/shaders/pbr_lighting.sh) | 会按灯和材质条件选择程序。内置单方向光专用途径仅服务匹配场景，有效局部灯回到通用分簇，溢出有完整遍历路径。 | 手机旧版固定视角的耗时集中在不透明绘制。当前版本需按切换帧拆片元、阴影接收、分簇溢出与提交；保留多灯、阴影及材质语义。 |
| 08 常规级联、点/聚光与虚拟阴影。[图集](../../src/engine/runtime/render/passes/shadow_pass.cpp) · [VSM](../../src/engine/runtime/render/vsm/virtual_shadow_pass.cpp) | 常规图集复用，VSM 按需请求、发布页并维护回退。 | 分开计投射者重画与接收端 PCF、脏页/面、反馈及回读。D16 改变深度量化，级联数改变空间分辨率分配，PCF 样本数影响滤波。分别用相同投影、阴影边缘和移动轨迹验收。 |
| 09 表面深度与 AO。[表面](../../src/engine/runtime/render/passes/surface_pass.cpp) · [ASSAO](../../src/engine/runtime/render/passes/ambient_occlusion_pass.cpp) | AO 路径可复用不变深度，内部有半尺寸深度链、多层中间图和最终 R8。 | 相机变化后拆开深度几何重画和 AO compute。多个 framebuffer 引同一纹理只计一次；半分辨率 AO 或改算法要比较接触阴影、遮挡边缘及运动稳定性。 |
| 10 SSR、平面反射与水。[SSR](../../src/engine/runtime/render/passes/screen_space_reflection_pass.cpp) · [镜面观察](../../src/engine/runtime/render/passes/planar_reflection_pass.cpp) | SSR 和镜面观察由场景/相机启用，深度链可复用，水面可消费冻结色与深度。 | 核对实际启用状态。分别计深度金字塔、追踪、合成及额外观察者的场景绘制。当前 vivo 基线关闭 SSR，需在确有此消费者的场景测。 |
| 11 大气、雾、IBL、光照贴图与探针。[大气](../../src/engine/runtime/render/passes/atmosphere_pass.cpp) · [烘焙](../plugins/editor/scene-bake.md) | 大气介质 LUT 可共享，天空视图与观察者相关；静态 IBL、Lightmap、SH9 从正式资源加载。 | 分开量 LUT 建立、天空绘制和逐材质采样。BRDF LUT 跨场景共用需要核对算法、参数、版本、字节及生命周期。 |
| 12 透明、折射和角色淡出。[场景图](../../src/engine/runtime/render/passes/scene_graph.hpp) · [HDR 合成](../../src/engine/runtime/render/passes/hdr_post_process_pass.cpp) | 透明按顺序提交，需要场景色的材质可读冻结色。支持条件下，静止不透明层可跨帧使用，透明和扩展仍逐帧执行。 | 同一摄像机/角色，标出正常运动、淡出、完全隐藏、重显。对齐蒙皮、排序、覆盖层数、拷贝和 GPU 执行；分清人物移动与相机移动。旧版固定玻璃的 0.35 ms 不能外推这个动作。 |
| 13 HDR、Bloom 与附件读写。[HDR 调度](../../src/engine/runtime/render/passes/hdr_post_process_pass.cpp) · [渲染契约](rendering.md) | 关闭 SSR 的 Vulkan 路径可省去镜面颜色附件；Bloom 分级缩放，关闭时释放专用目标。 | 逐个确认透明、扩展和调试的最后读者，再看物理 render pass 的 load/store 与离屏复制。降低 HDR 精度或分辨率须看高亮、Alpha、雾和色调映射后的输出。 |
| 14 UI、字体与 3D 字。[RmlUi 提交](../../src/engine/runtime/ui/rml_render.cpp) · [字体](../../src/engine/runtime/font/font_system.cpp) | 文档几何按句柄维护，普通 UI 提交仍复制到瞬时顶点/索引缓冲；字形有字体和着色程序资源。 | 静态 HUD 可测每帧复制量、字形几何重组、布局更新和 GPU 提交，判定长期缓冲收益。UI 图像还应核对 RGBA8 展开量。覆盖文本、缩放、裁剪、文档重载。 |
| 15 影片、屏幕输出、读回与帧节奏。[影片平面](../../src/engine/runtime/render/movie_pass.cpp) · [输出](../../src/engine/runtime/render/passes/frame_output.cpp) · [帧限制](../../src/engine/runtime/frame/frame_limiter.cpp) | 影片按平面上传；普通最终帧可直写，读取截图时才准备可读目标。帧限速独立于实际呈现。 | 播片时统计每帧平面纹理创建、回收与上传。若抖动吻合，再试同格式/尺寸纹理复用并检查色域和 seek。帧率以实际上屏计算，截图和读回放在计时窗外。 |
| 16 特效、地形、破坏与 RVT。[特效](../../src/engine/plugins/runtime/effects/effect_system.cpp) · [地形](../../src/engine/plugins/runtime/terrain/terrain_system.cpp) · [破坏](../../src/engine/plugins/runtime/destruction/destruction_system.cpp) · [RVT](../../src/engine/runtime/render/rvt/rvt_pass.cpp) | 特效经渲染扩展提交；地形与破坏产生场景几何，虚拟纹理以页准备和发布。 | 按实际启用的组件选场景。特效看可见粒子、多层混合与覆盖，破坏/地形看脏块、重建/上传和峰值，RVT 看页请求、命中及换出。各自与最终主绘制分账。 |

## 从源文件到首张完整画面

| 环节与代码入口 | 已固化在引擎的行为 | 待测机会、适用条件与验证 |
| --- | --- | --- |
| 17 扫描、依赖和增量导入。[管线](../../src/engine/editor/asset_pipeline/asset_pipeline_system.cpp) | 源文件、meta、依赖、工具和平台参与增量判断。复用已有产物时仍校验完整性。 | 用同一资产集比较首次、零变更、单个 meta 变更的扫描数、导入数、读取字节和时间。若校验占主导，复用须保留损坏识别和依赖失效。 |
| 18 暂存、数据库与原子发布。[发布与恢复](../../src/engine/editor/asset_pipeline/asset_publish.cpp) | 工程锁、SQLite、暂存目录及发布记录协同交付完整版本。 | 测硬链接成功率、回退复制字节、跨卷和失败重试。缓存/发布调整应覆盖源变动、旧文件受损、进程中断后恢复。 |
| 19 模型、骨骼、动画、LOD 与 Meshlet 生成。[FBX/USD](../plugins/editor/model-import.md) · [LOD](../editor/static-model-lod.md) | 正式导入器按源 meta 生成有独立身份的子资源；启用模型无损优化后，索引按值域选 16/32 位，完全等价的 Meshlet 索引可共享。 | 大模型分别测解析、三角化、LOD、Meshlet、动画采样和写出。运行包只选真实依赖。动画关键帧删减、法线量化、UV 精度变化或有损 LOD 都需定义误差与内容验收。 |
| 20 网格发布存储与离线预计算。[pack_mesh](../../src/engine/plugins/editor/asset_build/mesh_storage.cpp) · [静态输入](../../src/engine/runtime/resource/mesh_render_data.cpp) | Mesh Zstd 挑选较小帧；可选静态烘焙提前求法线/切线修正、包围盒和索引键，GPU 上传使用既定布局。两项分别支持平台覆盖。 | 核对压缩前后实体、解码临时量、首图、CPU 峰值以及包体。保留动态变形路径，静态烘焙不可绕开源数据消费者。 |
| 21 静态贴图的导入与采样格式。[导入参数](../editor/asset-pipeline.md#图片与半浮点纹理) · [GPU 纹理](../../src/engine/runtime/render/resources/gpu_texture.cpp) | meta 决定 Basis/原生、色彩空间与 mip；线性 HDR、LUT 可保留原生半浮点。 | 只对真实消费的颜色、法线、遮罩、HDR 分组比较。按面、层、mip 量 GPU 原生字节与转码耗时；新有损编码重点比较法线、透明裁剪和采样边缘。 |
| 22 贴图包体、分块与透明通道。[pack_texture](../../src/engine/plugins/editor/asset_build/texture_storage.cpp) · [运行时解块](../../src/engine/runtime/resource/codecs/texture_chunks.cpp) | 正式构建缺省 `texture_storage=native`。原生纹理显式进入 `texture_storage=zstd` 路径后，完整验证全不透明 ETC2 可复用其 RGB 原块。最多 256 KiB 的块比较 raw、Zstd 和字节重排后 Zstd；按范围恢复。Basis 走其转码路径。 | 既有构建路径抽样 40 份 Bistro 纹理和 3 份环境纹理，交付实体 66,057,128 → 13,570,960 B。当前以数据加块表作大小判定，再序列化完整实体。边界样本可直接对比含头、对齐的最终文件，防止局部省字节但成品变大。将 ETC2 Alpha 判定从外层编码设置中独立属于候选，应验证原生出口、全部子资源和显式设置。 |
| 23 3D 区域图集与 UI 图集。[图集导入](../../src/engine/editor/asset_pipeline/importers/atlas_importer.cpp) | 项目绑定目录或文件，3D 数组按兼容尺寸、格式、颜色空间与 mip 分组，区域跟随实际共同可见性。 | 比较完整材质依赖闭包和页驻留。Bistro 五张发光图共 35 个 mip 零差，依赖计数 205→202，但整闭包多 114,224 B。跨区域合并会让很少出现的素材一起加载。[区域图集实测](../testing.md#3d-区域图集) |
| 24 材质、Shader、脚本与附属类型。[导入登记](../../src/engine/editor/asset_pipeline/asset_importer_registry.cpp) · [内置资源构建](../../src/engine/plugins/editor/asset_build/builtin_resources.cpp) · [单项 codecs](../../src/engine/runtime/resource/codecs) | 材质声明依赖，脚本按项目批次编译，着色器选目标平台，场景、预制体、音频、字体、UI、影片和探针各用所属导入与解码契约。 | 按资源类型统计总时间、最大实体和重复转换。去重须核对使用语义、GUID 与资源代次。长影片/音频看头与分段读取，字体/UI 关注展开峰值，冷门类型按内容启动。 |
| 25 烘焙、建模与专业编辑插件。[IBL、静态光和探针](../plugins/editor/scene-bake.md) · [建模](../plugins/editor/modeling.md) · [地形制作](../plugins/editor/terrain-destruction-authoring.md) | 派生物经各自编辑插件生成，再通过同一 GUID/meta、依赖缓存及发布路径进入项目。运行时消费成品。 | 确定性计算优先比较可重用的中间输入或最终产物。键须含算法、全部输入与目标参数，并核对重建字节、增量耗时及取消/失败发布；跨场景共享的 LUT 见 11。 |
| 26 依赖闭包、载体及重复导出。[AssetBuildSystem](../../src/engine/plugins/editor/asset_build/asset_build_system.cpp) | 从项目入口沿普通与流式引用收集运行包闭包，流式声明保留在目录，加载时机由消费者决定。按组输出 files/package；压缩与最终包复用处在不同阶段。 | 优先核验第 2 项。另测未使用子资源和依赖闭包大小，分开记录独立物理载体、逻辑 GUID 数量及启动时实际读取数。 |
| 27 Android APK、同步与完整版本切换。[APK 压缩选择](../../scripts/build_android.py) · [资源同步](../../src/engine/plugins/editor/asset_sync/asset_sync_system.cpp) | APK 按散条目内容选 STORE 等存法，减少重复解压。同步校验后发布完整版本；失败保留上一个有效版本。 | 改一份小资产时计需重传/复核的物理文件、字节和墙钟时间。读密集场景比较 APK 独立条目与压缩合包时的随机读取成本；保留发布原子性和版本隔离。 |
| 28 Catalog、VFS、排队与解码。[目录](../../src/engine/runtime/resource/resource_catalog.cpp) · [VFS](../../src/engine/runtime/resource/virtual_file_system.cpp) · [单项读取](../../src/engine/runtime/resource/resource_system.cpp) | GUID/路径映射、挂载与精确范围读取统一，异步任务受并发和在途字节预算控制。 | 按载体分开统计打开/seek 次数、请求大小、排队/实际读取、解码 CPU 时间及暂存峰值。相邻范围合读须保留取消、超预算、内容校验与版本切换。 |
| 29 资源图、在途共享与场景生命周期。[资源图插件](../../src/engine/plugins/runtime/resource_graph/resource_graph_system.cpp) · [场景加载](../../src/engine/runtime/gameplay/gameplay_scene_loading.cpp) | 加载按目录代次共享进行中和已完成的资源，最后引用释放后退役。候选场景完成准备后显式发布。 | 按类型查共享命中、请求依赖扇出、旧新场景重叠峰值、最后引用和退役延迟。验证失败/取消与连续切换，不用提前发布半成品换启动数字。 |
| 30 GPU 准备、上传预算与设备退役。[准备与等待关系](class-diagrams/large-scene-preparation.md) · [GPU 内存](../../src/engine/runtime/render/gpu_memory_tracker.cpp) | 小 mip 可以批量准备；按额度安排解码/暂存/上传，依赖完成唤醒待就绪材质。网格逻辑量、共享页容量与驱动量有独立口径。 | 同一模拟器提高暂存预算曾缩短就绪时间并抬高峰值 PSS。先量资源队列、上传批次、显存池和帧呈现，再定平台预算。当前阶段性中间 RT 的完整逐图清单仍需补足。 |

## 新项目与新优化如何沿用

- **自动执行的规则**由数据的所有者判断。模型默认使用相邻 meta 的 `optimize_mesh`；引擎按真实数据和值域决定索引与顶点表示。资源构建插件处置文件层编码；运行时管理 GPU 布局、资源寿命及每帧是否需要重算。项目名和设备型号不参与这些内容判定。[模型设置](../plugins/editor/model-import.md#网格无损优化) · [数据压缩选择表](../plugins/editor/resource-build.md#按数据用途选择压缩)
- **项目或平台的取舍**通过已有设置表达。网格烘焙与 Zstd 分开选，贴图通过其导入参数和打包设置决定交付形式，LOD、区域图集及渲染效果保留其场景语义。包体、首图、峰值三者有实测取舍时，保留平台预算及明确退出路径。[打包设置](../plugins/editor/resource-build.md#项目打包清单) · [并行预算](parallelism.md)
- **精确等价与画质选择**分别验收。无损改动覆盖所有实际消费者：顶点着色器输入含默认分量、负零、切线手性；纹理含每个 mip、数组层、面、色彩空间和 Alpha；附件含跨帧保留与最后读者。有损量化、缩 RT、减少采样、运行时 GPU 重编码需要项目接受的视觉误差及运动验证。Aaltonen 的顶点位宽和运行时纹理编码是可评估的方法，作者产品的节省量只适用于其负载。[HypeHype 讲义](https://community.arm.com/cfs-file/__key/communityserver-blogs-components-weblogfiles/00-00-00-20-66/3225.siggraph_5F00_mmg_5F00_2024_5F00_HypeHype.pdf#page=15) · [GPU 数据访问与附件寿命](https://www.sebastianaaltonen.com/blog/no-graphics-api/#modern-data)
- **验证与回归**从最小现有用例开始。资源修改用 `editor.asset_build`、`editor.texture_pipeline`、`resource.codecs`；渲染提交用 `engine.render_submission`，需要 GPU 图像时再选实际后端用例。正式资源/同画质/同相机历史下，比对提交前后的最终图，必要时再比线性 HDR。节省范围写明是 APK 字节、CPU 暂存、GPU 输入/实际分配、实测外存字节，或上屏帧时间。比较首帧写清冷暖缓存状态，比较运动写清操作轨迹。新性能点复用已有宏与报告；实测值保存于所属测试记录。[加入采样点](performance.md#在新模块添加采样点) · [验证入口](../testing.md#按修改范围验证)
