# 鸿蒙 PC 上的 PC-NPU

目标为麒麟 X90、ARM64 和支持 HIAI_F 的 NNRT。手机推理 SDK 保持原版本。模拟器只用于检查界面。

## 使用

1. 在 DevEco Studio 中按主 README 配置签名，构建 ARM64 entry，安装到鸿蒙 PC。
2. 在「我的 → 模型与智能体 → 本地模型 → 推理方式」选择 **PC-NPU**。该选项仅向系统设备类型为 `2in1` 或 `pc` 的设备展示。设备类型无法保证驱动或芯片兼容。
3. 到「本地模型下载 → 推荐模型」点击「下载」或「使用」。默认仓库为 [fengerhu1/Qwen3.5-2B-X90-W4A8-Paged](https://www.modelscope.cn/models/fengerhu1/Qwen3.5-2B-X90-W4A8-Paged)。已安装原包的用户直接选择「使用」。首次下载约 3.49 GB（3.25 GiB），无需令牌。保留下载器生成的目录和完成标记。模型包包含 58 张 OMC、端口描述、视觉常量、分词器和配置。
4. 打开「聊天 → 本地」，发送「你好，1加1等于多少？」。再发一张截图询问内容，测试追问、停止、重启后继续对话。Profile 页支持单次测试，报告首 token 延迟和解码速度。
5. 暂停下载或等待推理结束后可切换回手机模式。App 会恢复进入 PC-NPU 前选择的模型和仓库，已下载的 PC 包会保留。CPU、在线、离线及全图 NPU 保持原来的入口和可用状态。

## 运行方式与限制

- `libentry.so` 继续链接固定版本的 `libmobi_inference.so`。仅 PC-NPU 加载时才会通过 `dlopen` 打开 `libmobi_pc_npu.so`，校验 `mobi_pc_api_v1`。手机模式不加载 PC 插件。切换后释放模型资源，保留已加载的插件句柄供排队回调使用。共用 ARM64 应用包增加约 10.27 MB 的未压缩动态库，其中约 6.43 MB 用于 W4A16 图结构、指令和重排参数，约 2.05 MB 为逐算子参考数据。
- 下载器复用 ModelScope 的递归文件清单、分段续传及校验。选择 PC 后应用兼容 `kirin_x90_paged_w4a8_v1` 和 `kirin_x90_paged_w4a16_v1` 两种格式，跳过手机自定义 OPP 准备和 MNN 配置改写。主聊天入口会拒绝跨格式加载。
- ViT 和 LLM 使用 X90 OMC。主要线性投影默认使用 W4A16。使用原 W4A8 下载时，每张投影图首次加载会重排分组 INT4 权重和 FP16 缩放与校正参数。每次只临时重建一张 OMC，原文件保持不变。独立 W4A16 包可直接加载。CPU 负责分词、图片预处理、图调度及分页管理等工作。每轮重建提示并按 512 token 分块预填充，保留单行解码和 4 行 MTP 验证图。输入可以跨多页，历史增长仍受内存和时延影响。超过模型原生 262144 位置的效果没有验证。
- v10 在原下载包上默认使用 `block`，保留分块预填充并逐 token 解码。PC 插件按需加载，成功创建的图在视觉、预填充、生成、重试和后续请求间复用，直到卸载或切换模型。PC 模式忽略旧配置里的 `model_budget_mib=2048` 及旧版 40 张图的常驻上限。重置聊天会清空会话历史，保留图。对照测试可在模型配置中将 `pc_decode` 设为 `mtp`，重新加载后使用相同提示比较。停止请求在两次图执行之间生效。
- 每条消息支持一张 JPEG 或 PNG，固定输入为 256×608。保留最近一张图片及文字历史，恢复时若图片不存在仍可使用文字。Agent 前缀会和当前步骤拼接执行，当前版本没有跨步骤 KV 复用。

## PC-NPU 一键自检

v10 在 16 行预填充、单行解码和 4 行验证图中用 FP32 累加 Gated DeltaNet 的状态读出，保留原有精度保护。原下载包显示 `weights=repack_w4a8` 时无需重新下载。首次自检会额外加载一张单行诊断图，并保留到卸载。独立 W4A16 包需要与构建插件时的版本匹配。

先看 `case=operator_trace` 是否显示 `pair=aligned`。在 `trace_ab pos=0 layer=0` 中，`legacy_l2` 和 `readout_l2` 分别是旧读法和新读法相对同一组真机输入复算值的误差。旧读法只用于自检，不影响生成和通过条件。最后核对 `case=block` 的 `same_prefix=8` 和整体 `status`。单个算子误差变小不能证明整条链路已对齐。

在「复制自检报告」中查看 `case=operator_trace` 和 `trace_first_ref`、`trace_first_local`。`pair=aligned` 表示诊断图与原图的共同输出在容差内。`pair=changed` 表示两图有差异，此时应保留 `trace_prod` 和 `trace_pair`，不能直接把诊断图的偏差归因于生产图。`pos` 和 `layer` 从 0 开始。诊断只记录误差指标，不包含原始张量。报告过长时，可提供从 `measurements=operator_trace` 到 `case=operator_trace` 的完整片段以及最末的 `status` 行。

若为 `weights=direct`，旧的独立 W4A16 包仍使用包内旧内核，需换用与 v10 插件匹配的独立包。

在「我的 → 模型与智能体 → 本地模型 → 推理方式」选择 PC-NPU，使用已下载的推荐模型。点击「一键自检」，留在本页，直到显示 `status=PASS`、`FAIL` 或 `CANCELLED`。点击「复制自检报告」。如出现 `first_failure=load`，请在重试或退出前同时使用「复制 PC-NPU 诊断日志」。同签名覆盖安装可复用原下载包。

自检使用固定的「你是谁？」和合成图像，不读取聊天记录或相册，报告中只列出固定样例的 token ID。测试期间独占本地推理，可点击「停止自检」。离开设置页会请求停止。自检使用独立会话状态，已加载的图会继续常驻，完整报告仅供本页复制。

- `block` 使用 16 行预填充、1 行解码。`serial` 从第一个输入开始逐行计算。`mtp` 使用 4 行验证，`verify_prefill` 单独以 4 行预填充检查首 token。`same_prefix` 为与主机参考一致的起始 token 数，`first_mismatch` 标出首个数值检查失败的图。
- `embedding_l2`、`qkv_l2`、`prefix_l2`、`last_l2` 分别检查词向量、首层投影、固定前缀和最后一个输入位置。`isolated_h`、`isolated_f` 用同一份参考向量检查输出头。`att1` 至 `att512` 检查不同查询宽度的注意力。`vision` 检查合成输入的抽样误差。
- v8 的固定样例中，`qkv_norm_ratio` 和 `qkv_cos` 分别为本次检查首行的模长比和余弦相似度，通常都应接近 1。`qkv_l2` 记录所查各行的最大相对误差。`isolated_h_top`、`isolated_f_top` 预期均为 `109266`，若仍有失败请保留完整报告。
- 对比 `block_repeat`、`mtp_repeat` 的 `loads`、`first_ms`、`decode_tokens_s` 和 `accepted`。`loads=0` 表示本轮无新增图。首轮包含按需加载，重复轮更适合比较。短样例速度无法代表长对话。
- 正常对话若在输出前检测到预填充投影严重偏离，插件会清空本次计算状态并尝试单行预填充。若依然失败，会返回图名和误差。普通诊断日志中的 `phase=generating`、`complete` 和 `cancelled` 会区分生成和停止。

## X90 执行器创建失败

同签名覆盖安装新版 App 后可继续使用原下载目录。尝试自动加载一次，再到「我的 → 模型与智能体 → 本地模型 → 推理方式 → PC-NPU」点击「复制 PC-NPU 诊断日志」。失败后请在退出应用或重新加载之前复制。无需提前开启 Debug。最近一次加载的日志仅保存在当前进程内，保留前 40 行和最近 280 行，隐藏文件路径、设备 ID，不记录对话内容。清空运行日志也会清除此记录。

- 首行记录系统、API 和设备类型。找到 `runtime=x90-resident-v10`、`unix_ms` 和 `hiai_version`。缺少可选 HiAI 接口时会标注不可用。
- `load_result=ok execution=pending` 表示加载和执行器探测通过。`load_result=failed` 时保留前后的 `step` 和错误码。若尚未进入插件，保留界面上的提示。
- `OH_NNExecutor_RunSync` 失败时，记录 `graph`、`unix_ms` 和 `call_ms`。普通对话在首个 token 前遇到目标图 `OH_NN_FAILED(1)` 会尝试更小的分块，已出字后不会重试。自检按指定宽度记录原始失败，随后额外运行 `isolated_p0b`、`isolated_mp`、`isolated_ma`，只检查执行及输出是否为有限值。`incomplete_prefix` 表示未完成前缀检查。
- `source=file` 使用原图，`source=buffer` 通过映射传入原始字节。`options=npu_only` 表示已设置设备顺序并关闭硬件回退。`compatibility` 为设备接口返回的原值。`step`、`ret` 和 `resident` 分别表示失败阶段、可用的返回码和此前已驻留的图数。
- 原下载包应显示 `activation=w4a16 weights=repack_w4a8`。投影图应显示 `level=verified_omc`、两项 CRC 通过、`repack_ms` 耗时及 `source=w4a16`。嵌入和注意力直接复用原图。独立 W4A16 包显示 `weights=direct`。
- 如果出现 `step=repack_w4a16`，先检查图名和 `reason`。`source_map_or_size` 或 `source_mismatch` 表示需核对原包版本和文件完整性。`invalid_metadata`、`invalid_weight_span` 或 `output_mismatch` 需要核对插件和构建产物。`allocation_failed` 表示申请临时缓冲区失败。
- `level=graph_ready` 表示执行器和张量准备成功。`level=run_ok` 表示首次执行及输出拷贝完成。`done rows=` 表示请求结束。第二次发送相同短问题时检查 `graph_loads` 和 `cache_hits`。图在模型切换或卸载前常驻。
- 默认会在 embedding 之前先尝试 `p0a`，创建执行器失败后再尝试 `v0a` 和 `d0a`。4 行使用验证图，1 行使用单步解码。全部失败后才运行 W4A16 合成小图，原模型的 `h0`、`mp`、`p0b`、`att1`、`e0` 仅做加载探测。

复制内容中的 `diagnosis=` 汇总各图结果。`construct_null` 表示创建执行器时返回空指针，`run_failed` 表示后续运行失败，`mismatch` 表示与参考值的最大逐行相对 L2 超过 1e-4。若小图通过但实际模型失败，仍需核对大图和系统资源。若 NNRT 只返回空指针，用 DevEco Studio 查看同一时段 `MobiPcNpu`、HiAI 和 NNRT 的系统 HiLog。App 无法读取驱动没有公开的内部错误。

## 真机排查

- `PC-NPU runtime unavailable` 时检查 ARM64 HAP 内的 `libs/arm64-v8a/libmobi_pc_npu.so` 和系统的 `libneural_network_core.so`。
- `HIAI_F NPU device not found` 表示未找到所需的 NNRT 设备。`OH_NNCompilation_Build` 错误请记录图名、返回码、系统版本及可用内存。App 加载时先检查文件、端口和首个投影图，再检查 e0，其余图首次执行时按需加载。加载失败会返回错误。
- 模型不完整时可继续下载。PC 模型使用专用的 `config.json`、`tokenizer.mtok` 和每个图目录下的 `model.omc`、`ports.txt`。命令行校验包与 App 下载包用途不同。逐图对齐和诊断步骤见推理仓库的 `transformers/llm/export/kirin_llm_offline/QWEN35_PAGED.md`。

## 更新原生插件

在 App 根目录操作。`OH` 指向 OpenHarmony native SDK，`ENGINE` 指向 mobiinfer 仓库，`OUT` 指向临时构建目录。

```sh
export ENGINE=../mobiinfer
export OH=/path/to/openharmony/native
export OUT="$(mktemp -d)"
# 升级数据的生成步骤见引擎的 project/harmony/pc_npu/README.md
export X90_W4A16_PATH=/path/to/w4a16.bin
export X90_PREFIX_PATH=/path/to/quality.bin
export X90_CONTROLS=/path/to/controls/device
export X90_TRACE_DIR=/path/to/v10/trace/bundle
bash "$ENGINE/project/harmony/pc_npu/build.sh"
cp "$OUT/libmobi_pc_npu.so" entry/libs/arm64-v8a/
cp "$OUT/mobi_pc_npu.h" "$OUT/SHA256SUMS" entry/src/main/cpp/pc_npu/
python3 scripts/update_inference_sdk.py
bash scripts/check_pc_npu_router.sh
node scripts/check_local_model_guard.cjs /path/to/node_modules/typescript
```

ARM64 配置阶段分别校验手机 SDK 锁和 PC 插件的 SHA-256。PC 头文件依赖手机 SDK 的 v1 请求结构。修改接口时需同步更新路由和测试。Linux 主机路由检查覆盖插件缺失、延迟加载、忙碌时切换、取消和手机模式回切。完整 ArkTS 构建、签名和 NNRT 验收需在有对应 SDK 和 X90 真机的环境完成。
