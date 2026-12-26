//
//  CannLlmPluginBridge.hpp
//  Bridge between HarmonyOS DevEco NAPI (`mobiinfra-oh`) and MNN
//  OpType_Plugin("CANN") + HarmonyCannPluginExecutor.
//
//  Uses C-ABI dlsym(RTLD_DEFAULT, "MNN_RegisterCannPluginExecutorCreator")
//  so `libentry.so` links cleanly against BOTH:
//    - Updated `libMNN.so` built with `-DMNN_WITH_PLUGIN=ON` (full MNN CPU+NPU
//      mixed-graph `OpType_Plugin("CANN")` mode), and
//    - Existing `libMNN.so` built with `-DMNN_WITH_PLUGIN=OFF` (automatic
//      fallback to direct `HarmonyCannPluginExecutor` multi-gear dynamic LLM
//      execution on Kirin 9030 NPU).
//

#ifndef CANN_LLM_PLUGIN_BRIDGE_HPP_
#define CANN_LLM_PLUGIN_BRIDGE_HPP_

#include <MNN/plugin/CannPluginExecutor.hpp>

#include <string>

// Dynamically register HarmonyCannPluginExecutor with libMNN.so (if built with
// MNN_WITH_PLUGIN=ON). Safe to call multiple times; never causes link errors.
bool RegisterHarmonyCannPluginForMnn(std::string* detailOut = nullptr);

// Optional test hook for x86 host verification (injects a custom creator).
void SetCannPluginCustomCreatorForTest(MNN_CannPluginExecutorCreateFn creator);

// JSON status string describing active CANN plugin capabilities.
std::string GetCannPluginStatusJson();

// Run an end-to-end dynamic-shape multi-gear LLM verification & benchmark
// against `modelDir` (auto-detecting `plugin_meta.json` and `*_cann_plugin.mnn`
// in `modelDir` or `modelDir/omc_output`).
// Exercises: Prefill(64) -> Padded Tail(add=8) -> Decode(1) x 10 ->
//            Speculative Rollback(remove=2, add=1) -> Multi-turn Switch(1 -> 64).
std::string RunCannLlmPluginSelfTest(const std::string& modelDir);

#endif // CANN_LLM_PLUGIN_BRIDGE_HPP_
