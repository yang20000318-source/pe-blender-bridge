# PE 三端互导 · 2.0.16 原生测试版

[下载 Windows 安装器 2.0.16](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.16-native-test/PE_Interop_Installer_2.0.16.exe) · [单独下载 Blender 插件 2.0.15](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.16-native-test/PE_Blender_Bridge_2.0.15.zip)

请保存工作并关闭要更新的软件，运行 EXE，核对版本和安装路径后安装。3ds Max 2023 / 2026 请先启动一次以生成配置。Blender 如提示需手动启用，请在偏好设置中启用 PostEngineer Bridge。

## 相比 2.0.13 的更新

- **2.0.16 安装器** 支持搜索、拖入目录或 EXE、粘贴路径、记忆手动路径和核对隐藏的勾选项。自动比对文件，安装后校验，支持失败重试、查看备份和复制日志。
- **2.0.15 GLB** 去除自动添加的 `PE_Export` 根节点。多个顶层对象保持独立，保留原始父子关系和变换。请更新 PE 插件后重新导出。
- **2.0.14 导出** 恢复 GLB 层级，分批读取场景，将格式转换和写盘移到后台。读取超大单个网格或贴图时仍可能短暂停顿。

本次安装器内置 PE 与 Blender 2.0.15，3ds Max 插件沿用上版。文件一致只表示文件与安装包匹配。

## SHA-256

- EXE `c64bbb0851492410f1810c0fd285531b7efdc9ee0f9cab18f701bd5ae93a6e15`
- ZIP `cee77da1adae0cf85a02a67f0c69ab75296dedcd9ed7bbeb6034ba41744682c1`
