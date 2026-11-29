# 纹理图集

在项目的 `assets/` 中创建 `.atlas`，用 `files` 指定 PNG，用 `directories` 递归绑定目录。两种入口可同时使用。路径相对于项目的 `assets/`，同一源文件只收录一次。成员名使用完整源路径，因此不同目录下的同名图片可以共存。

## 按 3D 场景区域合图

将会一起出现、一起加载的小图放入同一区域图集。例如为一个庭院的灯串建立发光图集，在街道的另一段建立自己的图集。区域由项目作者选定的成员界定。已经跨区域共享的纹理可以继续按独立资源引用。图集被某个材质引用的页随材质加载，场景的加载方式决定该页的驻留时间。

```toml
[atlas]
mode = "array"
files = ["textures/courtyard/blue-lamp.png"]
directories = ["textures/courtyard/other-lamps"]
```

每张输入的邻接 meta 须设置 `[texture].storage = "native"`。导入器按尺寸、mip 级数、色彩空间和声明的 GPU 格式分组。`format = "auto"` 沿用对应平台的普通纹理导入格式。每层保留整张纹理，直接复制每级 mip 的原生 GPU 数据，原有 UV、重复平铺和纹理过滤继续适用。每页允许 2 至 256 层，并受 64 MiB 资源上限约束。无法配对的分组报告源路径。数组模式拒绝 `padding` 和 `max_size`。

在 `.material` 中选择支持该数组槽的 Shader，再填写图集自身 `.meta` 中的 GUID 和成员名。以下例子使用内置 `builtin://shaders/pbr-emission-array`。将示例 `atlas` 值替换为项目实际 GUID。

```toml
shader = "00000000-0000-4000-8000-000000000013"

[[textures]]
name = "emissionTexture"
atlas = "81b73776-6d25-4733-b960-5f78321e4279"
member = "textures/courtyard/blue-lamp.png"
```

导入器将成员解析为纹理页和层号，材质的运行依赖直接指向该页。内置变体的 `emissionTexture` 支持数组，底色、法线和 ORM 槽遵循普通 PBR 的采样方式。自定义 Shader 可用 `array_layer_parameter` 指定已公开、默认值为零的 float 参数，并在 Shader 中用它选择纹理数组层。构建时会校验成员、槽与层参数。

## UI 拼图

省略 `mode` 或显式写 `mode = "sprite"` 时，导入器把同色彩空间的图片排列在二维页面上。子图保留源尺寸、方向和透明通道。矩形从左上角计数，宽高不含扩边。`max_size` 默认 2048，最大 4096。`padding` 默认 1 像素，范围 1 至 16。

```toml
[atlas]
files = ["ui/shared/close.png"]
directories = ["ui/inventory/icons"]
max_size = 2048
padding = 1
```

导入器发布 Atlas 描述资源和普通 Texture 页面。目录成员增删与源内容修改参与增量构建，失败时保留上一版目录。打包从入口收集运行依赖。单独引用某张原图的其他材质或 UI 文档仍可照常加载它。

[UI 导入](../plugins/editor/ui-import.md) · [资源导入器](class-diagrams/asset-importers.md)
