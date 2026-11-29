# 纹理图集

在项目的 `assets/` 中创建 `.atlas` 文件，绑定单个 PNG 和存放 PNG 的目录。所有路径从项目的 `assets/` 开始。一个文件同时被多个入口选中时只生成一个子图。目录递归包含子目录。

```toml
[atlas]
files = ["ui/shared/close.png"]
directories = ["ui/inventory/icons"]
max_size = 2048
padding = 1
```

子图以完整源路径命名。例如 `ui/inventory/icons/key.png` 和 `ui/shared/key.png` 可以共存。页面保留源图尺寸、方向和透明通道，矩形使用从左上角开始的像素坐标，宽高不含四周的扩边。图集面向使用整张图或子矩形的 UI 采样。需要平铺和完整 mip 链的 3D 材质采用下面的数组模式。

导入器发布一个 Atlas 资源和普通 Texture 页面。Atlas 记录页面路径、尺寸和各子图所在的页、位置、宽高。打包以入口收集实际依赖；只被图集作为像素来源使用的 PNG 无须在运行时再装入一份独立纹理。其余材质或文档若单独引用某张原图，该引用仍按普通纹理加载。

## 3D 材质纹理数组

在 `[atlas]` 下设置 `mode = "array"`。同一套 `files` 和 `directories` 选取源 PNG，每张输入的相邻 meta 须启用 `[texture].storage = "native"`。导入器按源尺寸、mip 级数、色彩空间和声明的 GPU 格式分组。使用 `format = "auto"` 的贴图按目标平台沿用纹理导入器选出的原生格式。

```toml
[atlas]
mode = "array"
directories = ["textures/market/orm"]
```

数组的一层对应一张完整纹理。每个 mip 的原生 GPU 数据从已导入纹理逐字节复制，保留采样坐标、重复平铺和 mip 链。页面由 2 至 256 层组成，并按 64 MiB 资源上限和元数据开销分割。未能组成至少两层的分组会报告源路径，构建失败时仍可使用上一版目录。数组模式不使用 `padding` 或 `max_size`。

[UI 导入](../plugins/editor/ui-import.md) · [资源导入器](class-diagrams/asset-importers.md)
