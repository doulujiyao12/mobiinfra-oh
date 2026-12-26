export const loadModel: (configPath: string) => string;
export const generate: (prompt: string) => string;
export const chat: (userMessage: string) => string;
export const chatStream: (userMessage: string, onToken?: (token: string) => void) => Promise<string>;
export const reset: () => string;
export const copyModel: (src: string, dst: string) => string;
export const prepareCustomOpp: (resMgr: Object, sandboxRoot: string) => string;

// Agent mode (prefix KV cache reuse)
export const agentPrefill: (prefix: string) => Promise<string>;
export const agentStep: (variablePart: string, onToken?: (token: string) => void) => Promise<string>;
export const agentReset: () => Promise<string>;

// OMC Visual Block NPU test
export const omcTest: (modelDir: string) => Promise<string>;

// CANN .omc Plugin dynamic-shape LLM multi-gear test (Prefill64 + Padded Tail + Decode1 + Rollback)
export const cannLlmPluginTest: (modelDir: string) => Promise<string>;
export const getCannPluginStatus: () => string;

// Op precision test (CPU vs HiAI delegate)
// config: "preset" for built-in test suite, or "ic,oc,ih,iw,kh,kw,sh,sw,group" for custom
export const opTest: (config: string) => Promise<string>;

// HiAI conv-path override for A/B testing: 'auto' | 'matmul' | 'conv'
// Must be called before opTest (read during HiAI compileHiAIModel via HIAI_CONV_MODE env).
export const setConvMode: (mode: string) => string;

// HiAI int8 quant-path override: 'auto' | 'on' | 'off' | 'full' | 'matmul_int8'
//   auto / on (default): weight-only int8 — filter int8 per-OC, x stays fp32,
//                        CUBE MAC is fp16. int8 just compresses weight storage.
//   full:                int8×int8 CUBE MAC inside QuantizedConvolution.
//                        NPU quantizes input with a fixed x_scale (see
//                        setInt8XScale). Accuracy rough, perf A/B only.
//   matmul_int8:         single hiai::op::QuantizedMatMul. x1 fp32 in (NPU
//                        quantizes internally via x1_quant_scale from
//                        setInt8XScale, x1_quant_offset=0), x2 int8 const with
//                        per-OC x2_quant_scales (LIST_FLOAT, length=OC), int32
//                        bias, fp32 out. Real int8×int8 CUBE MAC through the
//                        MatMul engine and per-channel weight quant preserved.
//                        Replaces the earlier QuantizeV2 → MatMul(int8) →
//                        DequantizeV2 chain — that chain is illegal on current
//                        DDK because frontend hiai::op::MatMul x1 TensorType
//                        is {FLOAT, UINT8} (math_defs.h:454) while backend
//                        ge::op::MatMulV2 x1 list has no UINT8, and
//                        DequantizeV2 alone also fails BuildIRModel.
//                        Only active when op shape is 1×1 linear; others
//                        auto-degrade to weight-only. Requires HiAI firmware
//                        >= 100.500.010.010.
//   off:                 legacy — dequantize to fp32 at compile time.
// Must be called before opTest (read during HiAI compileHiAIModel via HIAI_CONV_QUANT env).
export const setConvQuant: (mode: string) => string;

// Set the static x_scale used by 'full' int8 mode. Default = 1/127 when unset
// or non-positive. Written to HIAI_INT8_X_SCALE env and read at compile time.
export const setInt8XScale: (scale: number) => string;

// CPU BackendConfig overrides for the op precision test (applied to runConvTest
// and runConvTestInt8 when they create the CPU Executor).
//   precision: 'normal' (fp32) | 'high' (fp32) | 'low' (fp16/ARM82) | 'low_bf16'
//   memory:    'normal' | 'high' | 'low'  (int8 test needs 'low' to keep int8 weights)
export const setCpuPrecision: (mode: string) => string;
export const setCpuMemory:    (mode: string) => string;

// Runtime log capture (stdout/stderr redirected to file + in-memory ring buffer)
export const initLogFile: (path: string) => string;
export const getLogs: () => string;
export const clearLogs: () => string;

// Choose which OM artefact the visual NPU chunks are loaded from at load time.
//   'online'  (default) -> prefer the engine's online-compilation cache
//                          (<npu_model_dir>/chunk_<i>/om_cache_v2/<shape>/vision.om)
//   'offline'           -> prefer the pre-compiled offline OMG artefacts
//                          (visual_blocks_npu_<i>.om / visual_blocks_offline_om)
// The non-preferred source still fills any chunk the preferred one lacks, and a
// missing artefact for an NPU chunk falls back to online compilation + caching.
// Call before loadModel().
export const setOmSource: (source: 'online' | 'offline') => string;

// Release each visual chunk's host-side OM copy after it has been loaded onto
// the NPU. Default: on.
//
// The model stays resident on the NPU (runChunk only uses the OH_NNExecutor),
// so this does NOT trigger runtime re-loading; it just frees the 6 x ~97MB host
// buffers to ease memory pressure. Turn it off only to A/B compare.
export const setOmReleaseBuffer: (release: boolean) => string;

// Device-side memory overcommitment (reuse) plan for the NNRt model builds,
// applied via HMS_HiAIOptions_SetDeviceMemoryReusePlan before Build.
//
//   'high'  (default) -> least device memory (all 6 resident chunks coexist)
//   'low'             -> more device memory, better per-model performance
//   'unset'           -> NNRt default, no overcommit (may fail past ~3 chunks)
//
// Must be called before loadModel().
export const setOmMemoryReusePlan: (plan: 'high' | 'low' | 'unset') => string;

// Prefer the engine's HiAI (NPUBackend) path with eager warm-up for the visual
// NPU chunks.
//
//   true (default) -> the chunks run through the engine's own HiAI backend
//     (faster than the NNRt/OM executor) and are built/loaded during
//     loadModel(), so the first image turn starts immediately. The online OM
//     cache is still consumed via [NPU_CACHE].
//   false -> use the NNRt + pre-compiled OM executor path (HiaiNpuChunkExecutor).
//
// The optional second argument overrides the visual sequence length used by the
// warm-up (default 608, matching the <hw>600,270</hw> the UI sends).
// Must be called before loadModel().
export const setHiaiPrewarm: (enable: boolean, seqLen?: number) => string;
