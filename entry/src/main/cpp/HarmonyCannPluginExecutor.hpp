//
//  HarmonyCannPluginExecutor.hpp
//  Production HarmonyOS NEXT implementation of MNN::plugin::ICannPluginExecutor
//  using Neural Network Runtime Kit (OH_NN*) + CANN Kit (libhiai_foundation.so).
//
//  Features:
//    - Supports BOTH single `--dynamic_dims` `.omc` and per-gear `.omc` sets
//      (e.g. Kirin 9030 W8A8 decode seq=1 + prefill seq=64 `.omc` + `SubGraph_0.weight`).
//    - Applies CANNKit options matching HIAIModelManager: BandMode NORMAL,
//      ModelDeviceOrder NPU, and DeviceMemoryReusePlan (default HIGH) so multiple
//      LLM chunks + gears coexist without NPU DMA memory exhaustion.
//    - Uses authentic OH_NNExecutor_Create{Input,Output}TensorDesc descriptors with
//      name-based routing (immune to ATC input/output reordering).
//    - Shares persistent `past_kv_mask` and `past_k/v` KV Cache states across
//      different per-gear OH_NNExecutors via OH_NNTensor_GetFd +
//      OH_NNTensor_CreateWithFd (zero-copy ION fd sharing), with automatic
//      native-tensor mirror fallback if a firmware rejects CreateWithFd on RunSync.
//

#ifndef HARMONY_CANN_PLUGIN_EXECUTOR_HPP_
#define HARMONY_CANN_PLUGIN_EXECUTOR_HPP_

#include <MNN/plugin/CannPluginExecutor.hpp>

#ifdef __OHOS__
#include <neural_network_runtime/neural_network_core.h>
#endif

#include <map>
#include <memory>
#include <string>
#include <vector>

class HarmonyCannPluginExecutor : public MNN::plugin::ICannPluginExecutor {
public:
    HarmonyCannPluginExecutor() = default;
    ~HarmonyCannPluginExecutor() override { unload(); }

    // Device-side memory overcommitment plan applied before OH_NNCompilation_Build:
    //   0 = UNSET (NNRt default) | 1 = LOW | 2 = HIGH (default, recommended for multi-chunk LLM)
    static void setDeviceMemoryReusePlan(int plan);
    static int getDeviceMemoryReusePlan();

    std::shared_ptr<MNN::plugin::CannBuffer> allocBuffer(size_t bytes) override;
    bool loadModel(const MNN::plugin::CannModelLoadConfig& config) override;
    bool bindGearBuffers(int gearIndex,
                         const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>& inputs,
                         const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>& outputs) override;
    bool execute(int gearIndex) override;
    void unload() override;

private:
#ifdef __OHOS__
    struct CachedTensor {
        OH_NNExecutor* ownerExec = nullptr;
        NN_Tensor* tensor        = nullptr;
        size_t bytes             = 0;
        int fd                   = -1;
    };

    struct MirrorSync {
        std::shared_ptr<MNN::plugin::CannBuffer> canonicalBuf;
        NN_Tensor* gearTensor = nullptr;
        size_t bytes          = 0;
    };

    bool findHiaiDevice(size_t& outDeviceId);
    OH_NNExecutor* getOrLoadExecutor(const std::string& omcPath);
    NN_Tensor* bindTensorFromDesc(OH_NNExecutor* exec,
                                  int gearIndex,
                                  NN_TensorDesc* desc,
                                  const std::shared_ptr<MNN::plugin::CannBuffer>& buf,
                                  bool copyInitialHostData,
                                  bool forceDedicatedTensor,
                                  const std::string& label);
    bool rebuildGearWithDedicatedSharedTensors(int gearIndex);

    size_t mDeviceId = 0;
    MNN::plugin::CannModelLoadConfig mConfig;
    std::map<std::string, OH_NNExecutor*> mExecutorsByPath;
    std::vector<OH_NNExecutor*> mGearExecutors;
    std::map<const MNN::plugin::CannBuffer*, CachedTensor> mSharedTensors;
    std::vector<NN_Tensor*> mOwnedTensors;
    std::vector<std::vector<NN_Tensor*>> mGearInputs;
    std::vector<std::vector<NN_Tensor*>> mGearOutputs;
    std::vector<std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>> mBoundInputBufs;
    std::vector<std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>> mBoundOutputBufs;
    std::vector<std::vector<MirrorSync>> mGearMirrorInputs;
    std::vector<bool> mGearUsesFdShare;
    std::vector<bool> mGearTriedDedicatedFallback;
#endif
};

#endif // HARMONY_CANN_PLUGIN_EXECUTOR_HPP_
