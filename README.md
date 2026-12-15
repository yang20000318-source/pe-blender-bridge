# PE、3ds Max 与 Blender 互导

当前三端版本为 **2.0.13 原生测试版**。安装器内置 Blender 插件 2.0.12。

| 需要 | 下载入口 |
| --- | --- |
| 安装或更新三端插件 | [原生安装器 2.0.13 EXE](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.13-native-test/PE_Interop_Installer_2.0.13.exe) |
| 只更新 Blender 插件 | [Blender 插件 2.0.12 ZIP](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.13-native-test/PE_Blender_Bridge_2.0.12.zip) |
| 查看更新说明与各版本 | [2.0.13 更新说明](https://github.com/yang20000318-source/pe-blender-bridge/releases/tag/v2.0.13-native-test) · [全部发行版](https://github.com/yang20000318-source/pe-blender-bridge/releases) |

2.0.13 修复 3ds Max 导入 PE 时按子材质拆网格的问题。PE 202612091254 用户请同时更新 Max 和 PE，再从源软件发送。已拆开的网格需要重新导入。

## 源码与历史版本

- [2.0.13 源码快照](https://github.com/yang20000318-source/pe-blender-bridge/tree/v2.0.13-native-test)及 [version-archive 分支](https://github.com/yang20000318-source/pe-blender-bridge/tree/version-archive)保存各原生测试版本。
- [Blender ↔ PE 1.3.8](https://github.com/yang20000318-source/pe-blender-bridge/releases/tag/v1.3.8)是早期常用版，支持其原有的模型与动画互导流程。使用 Blender 的「从磁盘安装」安装对应 ZIP。
- [版本索引](版本索引.md)记录早期版本。[pe-](https://github.com/yang20000318-source/pe-)保留 2026-12-10 的历史三端安装包。