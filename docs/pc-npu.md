# 鸿蒙 PC 上的 PC-NPU

目标为麒麟 X90、ARM64 和支持 HIAI_F 的 NNRT。手机推理 SDK 保持原版本。模拟器只用于检查界面。

## 使用

1. 在 DevEco Studio 中按主 README 配置签名，构建 ARM64 entry，安装到鸿蒙 PC。
2. 在「我的 → 模型与智能体 → 本地模型 → 推理方式」选择 **PC-NPU**。该选项仅向系统设备类型为 `2in1` 或 `pc` 的设备展示。设备类型无法保证驱动或芯片兼容。
3. 到「本地模型下载 → 推荐模型」点击「下载」或「使用」。默认仓库为 [fengerhu1/Qwen3.5-2B-X90-W4A8-Paged](https://www.modelscope.cn/models/fengerhu1/Qwen3.5-2B-X90-W4A8-Paged)。下载约 3.49 GB（3.25 GiB），无需令牌。保留下载器生成的目录和完成标记。模型包包含 58 张 OMC、端口描述、视觉常量、分词器和配置。
4. 打开「聊天 → 本地」，发送「你好，1加1等于多少？」。再发一张截图询问内容，测试追问、停止、重启后继续对话。Profile 页支持单次测试，报告首 token 延迟和解码速度。
5. 暂停下载或等待推理结束后可切换回手机模式。App 会恢复进入 PC-NPU 前选择的模型和仓库，已下载的 PC 包会保留。CPU、在线、离线及全图 NPU 保持原来的入口和可用状态。

## 运行方式与限制

- `libentry.so` 继续链接固定版本的 `libmobi_inference.so`。仅 PC-NPU 加载时才会通过 `dlopen` 打开 `libmobi_pc_npu.so`，校验 `mobi_pc_api_v1`。手机模式不加载 PC 插件。切换后释放模型资源，保留已加载的插件句柄供排队回调使用。共用 ARM64 应用包增加约 1.27 MB 的未压缩动态库。
- 下载器复用 ModelScope 的递归文件清单、分段续传及校验。选择 PC 后应用读取 `kirin_x90_paged_w4a8_v1` 格式，跳过手机自定义 OPP 准备和 MNN 配置改写。主聊天入口会拒绝跨格式加载。
- ViT 和 LLM 使用 X90 OMC。主要线性投影采用 W4A8。CPU 负责分词、图片预处理、图调度及分页管理等工作。每轮重建提示并按 512 token 分块预填充，保留单行解码和 4 行 MTP 验证图。输入可以跨多页，历史增长仍受内存和时延影响。超过模型原生 262144 位置的效果没有验证。
- 默认 `decode=mtp`，`model_budget_mib=2048` 只限制驻留的模型文件总大小，KV 和运行时工作区另计。对照测试可在模型配置中将 `decode` 设为 `block`，重新加载后使用相同提示比较。停止请求在两次图执行之间生效。
- 每条消息支持一张 JPEG 或 PNG，固定输入为 256×608。保留最近一张图片及文字历史，恢复时若图片不存在仍可使用文字。Agent 前缀会和当前步骤拼接执行，当前版本没有跨步骤 KV 复用。

## 真机排查

- `PC-NPU runtime unavailable` 时检查 ARM64 HAP 内的 `libs/arm64-v8a/libmobi_pc_npu.so` 和系统的 `libneural_network_core.so`。
- `HIAI_F NPU device not found` 表示未找到所需的 NNRT 设备。`OH_NNCompilation_Build` 错误请记录图名、返回码、系统版本及可用内存。App 加载时检查文件和端口并尝试加载 e0，其余图首次执行时按需加载。加载失败会返回错误。
- 模型不完整时可继续下载。PC 模型使用专用的 `config.json`、`tokenizer.mtok` 和每个图目录下的 `model.omc`、`ports.txt`。命令行校验包与 App 下载包用途不同。逐图对齐和诊断步骤见推理仓库的 `transformers/llm/export/kirin_llm_offline/QWEN35_PAGED.md`。

## 更新原生插件

在 App 根目录操作。`OH` 指向 OpenHarmony native SDK，`ENGINE` 指向 mobiinfer 仓库，`OUT` 指向临时构建目录。

```sh
export ENGINE=../mobiinfer
export OH=/path/to/openharmony/native
export OUT="$(mktemp -d)"
bash "$ENGINE/project/harmony/pc_npu/build.sh"
cp "$OUT/libmobi_pc_npu.so" entry/libs/arm64-v8a/
cp "$OUT/mobi_pc_npu.h" "$OUT/SHA256SUMS" entry/src/main/cpp/pc_npu/
python3 scripts/update_inference_sdk.py
bash scripts/check_pc_npu_router.sh
node scripts/check_local_model_guard.cjs /path/to/node_modules/typescript
```

ARM64 配置阶段分别校验手机 SDK 锁和 PC 插件的 SHA-256。PC 头文件依赖手机 SDK 的 v1 请求结构。修改接口时需同步更新路由和测试。Linux 主机路由检查覆盖插件缺失、延迟加载、忙碌时切换、取消和手机模式回切。完整 ArkTS 构建、签名和 NNRT 验收需在有对应 SDK 和 X90 真机的环境完成。
