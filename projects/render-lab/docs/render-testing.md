# 渲染效果与性能测试

Render Lab 复用正式资源管线、Gameplay、场景准备、渲染器、编辑器 MCP 和 Tracy。Bistro 原包、素材映射和烘焙产物由项目准备流程处理，实测归档保存到配置的独立记录根目录。 [记录目录配置](../../../docs/runtime/performance.md)

## 一次完整运行

在引擎根目录执行。先按[项目准备](project.md)映射 Bistro 资源并完成 IBL 烘焙。项目 Python 环境安装 Pillow 和 NumPy，用于生成对照报告。

```sh
python3 -m venv projects/render-lab/cache/texture-tools
projects/render-lab/cache/texture-tools/bin/pip install -r projects/render-lab/tools/requirements.txt
cmake --preset ninja-engine-test-release -DENGINE_ENABLE_TRACY=ON
cmake --build --preset ninja-engine-test-release --target engine_editor_export mcp_app
projects/render-lab/cache/texture-tools/bin/python projects/render-lab/tools/run_render_suite.py --seconds 6
```

性能工具使用引擎已有的 `scripts/performance/`，按[引擎性能文档](../../../docs/runtime/performance.md#工具使用)准备同版本官方 `tracy-capture`、`tracy-csvexport` 和 `tracy-frameexport`。工具位于 `build/performance-tools/`；采集工具保留官方轻量配置，离线分析工具另行构建。

运行器创建自己的编辑器实例与命令目录，依次执行效果对照和性能采样，生成自包含报告，最后正常关闭自己启动的编辑器。复用既有资源缓存，不自动清理源文件、缓存或上游依赖。

批量烘焙期间暂时使用不限帧率的编辑器配置，并通过现有运行时接口关闭本实例的 VSync。关闭所属编辑器后恢复原项目编辑器配置，不修改系统或其他项目的设置。

## 效果对照

用例唯一配置是 `tests/render_cases.json`。用例覆盖 Bistro 外景和餐厅内景。批量材质用例额外等待 180 个实际提交帧；玻璃根据源模型及目标槽计算不透明网格预期，等待原生统计符合后截图，避免把分批更新中的保留材质拍成完成结果。

每项固定机位和分辨率，关闭、开启、再关闭，保存三张原始分辨率 PNG、实际组件状态、运行身份、帧提交信息和原生命令回执。材质修改只作用于当前运行实例。

效果对照涵盖 IBL、AO、HDR、色调映射、大气、雾、方向光与局部光阴影、各向异性、法线、裁切、玻璃和 Meshlet。

Bistro 外景采用 3 级静态 LOD（含原模）。FBX 导入以 1% 相对误差为限，低模目标三角形比例为 50%、25%，屏高阈值为 30%、15%。首次载入或从其他场景返回时，项目为外景模型新建的 MeshRenderer 开启选层。室内模型沿用自己的导入与实例设置。

Bistro 两个 FBX 的 meta 显式生成 Meshlet 数据，保持源 GUID、原始 LOD0、贴图和材质。`bistro-meshlet` 沿相同真实机位验证普通／间接路径，场景总开关默认关闭；未生成专用数据时仅开启运行时开关不能证明已进入间接绘制。

GPU 可视化独立于场景开关。Meshlet 用实际间接提交与已完成的 GPU 可见性采样确认生效；VSM、RVT 等待真实缓存就绪，关闭后检查驻留释放。优化型用例同时比较画面和原生提交统计，不能仅凭开关接受回执算通过。

截图压缩保持原始 RGBA 像素；便携 HTML 内嵌 JPEG 预览，完整 PNG 与 JSON 保留在同一目录。自动检查包括黑屏、场景身份、有效绘制、无导航 UI、画面差异与关闭后恢复。自动通过只代表所列契约成立，仍需要查看画面；不等于与离线路径追踪器逐像素一致。

## 性能采样

`tests/performance_cases.json` 固定一个 Bistro 稳态和实例合批、Meshlet 两组对照。保持机位、分辨率和其他效果相同，关闭垂直同步与帧率限制，预热至少 90 个已提交帧后每组采样 6 秒。采样窗口内不截图、导入、构建、执行离线分析或轮询 MCP；结束全部采样后统一导出统计。

| 指标 | 来源与含义 |
|---|---|
| 帧耗时 P50/P95/P99、长帧 | Tracy 相邻完整 FrameMark；包含呈现与等待 |
| 渲染线程提交与等待 | 原有 `Bgfx.*` 采样；不能冒充 GPU 完成时间 |
| GPU 帧耗时 | 仅在后端提供有效时间戳时报告，缺失不是零 |
| 全帧绘制、计算、拷贝提交 | BGFX 原生统计，包含各个渲染 Pass |
| 主视图批次、实例、三角形、剔除 | MCP 原生提交统计，区分普通和间接绘制 |
| 进程内存 RSS | 校验 PID 与启动身份后每约 0.5 秒只读采样，包含编辑器与项目 |
| 纹理、渲染目标估算与 GPU 上报内存 | 分别报告，口径存在重叠，不能相加成总内存 |
| 纹理、顶点/索引缓冲、帧缓冲数量 | BGFX 原生资源统计 |

间接绘制的 BGFX 三角形计数不等于剔除后 GPU 实际可见三角形。功能测试另外保留 Meshlet GPU 读回；性能采样关闭这个诊断开销。短样本用于复现和比较，不推断持续热负载、其他设备或冷启动表现，也不以降低画质换取收益。

每个样本保存引擎提交、工作区 diff 指纹与可复现源码补丁、实际二进制 SHA256、Release/Tracy 设置、系统与后端、场景/相机/分辨率、完整实际设置、原始 trace、RSS、CSV 和统计摘要。原始性能文件位于 `build/performance/render-lab/<run>/`，项目缓存保留摘要、命令回执及原始目录关联。

采集流程要求实际出现 `Host.frame`、事件／系统更新、资源准备及进度、深度／不透明提交、bgfx 换帧、统计自身开销和资源图标记，并检查 bgfx 内部回调及原生视图记录；缺少关键阶段保留 trace 并报告失败。全部样本完成离线分析后，自动输出项目缓存中的自包含中文 `performance-report.html`，每个样本的 `analysis/report.html` 也保持中文。报告包含原始英文标记与源码位置，UI 文案由引擎工具的独立中文资源提供。

当前前后对照、目标差距及已撤回试验统一见[当前优化结果](optimization-results.md)。中文报告由同一工具生成，原始 trace、版本指纹和失败证据保留；不把旧归档作为当前二进制的全量验收。

## 失败、修复与续跑

崩溃、黑屏、无法渲染、明显画面损坏或无法恢复会停止后续用例。先保留证据并修复，然后从已保存进度继续，不把失败项改成跳过。开启后无可见差异会标记待审，需要区分机位/夹具/预期与真正的引擎缺陷。

```sh
projects/render-lab/cache/texture-tools/bin/python projects/render-lab/tools/run_render_suite.py --resume <visual-archive>
```

直接连接已启动的编辑器时使用 `tests/render_suite.py --resume <visual-archive> --runtime-dir <owned-runtime>`。`--retry <case-id,...>` 可补测已完成的项目，先前结果和图片保留；`--only <case-id,...>` 选择当前模块的少量用例。


`records/validation/render-lab/` 下的 `render-runs/` 保存启动回执与编辑器日志，`render-suite/` 保存渲染截图和结果，`suite-bake/` 保存烘焙请求及回执。原始采样和性能摘要分别在 `records/performance/raw/render-lab/` 和 `records/performance/reports/render-lab/`。最新采集的目录指针位于 `records/logs/render-lab/session-files/` 的 `latest-render-suite.txt` 和 `latest-render-performance.txt`。

## 当前边界

当前引擎使用 Forward+，没有可切换的 Deferred 后端；不能把不存在的模式算进测试通过。玻璃沿当前标准 PBR 透明合成，不宣称具有离线路径追踪的嵌套折射或体积吸收。光照、材质与效果的离线参考一致性应另设明确基准。

## 当前本机结果

本轮最终 Bistro 代表场景、性能与图像差异见[当前优化结果](optimization-results.md)。

## 开启基线与无采集器帧间隔

Bistro 两个场景默认开启 Meshlet，关闭仅作对照。执行同一代表场景并同时保留无采集器间隔与详细 trace：

```sh
projects/render-lab/cache/texture-tools/bin/python projects/render-lab/tools/run_render_suite.py --only bistro-meshlet --performance-cases bistro-meshlet --seconds 6 --unprofiled
```

无采集器采样使用 tests/frame_sampler.ts 经既有运行态 MCP 注入当前 Gameplay。它跳过注入后的两个过渡帧，记录全部 Time.deltaTime，到达采样长度后恢复原 Update。Python 在窗口内只等待，结束后一次取回数据，核对独立墙钟并在 finally 释放临时状态。采样前检查该编辑器没有连接到默认 Tracy 端口的客户端。阶段计数器随连接启停，原始 JSON、采样脚本和 MCP 回执与性能报告一起归档。

未连接采集器的玩法帧间隔与详细 trace 分开报告；不将任一阶段的 CPU／GPU 时长视作完整帧，未覆盖平台及冷启动保持明确限制。当前结果集中在 optimization-results.md。

原生分辨率以 `--native-resolution 3456 2234` 选择 SDL 全屏模式。运行器确认引擎帧缓冲实际尺寸，性能用例在采样前后再次检查。尺寸不匹配时中止并保存回执。

## Bistro 原生分辨率全开采样

`tests/performance_full_effects.json` 定义固定街口机位及同场景的 RVT 路面、平面反射水面和投影点光。4× MSAA、各向异性过滤、Meshlet、HDR、Bloom、AO、SSR、IBL、大气、指数雾和 VSM 同时开启。8192 阴影图集为点光预留六个面，方向光仍使用原 4096 级联区域。进程退出后恢复项目图集设置。

```sh
projects/render-lab/cache/texture-tools/bin/python projects/render-lab/tools/run_render_suite.py \
  --only bistro-meshlet --performance-cases-file projects/render-lab/tests/performance_full_effects.json \
  --seconds 6 --unprofiled \
  --native-resolution 3456 2234 --shadow-atlas-size 8192
```

无采集器帧间隔用于吞吐结果。接着同时采集 Tracy 和 Metal System Trace，用编码器名称关联顶点、片元及计算活跃区间。运行器核对 VSM、RVT 和点光阴影有实际记录，并在采样窗口外截图。

这个清单默认只跑 `bistro-full-effects` 和 `bistro-full-effects-motion` 两组 4× 全开用例。运行器在采样前后核对场景效果及渲染配置。固定机位校验 VSM 反馈与传统阴影图集的命中率。移动用例校验 VSM 反馈和六个点光阴影面重新提交，截图前恢复固定机位。独立的 2× MSAA 诊断需要显式选择 `bistro-full-effects-2x`。现行结果见 [Bistro 性能结果](optimization-results.md#原生分辨率全开)。

点光阴影诊断可沿用同一场景，在固定机位用例的 `fixtureArgs` 中指定 `pointShadows: false`。脚本保留点光参数并在回执中标明投影状态。全开基线默认启用点光投影。

## Bistro 室内玻璃真机对照

`tests/bistro-glass/generate_case.py` 从现有 `interior-glass` 提取 573 个唯一节点材质槽和固定镜头。在独立测试项目的 `assets/scripts/` 下生成 `glass-case.ts`，入口使用 `tests/bistro-glass/game.ts`。正式资源构建清单包含测试入口、`scenes/interior.scene` 和 `models/bistro/BistroInterior_Wine.fbx`。包名使用 `org.engine.renderlab.bistroglass`，其余运行参数与正式工程一致。

启动先核对所有目标槽的原始混合模式，再依次测试不透明、原始透明、不透明复测。每次只切换混合模式，保留材质颜色、纹理和场景状态。各次至少准备 24 个提交帧和 4 秒，然后分别采集 12 秒固定镜头和 12 秒重复的横向小幅移动。结束后恢复全部 573 个槽。记录按 `MOVING_TRANSPARENCY` 标记的设备墙钟分窗，核对四次 `applied` 和最终 `restored` 计数。该用例每个计时段内材质设置恒定，可用于区分玻璃绘制和持续材质更新的开销。
