# 更新手机端推理 SDK

HarmonyOS ARM64 的模型加载、生成、NNRT、Split Prefill 和性能统计由推理仓库
`project/harmony/inference_sdk` 维护。App 的 `napi_init.cpp` 管理 ArkTS 参数、异步任务、
流式回调和系统资源。模型文件、模型配置和 SDK 独立更新。

App 仓库包含当前版本的运行库、公开头文件和 `entry/src/main/cpp/inference_sdk/sdk.lock.json`。
正常用 DevEco 打开和构建即可。ARM64 原生配置会核对这套文件的哈希，x86_64 使用模拟器占位实现。

在 App 仓库根目录核对当前安装：

```sh
python3 scripts/update_inference_sdk.py
```

升级时，从推理仓库的打包输出取得 ZIP 地址和 SHA256，将整包交给更新工具。
地址支持本地路径、HTTPS 或 SSH 主机别名：

```sh
python3 scripts/update_inference_sdk.py "$SDK_ARCHIVE" --sha256 "$SDK_SHA256"
```

恢复当前锁定版本时，只需提供对应 ZIP 地址。回退到另一个版本时，提供旧版 ZIP
和发布时的 SHA256。检查版本锁、公开头文件以及 `entry/libs/arm64-v8a` 下的差异，
一起提交。SDK 版本独立于 App 版本。升级后建议在真机覆盖纯文本和带图推理、
流式聊天取消、历史恢复、Agent 连续步骤，并分别抽测 CPU、在线和离线 NPU 模型。
