# PE 三端互导 · 2.0.18 原生测试版

[下载 Windows 安装器](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.18-native-test/PE_Interop_Installer_2.0.18.exe) · [下载 Blender 插件 ZIP](https://github.com/yang20000318-source/pe-blender-bridge/releases/download/v2.0.18-native-test/PE_Blender_Bridge_2.0.18.zip)

## 相比 2.0.16 的更新

- **3ds Max** 记住已提示过的模型包，重启后不再重复询问。拒绝或取消后，仍可点击「接收 PE 模型」手动接收。新发送的模型包会正常提示。
- **PE 导出** 默认选择 GLB，格式顺序为 GLB、OBJ、FBX、STL。
- **GLB 写入修复** 包含 2.0.17 的修复。移除 PE_Export 顶层节点后，场景描述可以自动扩容，保留原有层级、网格和贴图数据。文件异常时会显示更具体的错误信息。

## 如何更新

保存工作并关闭要更新的软件，运行 EXE，勾选 PE 和 3ds Max。只更新 Blender 时可直接从磁盘安装 ZIP。

Blender 插件内附 PEVC 2.5.11 播放插件。若需要更新 PE 端的动画播放功能，请关闭 PE，在 Blender 的「PE Bridge → PEVC 动画缓存 → 安装动画插件到 PE」中选择 PE 目录。安装器的 PE 选项只更新原生互导插件。

## 验证范围

已用 PE 运行库测试四种格式导出，并用 Blender 5.2 验证 GLB 层级。Max 收件逻辑通过模拟重启测试，尚未在 Max 界面实际重启验证。

## SHA-256

- EXE `bbb2a05728a99a782296f4f0d9a5b7e5a3fe1ff33c7cd04fa6ee7ef9454c65d4`
- ZIP `9c6c4a3b1db7029298329a0f5d71fad326c8d08f598c77a5b55dc972e4b0e72f`
