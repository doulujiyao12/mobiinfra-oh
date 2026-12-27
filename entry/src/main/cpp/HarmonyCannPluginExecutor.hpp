//
//  HarmonyCannPluginExecutor.hpp
//  Production HarmonyOS NEXT implementation of MNN::plugin::ICannPluginExecutor
//  using Neural Network Runtime Kit (OH_NN*) + CANN Kit (libhiai_foundation.so).
//
//  Features:
//    - Supports BOTH single `--dynamic_dims` `.omc` and per-gear `.omc` sets
//      (e.g. Kirin 9030 W8A8 decode seq=1 + prefill seq=64 embedded-weight `.omc`).
//    - Applies CANNKit options matching HIAIModelManager: BandMode NORMAL,
//      ModelDeviceOrder NPU, and DeviceMemoryReusePlan (default HIGH) so multiple
//      LLM chunks coexist without NPU DMA memory exhaustion.
//    - Lazy per-gear loading + single-active-gear eviction (default ON for multi-gear
//      per-gear models): only the active gear's OH_NNExecutor stays resident per chunk
//      (cutting 7-chunk 2-gear peak NPU weight RAM from ~2.73 GB to ~1.36 GB), while
//      persistent ION KV Cache tensors (`past_kv_mask`, `past_k/v`) stay alive across
//      gear switches with zero KV loss.
//    - Uses authentic OH_NNExecutor_Create{Input,Output}TensorDesc descriptors with
//      name-based routing (immune to ATC input/output reordering).
//    - Shares persistent KV states across per-gear executors via OH_NNTensor_GetFd +
//      OH_NNTensor_CreateWithFd (zero-copy ION fd sharing), with automatic dedicated
//      mirror-tensor fallback if a firmware rejects CreateWithFd on RunSync.
//

#ifndef HARMONY_CANN_PLUGIN_EXECUTOR_HPP_
#define HARMONY_CANN_PLUGIN_EXECUTOR_HPP_

#include <MNN/plugin/CannPluginExecutor.hpp>

#ifdef __OHOS__
#include <neural_network_runtime/neural_network_core.h>
#endif

#include <map>
#include <memory>
#include <set>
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

    // When true (default), per-gear multi-OMC chunks load only the active gear's
    // OH_NNExecutor on demand and evict the previous gear's OH_NNExecutor on gear
    // switch while keeping persistent ION KV tensors alive.
    static void setLazyGearMode(bool enabled);
    static bool getLazyGearMode();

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

    struct IoCopyBinding {
        std::shared_ptr<MNN::plugin::CannBuffer> hostBuf;
        NN_Tensor* gearTensor = nullptr;
        size_t bytes          = 0;
    };

    bool findHiaiDevice(size_t& outDeviceId);
    bool isPersistentStateInput(int pluginInputIdx) const;
    OH_NNExecutor* buildExecutorFromPath(const std::string& omcPath);
    OH_NNExecutor* getOrLoadEagerExecutor(const std::string& omcPath);
    NN_Tensor* bindTensorFromDesc(OH_NNExecutor* exec,
                                  int gearIndex,
                                  NN_TensorDesc* desc,
                                  const std::shared_ptr<MNN::plugin::CannBuffer>& buf,
                                  bool isPersistentState,
                                  bool isOutput,
                                  bool copyInitialHostData,
                                  bool forceDedicatedTensor,
                                  const std::string& label);
    bool bindGearInternal(int gearIndex, OH_NNExecutor* exec);
    bool ensureLazyGearLoaded(int gearIndex);
    void evictLazyGear(int gearIndex);
    bool rebuildGearWithDedicatedSharedTensors(int gearIndex);

    size_t mDeviceId       = 0;
    bool mUseLazyPerGear   = false;
    int mActiveLazyGear    = -1;
    MNN::plugin::CannModelLoadConfig mConfig;
    std::set<int> mPersistentStateInputSet;

    // Eager-mode executor pool (path -> exec) and per-gear executor slots
    std::map<std::string, OH_NNExecutor*> mExecutorsByPath;
    std::vector<OH_NNExecutor*> mGearExecutors;

    // Persistent ION KV tensors (alive until unload(), immune to gear eviction)
    std::map<const MNN::plugin::CannBuffer*, CachedTensor> mSharedTensors;
    std::vector<NN_Tensor*> mPersistentTensors;

    // Per-gear temporary NN_Tensors (destroyed on evictLazyGear() or unload())
    std::vector<std::vector<NN_Tensor*>> mGearOwnedTensors;
    std::vector<std::vector<NN_Tensor*>> mGearInputs;
    std::vector<std::vector<NN_Tensor*>> mGearOutputs;
    std::vector<std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>> mBoundInputBufs;
    std::vector<std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>> mBoundOutputBufs;
    std::vector<std::vector<MirrorSync>> mGearMirrorInputs;
    std::vector<std::vector<IoCopyBinding>> mGearInputCopies;
    std::vector<std::vector<IoCopyBinding>> mGearOutputCopies;
    std::vector<bool> mGearUsesFdShare;
    std::vector<bool> mGearTriedDedicatedFallback;
#endif
};

#endif // HARMONY_CANN_PLUGIN_EXECUTOR_HPP_
