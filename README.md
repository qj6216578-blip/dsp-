# RemoteJSFX (Win/Mac VST3 + Android DSP 处理器)

将安卓手机作为电脑端 REAPER/DAW 的外部 USB DSP 运算节点：电脑端挂载 `RemoteJSFX.vst3` 并选择 `.jsfx` 脚本，音频通过 USB (`adb forward`) 实时发送至安卓端 `ysfx` 引擎运算并返回结果。

## 1. 云端编译（无需本地安装编译环境）

1. 在 GitHub 新建一个仓库（例如 `RemoteJSFX`）。
2. 将本压缩包内的所有文件解压后上传到仓库根目录（确保 `.github/workflows/build.yml` 路径正确）。
3. 打开仓库顶部的 **Actions** 标签页，手动触发或等待自动运行结束。
4. 在编译产物的 **Artifacts** 中下载：
   - `RemoteJSFX-Win64-VST3`：解压后把 `RemoteJSFX.vst3` 放入 `C:\Program Files\Common Files\VST3\`。
   - `RemoteJSFX-macOS-VST3`：通用版（同时支持 Apple Silicon M 系列与 Intel Mac），解压后把 `RemoteJSFX.vst3` 放入 `/Library/Audio/Plug-Ins/VST3/`（若提示“已损坏”或未签名，在终端执行 `xattr -cr /Library/Audio/Plug-Ins/VST3/RemoteJSFX.vst3` 即可）。
   - `RemoteJSFX-Android-APK`：传到手机安装。

## 2. 日常使用步骤

1. 手机开启 **开发者选项 → USB 调试**，用数据线连接电脑。
2. 在电脑终端（CMD / PowerShell / Mac 终端）执行一次端口转发：
   ```bash
   adb forward tcp:19876 tcp:19876
   ```
3. 打开手机上的 **RemoteJSFX DSP** App，点击 **启动 DSP 服务**（保持后台服务运行）。
4. 打开电脑上的 REAPER，在轨道挂上 `RemoteJSFX.vst3`，点击 **Load .jsfx** 选择脚本，播放音频即可。

## 3. 开发者注意事项

- `android/app/src/main/cpp/dsp_server.cpp` 中的 `ysfx` C API 调用已按 `jpcima/ysfx` 结构封装；若上游 `ysfx.h` 接口有变动，可根据 GitHub Actions 编译日志微调对应函数签名。
