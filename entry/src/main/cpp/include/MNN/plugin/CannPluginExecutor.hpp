//
//  CannPluginExecutor.hpp
//  MNN
//
//  Abstract execution bridge for the CANN `.omc` OpType_Plugin ("CANN").
//  Allows libMNN.so to run multi-gear Kirin9030 `.omc` subgraphs (either a
//  single `--dynamic_dims` multi-gear `.omc` or per-gear `.omc` models) with
//  persistent zero-copy ION KV cache buffers without linking HarmonyOS NDK
//  headers into MNN core.
//
//  On HarmonyOS NEXT, the app layer registers a concrete factory backed by
//  Neural Network Runtime Kit (OH_NNCompilation / OH_NNExecutor) + CANN Kit
//  (libhiai_foundation.so / OH_NNTensor_CreateWithFd).
//

#ifndef MNN_PLUGIN_CANN_PLUGIN_EXECUTOR_HPP_
#define MNN_PLUGIN_CANN_PLUGIN_EXECUTOR_HPP_

#include <MNN/MNNDefine.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace MNN {
namespace plugin {

enum class CannDataType : int32_t {
    FP32  = 0,
    FP16  = 1,
    INT8  = 2,
    UINT8 = 3,
    INT32 = 4,
    INT64 = 5,
};

struct CannTensorSpec {
    std::string name;
    std::vector<int32_t> dims;
    CannDataType dtype = CannDataType::FP32;
};

// Shared host/ION buffer owned by the executor (or allocated via aligned host
// memory in mock/x86 tests). When fd >= 0, HarmonyOS NNRt binds it zero-copy
// through OH_NNTensor_CreateWithFd.
struct CannBuffer {
    void* ptr    = nullptr;
    size_t bytes = 0;
    int fd       = -1;
    void* native = nullptr; // opaque handle owned by ICannPluginExecutor
};

struct CannGearIO {
    int32_t seqLen = 0;
    // Optional per-gear `.omc` override (used when compiling separate W8A8
    // per-gear `.omc` files instead of a single `--dynamic_dims` `.omc`).
    // When empty, falls back to CannModelLoadConfig::omcPath.
    std::string omcPath;
    std::string externalWeightPath;
    std::vector<CannTensorSpec> inputSpecs;
    std::vector<CannTensorSpec> outputSpecs;
};

struct CannModelLoadConfig {
    std::string omcPath;
    std::string externalWeightPath;
    std::vector<CannGearIO> gears;
    // Indices in each gear's inputSpecs / outputSpecs that correspond to
    // persistent KV state tensors and past_kv_mask.
    int32_t maskInputIndex = -1;
    std::vector<int32_t> stateInputIndices;
    std::vector<int32_t> stateOutputIndices;
};

class MNN_PUBLIC ICannPluginExecutor {
public:
    virtual ~ICannPluginExecutor() = default;

    // Allocate a zero-copy ION buffer (or aligned host buffer on non-OHOS).
    virtual std::shared_ptr<CannBuffer> allocBuffer(size_t bytes) = 0;

    // Load a multi-gear (`--dynamic_dims`) or per-gear `.omc` model set once.
    virtual bool loadModel(const CannModelLoadConfig& config) = 0;

    // Bind pre-allocated buffers for a given gear index so execute() does not
    // recreate OH_NNTensor objects on every token.
    // All gears share the same persistent KV state and mask CannBuffers.
    virtual bool bindGearBuffers(int gearIndex,
                                 const std::vector<std::shared_ptr<CannBuffer>>& inputs,
                                 const std::vector<std::shared_ptr<CannBuffer>>& outputs) = 0;

    // Synchronous execution on the specified gear index (e.g. 0=decode1, 1=prefill64).
    virtual bool execute(int gearIndex) = 0;

    // Release hardware resources.
    virtual void unload() = 0;
};

using CannPluginExecutorFactory = std::function<std::shared_ptr<ICannPluginExecutor>()>;

// Register the executor factory used by CannPluginExecute ("CANN" OpType_Plugin).
// Call once during app startup (e.g., in HarmonyOS NAPI init or unit test).
MNN_PUBLIC void setCannPluginExecutorFactory(CannPluginExecutorFactory factory);
MNN_PUBLIC CannPluginExecutorFactory getCannPluginExecutorFactory();

} // namespace plugin
} // namespace MNN

// C-ABI registration entrypoint so host apps (e.g. HarmonyOS DevEco NAPI) can
// discover and bind the CANN executor via dlsym(RTLD_DEFAULT, ...) without
// failing to link against older libMNN.so builds compiled with MNN_WITH_PLUGIN=OFF.
extern "C" {
typedef MNN::plugin::ICannPluginExecutor* (*MNN_CannPluginExecutorCreateFn)();
MNN_PUBLIC void MNN_RegisterCannPluginExecutorCreator(MNN_CannPluginExecutorCreateFn creator);
}

#endif // MNN_PLUGIN_CANN_PLUGIN_EXECUTOR_HPP_
