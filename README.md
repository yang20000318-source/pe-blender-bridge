# PE、3ds Max 与 Blender 互导

当前三端版本为 **2.0.16 原生测试版**。安装器内置 Blender 插件 2.0.15。

| 需要 | 下载入口 |
| --- | --- |
| 安装或更新三端插件 | [原生安装器 2.0.16 EXE](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.16-native-test/PE_Interop_Installer_2.0.16.exe) |
| 只更新 Blender 插件 | [Blender 插件 2.0.15 ZIP](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.16-native-test/PE_Blender_Bridge_2.0.15.zip) |
| 查看更新说明与各版本 | [2.0.16 更新说明](https://github.com/yang20000318-source/pe-blender-bridge/releases/tag/v2.0.16-native-test) · [全部发行版](https://github.com/yang20000318-source/pe-blender-bridge/releases) |

2.0.16 安装器支持拖放、路径记忆、按版本搜索和安装校验。内置 PE 2.0.15，GLB 导出保留模型层级并去除自动添加的 `PE_Export` 根节点。更新 PE 后请重新导出。

## 源码与历史版本

- [2.0.16 源码快照](https://github.com/yang20000318-source/pe-blender-bridge/tree/v2.0.16-native-test)及 [version-archive 分支](https://github.com/yang20000318-source/pe-blender-bridge/tree/version-archive)保存各原生测试版本。
- [Blender ↔ PE 1.3.8](https://github.com/yang20000318-source/pe-blender-bridge/releases/tag/v1.3.8)是早期常用版，支持其原有的模型与动画互导流程。使用 Blender 的「从磁盘安装」安装对应 ZIP。
- [版本索引](版本索引.md)记录早期版本。[pe-](https://github.com/yang20000318-source/pe-)保留 2026-12-10 的历史三端安装包。