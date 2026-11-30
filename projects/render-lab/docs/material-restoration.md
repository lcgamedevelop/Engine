# Bistro 材质与照明

Render Lab 使用 Bistro v5.2 的原始 FBX、贴图和环境光输入。项目保留材质绑定、导入设置及场景光照。获取输入与烘焙命令见[项目准备](project.md)。

## 材质

两份 FBX 共用 197 个材质，原包中选用的贴图由资源准备脚本映射到项目路径。材质引用稳定 GUID，FBX 的邻接 meta 保存网格槽到材质的映射。

| 原始贴图 | 导入参数 | 材质绑定 |
| --- | --- | --- |
| BaseColor DDS | sRGB，保留 RGB 和 Alpha | baseColorTexture |
| Normal DDS | 线性，翻转 DirectX 法线的绿色通道，BC5 重建 Z | normalTexture |
| Specular DDS | 线性，`channel_map = ["one", "g", "b", "a"]`，保留原粗糙度和金属度 | ormTexture |
| Emissive DDS | sRGB，保留源发光颜色及材质乘数 | emissionTexture |

FBX 的 UV 保留原样，UV 行方向由材质的 `uvTransform = [1, -1, 0, 1]` 处理。有效混合 Alpha 的非玻璃材质使用裁切模式，玻璃和酒水配置光栅透明混合。

庭院灯串的五种颜色由区域纹理数组组织。区域由灯串网格覆盖范围确定，其他共享贴图保持独立引用。通过外景的 **Courtyard view** 书签可查看。

## 照明

Bistro 原包的 `san_giuseppe_bridge_4k.hdr` 保持 4K 分辨率。工具等比归一化至半浮点有效范围，烘焙后在场景 IBL 强度中补偿该倍率。烘焙使用编辑器现有场景插件生成 irradiance、prefilter 和 BRDF LUT。运行场景读取这些 KTX 结果。

室内灯光、相机后处理和外景太阳光由各自的场景源文件控制。光栅玻璃采用透明混合，画面可通过固定机位观察透明覆盖和表面反射。
