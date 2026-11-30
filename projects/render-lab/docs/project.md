# Render Lab

Render Lab 验证 Amazon Lumberyard Bistro 外景与餐厅内景的材质、照明、渲染效果和性能。两个场景各有三个固定机位，界面可以编辑镜头位置、旋转和 FOV。

## 准备本地资源

先按[引擎构建指南](../../../docs/building.md)准备编辑器依赖。从 Engine 根目录执行以下命令。首次需要下载约 853 MiB 的 Bistro v5.2 原包。已有原包可用 `--archive /path/to/Bistro_v5_2.zip` 指定，路径位于项目外。

```sh
npm ci --prefix projects/render-lab/settings/typescript
python3 projects/render-lab/tools/prepare_bistro.py --texturec /path/to/texturec
```

脚本校验原包大小和 SHA-256，按邻接 `.meta` 映射两个 FBX 和 577 张 DDS，保留原有 GUID。庭院图集目前接收 PNG，因此另外用 bgfx 的 `texturec` 从同一原包生成五张图集输入。如果 `texturec` 已在 PATH 中，可以省略该参数。映射文件由 Git 忽略，正常导入直接生成 `cache/gen/`。

`settings/bistro-scenes/` 中的场景是可版本管理的创作源文件。脚本在本地生成 `assets/scenes/` 中的运行输入，重复准备保留已有的场景和烘焙结果。修改源场景后，可用 `--refresh-scenes` 重新生成场景，再进行需要的烘焙。

## 打开项目与烘焙 IBL

构建 Release 测试编辑器及 MCP 宿主。以下命令以 macOS ARM64 为例：

```sh
cmake --preset ninja-engine-test-release
cmake --build --preset ninja-engine-test-release --target engine_script_prepare
cmake --build --preset ninja-engine-test-release --target engine_editor_export mcp_app
```

需要 IBL 时，使用 `--blender /path/to/blender` 重新运行准备脚本，生成归一化后的 HDR 输入。按[记录目录配置](../../../docs/runtime/performance.md)指定记录根目录后，运行工作流并烘焙 IBL：

```sh
python3 projects/render-lab/tools/run_workflow.py --import-timeout 3600 --bake-environment
python3 projects/render-lab/tools/build_review.py
```

烘焙通过场景插件执行，生成的 KTX 和应用烘焙结果后的本地场景由 Git 忽略。移除 `--bake-environment` 可只检查场景导航和镜头流程。测试归档保存原始截图、帧身份和 MCP 回执。

[材质与照明](material-restoration.md) · [渲染效果与性能测试](render-testing.md) · [历史性能结果](optimization-results.md)

## 资源许可

模型和贴图来自 Amazon Lumberyard 的 Bistro v5.2，采用 CC BY 4.0。原始许可、来源说明与变更记录随资源保留。项目复用 Lato 字体并保留 SIL Open Font License。庭院 HDR 源是 Bistro 原包附带的 Greg Zaal 的 San Giuseppe Bridge，采用 CC0。

[Bistro 原始下载与署名](https://developer.nvidia.com/orca/amazon-lumberyard-bistro) · [San Giuseppe Bridge](https://polyhaven.com/a/san_giuseppe_bridge)
