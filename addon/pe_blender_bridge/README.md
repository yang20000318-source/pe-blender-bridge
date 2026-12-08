# PostEngineer Blender 互导插件 1.2.0

这个插件用于 Blender 和 PostEngineer 之间互导模型、层级、坐标、UV、平滑法线和常用 PBR 贴图。

1.2.0 新增“实体模型 + 点缓存动画”导出流程：PE 调试/仿真继续识别实体模型，视觉动画由点缓存播放。

## 动画导出逻辑

点击 `导出选中动画到 PE` 时会做两步：

1. 先按原来的互导流程，把选中网格导出到 PE，生成 PE 可识别、可调试查找的实体模型。
2. 再把同一个选中网格逐帧采样为 `pe_vertex_cache_demo.pvcache`，供 PE 端 `PETrimeshProbe` 插件播放点缓存动画。

这样 PE 调试时找的是实体模型，不会只剩一个 3DVision 点缓存网格。

当前点缓存动画要求动画过程中顶点数量和三角面拓扑保持不变。如果使用会改变拓扑的布尔、粒子、生成式几何等修改器，导出会提示失败。

## 文件说明

- `__init__.py`：Blender 插件主体，散装开发文件名为 `pe_blender_bridge_addon.py`。
- `PEBlenderBridge_v5.exe`：当前稳定桥接程序，负责调用 `DH.dll` 与 PostEngineer 通信。这里的 `v5` 是桥接程序内部文件名，不是插件版本号。
- `DH.dll`：PostEngineer/3ds Max 互导同系的数据与通信库。插件包内已带一份，通常不需要手动设置 3ds Max 里的 DLL 路径。
- `README.md`：本使用教程。

## 安装方式

推荐使用 ZIP 安装：

1. 打开 Blender。
2. 进入 `编辑 > 偏好设置 > 插件`。
3. 点击右上角安装按钮，选择 `PE_Blender_Bridge_1.2.0.zip`。
4. 搜索 `PostEngineer Bridge` 并勾选启用。
5. 重启 Blender，或禁用再启用一次插件。

如果你已经安装过旧版，可以直接用新版 ZIP 覆盖安装。启用后在插件信息里确认版本为 `1.2.0`。

## 偏好设置

插件偏好设置里主要有这些项：

- `桥接程序`：一般留空或保持默认。插件会自动优先使用同目录的 `PEBlenderBridge_v5.exe`。
- `DH.dll 路径`：一般留空。插件会自动使用同目录的 `DH.dll`。
- `贴图缓存目录`：Blender 导出到 PE 时，贴图会复制到这里作为中转。
- `点缓存目录`：动画导出时 `.pvcache` 的输出目录。默认指向当前 PE 的 `Data` 目录。
- `点缓存使用预览范围`：开启后只导出 Blender 时间轴的预览范围。
- `点缓存帧率`：填 `0` 表示使用 Blender 场景帧率。

## 面板位置

在 Blender 3D 视图中按 `N` 打开侧边栏，进入 `PE Bridge` 面板。

主要按钮：

- `导出选中到 PE`：导出当前选中的网格物体。
- `导出场景到 PE`：导出当前场景里的网格物体。
- `导出选中动画到 PE`：先导出实体模型，再导出点缓存动画文件。
- `从 PE 导入模型`：主动向 PE 请求模型数据。
- `重启监听`：监听异常时手动重启。
- `清理贴图缓存`：删除贴图缓存目录中内容完全相同的重复图片。

## PE 侧播放动画

动画点缓存写入后，在 PE 脚本里调用：

```cpp
include{PETrimeshProbe/libVertexCache.script}
pevcLoadDefault();
pevcPlay();
```

常用函数：

- `pevcLoadDefault()`：读取默认的 `Data/pe_vertex_cache_demo.pvcache`。
- `pevcLoadFile(path)`：读取指定点缓存文件。
- `pevcSetFrame(frame)`：设置到指定帧。
- `pevcNextFrame()`：前进一步。
- `pevcPlay()`：播放。
- `pevcStop()`：停止。
- `pevcFrameCount()`：返回总帧数。
- `pevcCurrentFrame()`：返回当前帧。
- `pevcMeshKey()`：返回 PE 里点缓存 TriMesh 的 key。

## Blender 到 PE

静态模型：

1. 在 Blender 中选中要导出的模型，或准备好整个场景。
2. 确认材质贴图节点连接正确。
3. 点击 `导出选中到 PE` 或 `导出场景到 PE`。
4. PE 中会接收实体模型数据。

动画模型：

1. 在 Blender 中选中带动画的网格对象。
2. 设置好场景帧范围或预览范围。
3. 点击 `导出选中动画到 PE`。
4. PE 会先收到实体模型，随后点缓存文件会写入 PE 的 Data 目录。
5. 在 PE 中调用 `pevcLoadDefault()` 和 `pevcPlay()` 播放视觉动画。

## PE 到 Blender

1. 先打开 Blender，并确认插件已启用。
2. 打开 PostEngineer。
3. 在 PE 里执行导出到 Blender/Max 互导流程。
4. Blender 会弹出是否导入的提示。
5. 确认后模型会导入 Blender。

导入时会处理：

- 坐标轴转换。
- 层级路径。
- UV。
- 平滑法线。
- PBR 贴图。

## 材质贴图约定

Blender 材质建议这样连接：

- 基础色：`Image Texture -> Principled BSDF / Base Color`
- 法线：`Image Texture -> Normal Map -> Principled BSDF / Normal`
- 三合一贴图：`Image Texture -> Separate Color`
  - R：AO
  - G：Roughness
  - B：Metallic

导出到 PE 时会自动识别基础色、法线贴图和 AO/Roughness/Metallic 三合一贴图。

## 注意事项

- 当前桥接程序是 Windows x64 版本。
- 主要测试环境是 Blender 4.3.1。
- 理论上支持 Blender 3.3 及以上；Blender 5.x 属于可运行但需要实测的范围。
- 如果 PE 中没有显示贴图，先检查 Blender 材质节点连接方式。
- 如果监听没有反应，点击 `重启监听`，或重启 Blender。
- 贴图缓存采用固定 hash 文件名，同一张源贴图重复导出会复用同一个缓存文件。
- 旧版本已经产生的重复贴图，可以在插件面板点击 `清理贴图缓存` 删除。
- 移动安装位置时，请保持 `__init__.py`、`PEBlenderBridge_v5.exe`、`DH.dll` 在同一个插件文件夹里。
