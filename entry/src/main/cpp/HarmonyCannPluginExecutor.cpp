//
//  HarmonyCannPluginExecutor.cpp
//  Production HarmonyOS NEXT NNRt + CANNKit executor for MNN OpType_Plugin("CANN").
//

#include "HarmonyCannPluginExecutor.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>

static int g_cannDeviceMemoryReusePlan = 2; // HIGH (matches HIAIModelManager default)
static bool g_cannLazyGearMode         = true;

void HarmonyCannPluginExecutor::setDeviceMemoryReusePlan(int plan) {
    if (plan < 0 || plan > 2) {
        plan = 2;
    }
    g_cannDeviceMemoryReusePlan = plan;
}

int HarmonyCannPluginExecutor::getDeviceMemoryReusePlan() {
    return g_cannDeviceMemoryReusePlan;
}

void HarmonyCannPluginExecutor::setLazyGearMode(bool enabled) {
    g_cannLazyGearMode = enabled;
}

bool HarmonyCannPluginExecutor::getLazyGearMode() {
    return g_cannLazyGearMode;
}

#ifdef __OHOS__
#include <hiai_foundation/hiai_options.h>
#include <hilog/log.h>
#include <neural_network_runtime/neural_network_runtime.h>

#define CANN_LOG_DOMAIN 0x0001
#define CANN_LOG_TAG "MNN_CANN"
#define CANN_LOGI(...) OH_LOG_Print(LOG_APP, LOG_INFO, CANN_LOG_DOMAIN, CANN_LOG_TAG, __VA_ARGS__)
#define CANN_LOGW(...) OH_LOG_Print(LOG_APP, LOG_WARN, CANN_LOG_DOMAIN, CANN_LOG_TAG, __VA_ARGS__)
#define CANN_LOGE(...) OH_LOG_Print(LOG_APP, LOG_ERROR, CANN_LOG_DOMAIN, CANN_LOG_TAG, __VA_ARGS__)

namespace {

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.good()) {
        return false;
    }
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return ifs.read(reinterpret_cast<char*>(out.data()), sz).good();
}

bool hasSiblingWeightFile(const std::string& omcPath) {
    const size_t slash = omcPath.find_last_of("/\\");
    const std::string dir = (slash == std::string::npos) ? "." : omcPath.substr(0, slash);
    std::ifstream ifs(dir + "/SubGraph_0.weight", std::ios::binary);
    return ifs.good();
}

int findSpecIndexForNnSlot(const std::string& nnName,
                           size_t nnIdx,
                           const std::vector<MNN::plugin::CannTensorSpec>& specs,
                           const std::vector<bool>& used) {
    if (!nnName.empty()) {
        for (size_t i = 0; i < specs.size(); ++i) {
            if (!used[i] && specs[i].name == nnName) {
                return static_cast<int>(i);
            }
        }
        const size_t colon = nnName.find(':');
        if (colon != std::string::npos) {
            const std::string stripped = nnName.substr(0, colon);
            for (size_t i = 0; i < specs.size(); ++i) {
                if (!used[i] && specs[i].name == stripped) {
                    return static_cast<int>(i);
                }
            }
        }
        for (size_t i = 0; i < specs.size(); ++i) {
            if (!used[i] && !specs[i].name.empty() && nnName.find(specs[i].name) != std::string::npos) {
                return static_cast<int>(i);
            }
        }
    }
    if (nnIdx < specs.size() && !used[nnIdx]) {
        return static_cast<int>(nnIdx);
    }
    for (size_t i = 0; i < specs.size(); ++i) {
        if (!used[i]) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace

bool HarmonyCannPluginExecutor::findHiaiDevice(size_t& outDeviceId) {
    const size_t* allDevices = nullptr;
    uint32_t deviceCount     = 0;
    OH_NN_ReturnCode ret     = OH_NNDevice_GetAllDevicesID(&allDevices, &deviceCount);
    if (ret != OH_NN_SUCCESS || allDevices == nullptr || deviceCount == 0) {
        CANN_LOGE("OH_NNDevice_GetAllDevicesID failed: ret=%{public}d count=%{public}u", static_cast<int>(ret),
                  deviceCount);
        return false;
    }
    for (uint32_t i = 0; i < deviceCount; ++i) {
        const char* name = nullptr;
        if (OH_NNDevice_GetName(allDevices[i], &name) == OH_NN_SUCCESS && name != nullptr) {
            if (std::string(name) == "HIAI_F") {
                outDeviceId = allDevices[i];
                CANN_LOGI("Selected HIAI_F device id=%{public}zu", outDeviceId);
                return true;
            }
        }
    }
    CANN_LOGE("No HIAI_F device found among %{public}u NNRt devices", deviceCount);
    return false;
}

bool HarmonyCannPluginExecutor::isPersistentStateInput(int pluginInputIdx) const {
    return mPersistentStateInputSet.find(pluginInputIdx) != mPersistentStateInputSet.end();
}

std::shared_ptr<MNN::plugin::CannBuffer> HarmonyCannPluginExecutor::allocBuffer(size_t bytes) {
    if (mDeviceId == 0) {
        findHiaiDevice(mDeviceId);
    }
    auto buf   = std::make_shared<MNN::plugin::CannBuffer>();
    buf->bytes = bytes;
    void* mem  = nullptr;
    if (posix_memalign(&mem, 64, bytes > 0 ? bytes : 64) != 0 || mem == nullptr) {
        return nullptr;
    }
    if (bytes > 0) {
        ::memset(mem, 0, bytes);
    }
    buf->ptr = mem;
    return std::shared_ptr<MNN::plugin::CannBuffer>(buf.get(), [buf](MNN::plugin::CannBuffer* b) {
        if (b && b->ptr && b->native == nullptr && b->fd < 0) {
            free(b->ptr);
            b->ptr = nullptr;
        }
    });
}

OH_NNExecutor* HarmonyCannPluginExecutor::buildExecutorFromPath(const std::string& omcPath) {
    std::vector<uint8_t> fallbackBuf;
    OH_NNCompilation* comp = OH_NNCompilation_ConstructWithOfflineModelFile(omcPath.c_str());
    if (!comp && !hasSiblingWeightFile(omcPath)) {
        if (readFileBytes(omcPath, fallbackBuf)) {
            comp = OH_NNCompilation_ConstructWithOfflineModelBuffer(fallbackBuf.data(), fallbackBuf.size());
        }
    }
    if (!comp) {
        CANN_LOGE("Failed to construct OH_NNCompilation for %{public}s", omcPath.c_str());
        std::printf("[CANN_PLUGIN] ERROR: ConstructWithOfflineModelFile failed: %s\n", omcPath.c_str());
        std::fflush(stdout);
        return nullptr;
    }

    OH_NN_ReturnCode ret = OH_NNCompilation_SetDevice(comp, mDeviceId);
    if (ret != OH_NN_SUCCESS) {
        CANN_LOGE("OH_NNCompilation_SetDevice failed ret=%{public}d", static_cast<int>(ret));
        OH_NNCompilation_Destroy(&comp);
        return nullptr;
    }

    ret = HMS_HiAIOptions_SetBandMode(comp, HiAI_BandMode::HIAI_BANDMODE_NORMAL);
    if (ret == OH_NN_SUCCESS) {
        std::vector<HiAI_ExecuteDevice> devices {HiAI_ExecuteDevice::HIAI_EXECUTE_DEVICE_NPU};
        HMS_HiAIOptions_SetModelDeviceOrder(comp, devices.data(), devices.size());
    }
    {
        HiAI_DeviceMemoryReusePlan plan = HIAI_DEVICE_MEMORY_REUSE_PLAN_UNSET;
        if (g_cannDeviceMemoryReusePlan == 1) {
            plan = HIAI_DEVICE_MEMORY_REUSE_PLAN_LOW;
        } else if (g_cannDeviceMemoryReusePlan == 2) {
            plan = HIAI_DEVICE_MEMORY_REUSE_PLAN_HIGH;
        }
        OH_NN_ReturnCode mrRet = HMS_HiAIOptions_SetDeviceMemoryReusePlan(comp, plan);
        CANN_LOGI("SetDeviceMemoryReusePlan(%{public}d) ret=%{public}d", g_cannDeviceMemoryReusePlan,
                  static_cast<int>(mrRet));
    }

    ret = OH_NNCompilation_Build(comp);
    if (ret != OH_NN_SUCCESS) {
        CANN_LOGE("OH_NNCompilation_Build failed ret=%{public}d path=%{public}s", static_cast<int>(ret),
                  omcPath.c_str());
        std::printf("[CANN_PLUGIN] ERROR: OH_NNCompilation_Build failed ret=%d path=%s\n", static_cast<int>(ret),
                    omcPath.c_str());
        std::fflush(stdout);
        OH_NNCompilation_Destroy(&comp);
        return nullptr;
    }

    OH_NNExecutor* exec = OH_NNExecutor_Construct(comp);
    OH_NNCompilation_Destroy(&comp);
    if (!exec) {
        CANN_LOGE("OH_NNExecutor_Construct failed path=%{public}s", omcPath.c_str());
        return nullptr;
    }

    std::printf("[CANN_PLUGIN] Loaded OMC executor: %s (reusePlan=%d lazy=%d)\n", omcPath.c_str(),
                g_cannDeviceMemoryReusePlan, mUseLazyPerGear ? 1 : 0);
    std::fflush(stdout);
    return exec;
}

OH_NNExecutor* HarmonyCannPluginExecutor::getOrLoadEagerExecutor(const std::string& omcPath) {
    auto it = mExecutorsByPath.find(omcPath);
    if (it != mExecutorsByPath.end()) {
        return it->second;
    }
    OH_NNExecutor* exec = buildExecutorFromPath(omcPath);
    if (exec) {
        mExecutorsByPath[omcPath] = exec;
    }
    return exec;
}

NN_Tensor* HarmonyCannPluginExecutor::bindTensorFromDesc(
    OH_NNExecutor* exec,
    int gearIndex,
    NN_TensorDesc* desc,
    const std::shared_ptr<MNN::plugin::CannBuffer>& buf,
    bool isPersistentState,
    bool isOutput,
    bool copyInitialHostData,
    bool forceDedicatedTensor,
    const std::string& label) {
    if (!desc || !buf) {
        return nullptr;
    }
    size_t descBytes = 0;
    OH_NNTensorDesc_GetByteSize(desc, &descBytes);

    // 1. In lazy per-gear mode, non-persistent external I/O and delta outputs keep
    //    their stable host buffers (`buf->ptr`) so CannOmcPlugin's staging views never
    //    dangle when a gear is evicted. We allocate a per-gear NN_Tensor and sync it.
    if (mUseLazyPerGear && !isPersistentState) {
        NN_Tensor* tensor = OH_NNTensor_Create(mDeviceId, desc);
        if (!tensor) {
            CANN_LOGE("OH_NNTensor_Create(lazy-io) failed for %{public}s (bytes=%{public}zu)", label.c_str(),
                      descBytes);
            return nullptr;
        }
        size_t actualBytes = 0;
        OH_NNTensor_GetSize(tensor, &actualBytes);
        const size_t effectiveBytes = actualBytes > 0 ? actualBytes : (descBytes > 0 ? descBytes : buf->bytes);

        // If NNRt output (e.g. FP32 new_k/v vs initial FP16 allocation) is larger than
        // buf->bytes, grow the host buffer cleanly so CannOmcPlugin sees exact bytes.
        if (isOutput && effectiveBytes > buf->bytes && buf->native == nullptr && buf->fd < 0) {
            void* newMem = nullptr;
            if (posix_memalign(&newMem, 64, effectiveBytes) != 0 || newMem == nullptr) {
                OH_NNTensor_Destroy(&tensor);
                return nullptr;
            }
            ::memset(newMem, 0, effectiveBytes);
            if (buf->ptr) {
                free(buf->ptr);
            }
            buf->ptr   = newMem;
            buf->bytes = effectiveBytes;
            std::printf("[CANN_PLUGIN] INFO: lazy output '%s' buffer grown -> nnrt=%zu\n", label.c_str(),
                        effectiveBytes);
            std::fflush(stdout);
        }

        mGearOwnedTensors[gearIndex].push_back(tensor);
        IoCopyBinding io;
        io.hostBuf    = buf;
        io.gearTensor = tensor;
        io.bytes      = effectiveBytes;
        if (isOutput) {
            mGearOutputCopies[gearIndex].push_back(io);
        } else {
            mGearInputCopies[gearIndex].push_back(io);
        }
        return tensor;
    }

    // 2. Persistent state buffers (`past_kv_mask`, `past_k/v`) or eager-mode buffers:
    //    Check whether this CannBuffer already owns a canonical ION NN_Tensor.
    auto it = mSharedTensors.find(buf.get());
    if (it != mSharedTensors.end() && (descBytes == 0 || it->second.bytes == descBytes)) {
        // Case A: Same live executor (single `--dynamic_dims` `.omc`) -> reuse directly
        if (it->second.ownerExec != nullptr && it->second.ownerExec == exec) {
            return it->second.tensor;
        }
        // Case B: Different per-gear OH_NNExecutor (or reloaded executor after eviction) ->
        //         First try zero-copy ION fd sharing via OH_NNTensor_CreateWithFd;
        //         fall back to dedicated mirror tensor if forceDedicatedTensor or CreateWithFd fails.
        if (!forceDedicatedTensor && it->second.fd >= 0) {
            const size_t mapBytes = descBytes > 0 ? descBytes : it->second.bytes;
            NN_Tensor* fdTensor   = OH_NNTensor_CreateWithFd(mDeviceId, desc, it->second.fd, mapBytes, 0);
            if (fdTensor != nullptr) {
                mGearOwnedTensors[gearIndex].push_back(fdTensor);
                mGearUsesFdShare[gearIndex] = true;
                return fdTensor;
            }
            std::printf("[CANN_PLUGIN] WARN: CreateWithFd failed for '%s' (fd=%d), using mirror tensor\n",
                        label.c_str(), it->second.fd);
            std::fflush(stdout);
        }

        NN_Tensor* mirrorTensor = OH_NNTensor_Create(mDeviceId, desc);
        if (!mirrorTensor) {
            CANN_LOGE("OH_NNTensor_Create(mirror) failed for %{public}s", label.c_str());
            return nullptr;
        }
        size_t mirrorBytes = 0;
        OH_NNTensor_GetSize(mirrorTensor, &mirrorBytes);
        mGearOwnedTensors[gearIndex].push_back(mirrorTensor);
        MirrorSync ms;
        ms.canonicalBuf = buf;
        ms.gearTensor   = mirrorTensor;
        ms.bytes        = mirrorBytes > 0 ? mirrorBytes : buf->bytes;
        mGearMirrorInputs[gearIndex].push_back(ms);
        return mirrorTensor;
    }

    // First-time canonical ION tensor creation for this CannBuffer
    NN_Tensor* tensor = nullptr;
    if (buf->fd >= 0) {
        const size_t mapBytes = descBytes > 0 ? descBytes : buf->bytes;
        tensor                = OH_NNTensor_CreateWithFd(mDeviceId, desc, buf->fd, mapBytes, 0);
    } else {
        tensor = OH_NNTensor_Create(mDeviceId, desc);
    }
    if (!tensor) {
        CANN_LOGE("OH_NNTensor_Create failed for %{public}s (bytes=%{public}zu)", label.c_str(), descBytes);
        return nullptr;
    }

    size_t actualBytes = 0;
    OH_NNTensor_GetSize(tensor, &actualBytes);
    if (buf->bytes > 0 && actualBytes > 0 && buf->bytes != actualBytes) {
        CANN_LOGI("Tensor %{public}s byte size adjusted: plugin=%{public}zu nnrt=%{public}zu", label.c_str(),
                  buf->bytes, actualBytes);
        std::printf("[CANN_PLUGIN] INFO: tensor '%s' bytes plugin=%zu -> nnrt=%zu\n", label.c_str(), buf->bytes,
                    actualBytes);
        std::fflush(stdout);
    }

    int tensorFd = -1;
    if (OH_NNTensor_GetFd(tensor, &tensorFd) != OH_NN_SUCCESS) {
        tensorFd = -1;
    }

    // Canonical persistent tensors live in mPersistentTensors (never destroyed on gear eviction)
    mPersistentTensors.push_back(tensor);
    if (buf->fd < 0 && buf->native == nullptr) {
        void* nnData = OH_NNTensor_GetDataBuffer(tensor);
        if (nnData) {
            const size_t effectiveBytes = actualBytes > 0 ? actualBytes : buf->bytes;
            if (buf->ptr) {
                if (copyInitialHostData && buf->bytes > 0 && effectiveBytes > 0) {
                    const size_t copyN = std::min(buf->bytes, effectiveBytes);
                    ::memcpy(nnData, buf->ptr, copyN);
                    if (effectiveBytes > copyN) {
                        ::memset(static_cast<uint8_t*>(nnData) + copyN, 0, effectiveBytes - copyN);
                    }
                }
                free(buf->ptr);
            }
            buf->ptr    = nnData;
            buf->bytes  = effectiveBytes;
            buf->fd     = tensorFd;
            buf->native = tensor;
        }
    }

    CachedTensor ct;
    ct.ownerExec            = exec;
    ct.tensor               = tensor;
    ct.bytes                = actualBytes > 0 ? actualBytes : descBytes;
    ct.fd                   = tensorFd;
    mSharedTensors[buf.get()] = ct;
    return tensor;
}

bool HarmonyCannPluginExecutor::loadModel(const MNN::plugin::CannModelLoadConfig& config) {
    unload();
    mConfig = config;
    if (mConfig.gears.empty()) {
        CANN_LOGE("CannModelLoadConfig has zero gears");
        return false;
    }
    if (!findHiaiDevice(mDeviceId)) {
        return false;
    }

    mPersistentStateInputSet.clear();
    if (mConfig.maskInputIndex >= 0) {
        mPersistentStateInputSet.insert(mConfig.maskInputIndex);
    }
    for (int32_t idx : mConfig.stateInputIndices) {
        if (idx >= 0) {
            mPersistentStateInputSet.insert(idx);
        }
    }

    const size_t nGears = mConfig.gears.size();
    std::set<std::string> distinctPaths;
    for (size_t g = 0; g < nGears; ++g) {
        const std::string& p = !mConfig.gears[g].omcPath.empty() ? mConfig.gears[g].omcPath : mConfig.omcPath;
        if (p.empty()) {
            CANN_LOGE("Gear %{public}zu has empty omcPath", g);
            return false;
        }
        distinctPaths.insert(p);
    }

    // Activate lazy per-gear eviction when configured AND multiple distinct `.omc` files exist
    mUseLazyPerGear = g_cannLazyGearMode && (distinctPaths.size() > 1);
    mActiveLazyGear = -1;

    mGearExecutors.assign(nGears, nullptr);
    mGearOwnedTensors.assign(nGears, {});
    mGearInputs.assign(nGears, {});
    mGearOutputs.assign(nGears, {});
    mBoundInputBufs.assign(nGears, {});
    mBoundOutputBufs.assign(nGears, {});
    mGearMirrorInputs.assign(nGears, {});
    mGearInputCopies.assign(nGears, {});
    mGearOutputCopies.assign(nGears, {});
    mGearUsesFdShare.assign(nGears, false);
    mGearTriedDedicatedFallback.assign(nGears, false);

    if (mUseLazyPerGear) {
        std::printf("[CANN_PLUGIN] Configured lazy per-gear mode (%zu gears, %zu distinct OMCs)\n", nGears,
                    distinctPaths.size());
        std::fflush(stdout);
        return true;
    }

    // Eager mode (single `--dynamic_dims` OMC or lazy disabled): load all executors up front
    for (size_t g = 0; g < nGears; ++g) {
        const std::string& p = !mConfig.gears[g].omcPath.empty() ? mConfig.gears[g].omcPath : mConfig.omcPath;
        OH_NNExecutor* exec  = getOrLoadEagerExecutor(p);
        if (!exec) {
            unload();
            return false;
        }
        mGearExecutors[g] = exec;
    }
    return true;
}

bool HarmonyCannPluginExecutor::bindGearInternal(int gearIndex, OH_NNExecutor* exec) {
    if (!exec || gearIndex < 0 || gearIndex >= static_cast<int>(mConfig.gears.size())) {
        return false;
    }
    const auto& gear    = mConfig.gears[gearIndex];
    const auto& inputs  = mBoundInputBufs[gearIndex];
    const auto& outputs = mBoundOutputBufs[gearIndex];

    size_t nnInCount  = 0;
    size_t nnOutCount = 0;
    if (OH_NNExecutor_GetInputCount(exec, &nnInCount) != OH_NN_SUCCESS ||
        OH_NNExecutor_GetOutputCount(exec, &nnOutCount) != OH_NN_SUCCESS) {
        CANN_LOGE("Failed to query executor I/O counts for gear %{public}d", gearIndex);
        return false;
    }
    if (nnInCount != inputs.size() || nnOutCount != outputs.size()) {
        CANN_LOGE("Gear %{public}d I/O count mismatch: nnrt=(%{public}zu,%{public}zu) plugin=(%{public}zu,%{public}zu)",
                  gearIndex, nnInCount, nnOutCount, inputs.size(), outputs.size());
        std::printf("[CANN_PLUGIN] ERROR: Gear %d I/O count mismatch nnrt=(%zu,%zu) plugin=(%zu,%zu)\n", gearIndex,
                    nnInCount, nnOutCount, inputs.size(), outputs.size());
        std::fflush(stdout);
        return false;
    }

    mGearMirrorInputs[gearIndex].clear();
    mGearInputCopies[gearIndex].clear();
    mGearOutputCopies[gearIndex].clear();
    mGearUsesFdShare[gearIndex]            = false;
    mGearTriedDedicatedFallback[gearIndex] = false;

    mGearInputs[gearIndex].assign(nnInCount, nullptr);
    std::vector<bool> inUsed(inputs.size(), false);
    for (size_t nnIdx = 0; nnIdx < nnInCount; ++nnIdx) {
        NN_TensorDesc* desc = OH_NNExecutor_CreateInputTensorDesc(exec, nnIdx);
        if (!desc) {
            return false;
        }
        const char* rawName = nullptr;
        std::string nnName;
        if (OH_NNTensorDesc_GetName(desc, &rawName) == OH_NN_SUCCESS && rawName != nullptr) {
            nnName = rawName;
        }
        const int pIdx = findSpecIndexForNnSlot(nnName, nnIdx, gear.inputSpecs, inUsed);
        if (pIdx < 0) {
            OH_NNTensorDesc_Destroy(&desc);
            return false;
        }
        inUsed[pIdx] = true;
        const bool isPersistent = isPersistentStateInput(pIdx);
        NN_Tensor* t = bindTensorFromDesc(exec, gearIndex, desc, inputs[pIdx], isPersistent, /*isOutput=*/false,
                                          /*copyInitialHostData=*/true, /*forceDedicatedTensor=*/false,
                                          nnName.empty() ? gear.inputSpecs[pIdx].name : nnName);
        OH_NNTensorDesc_Destroy(&desc);
        if (!t) {
            return false;
        }
        mGearInputs[gearIndex][nnIdx] = t;
    }

    mGearOutputs[gearIndex].assign(nnOutCount, nullptr);
    std::vector<bool> outUsed(outputs.size(), false);
    for (size_t nnIdx = 0; nnIdx < nnOutCount; ++nnIdx) {
        NN_TensorDesc* desc = OH_NNExecutor_CreateOutputTensorDesc(exec, nnIdx);
        if (!desc) {
            return false;
        }
        const char* rawName = nullptr;
        std::string nnName;
        if (OH_NNTensorDesc_GetName(desc, &rawName) == OH_NN_SUCCESS && rawName != nullptr) {
            nnName = rawName;
        }
        const int pIdx = findSpecIndexForNnSlot(nnName, nnIdx, gear.outputSpecs, outUsed);
        if (pIdx < 0) {
            OH_NNTensorDesc_Destroy(&desc);
            return false;
        }
        outUsed[pIdx] = true;
        NN_Tensor* t  = bindTensorFromDesc(exec, gearIndex, desc, outputs[pIdx], /*isPersistentState=*/false,
                                           /*isOutput=*/true, /*copyInitialHostData=*/false,
                                           /*forceDedicatedTensor=*/false,
                                           nnName.empty() ? gear.outputSpecs[pIdx].name : nnName);
        OH_NNTensorDesc_Destroy(&desc);
        if (!t) {
            return false;
        }
        mGearOutputs[gearIndex][nnIdx] = t;
    }

    std::printf("[CANN_PLUGIN] Bound gear %d (seq=%d lazy=%d): in=%zu out=%zu fdShare=%d mirror=%zu ioCopy=(%zu,%zu) persistent=%zu\n",
                gearIndex, gear.seqLen, mUseLazyPerGear ? 1 : 0, nnInCount, nnOutCount,
                mGearUsesFdShare[gearIndex] ? 1 : 0, mGearMirrorInputs[gearIndex].size(),
                mGearInputCopies[gearIndex].size(), mGearOutputCopies[gearIndex].size(),
                mPersistentTensors.size());
    std::fflush(stdout);
    return true;
}

bool HarmonyCannPluginExecutor::bindGearBuffers(
    int gearIndex,
    const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>& inputs,
    const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>& outputs) {
    if (gearIndex < 0 || gearIndex >= static_cast<int>(mConfig.gears.size())) {
        return false;
    }
    mBoundInputBufs[gearIndex]  = inputs;
    mBoundOutputBufs[gearIndex] = outputs;

    if (mUseLazyPerGear) {
        // Defer OH_NNExecutor construction & NN_Tensor binding until first execute(gearIndex)
        return true;
    }
    return bindGearInternal(gearIndex, mGearExecutors[gearIndex]);
}

void HarmonyCannPluginExecutor::evictLazyGear(int gearIndex) {
    if (gearIndex < 0 || gearIndex >= static_cast<int>(mGearExecutors.size())) {
        return;
    }
    // Destroy gear-local NN_Tensors first (persistent KV tensors stay alive!)
    for (NN_Tensor* t : mGearOwnedTensors[gearIndex]) {
        if (t) {
            OH_NNTensor_Destroy(&t);
        }
    }
    mGearOwnedTensors[gearIndex].clear();
    mGearInputs[gearIndex].clear();
    mGearOutputs[gearIndex].clear();
    mGearMirrorInputs[gearIndex].clear();
    mGearInputCopies[gearIndex].clear();
    mGearOutputCopies[gearIndex].clear();
    mGearUsesFdShare[gearIndex]            = false;
    mGearTriedDedicatedFallback[gearIndex] = false;

    OH_NNExecutor* oldExec = mGearExecutors[gearIndex];
    if (oldExec) {
        // Prevent pointer-reuse ABA on any persistent tensor that originally came from oldExec
        for (auto& kv : mSharedTensors) {
            if (kv.second.ownerExec == oldExec) {
                kv.second.ownerExec = nullptr;
            }
        }
        OH_NNExecutor_Destroy(&oldExec);
        mGearExecutors[gearIndex] = nullptr;
        std::printf("[CANN_PLUGIN] Evicted inactive gear %d (seq=%d) to reclaim NPU weight memory\n",
                    gearIndex, mConfig.gears[gearIndex].seqLen);
        std::fflush(stdout);
    }
    if (mActiveLazyGear == gearIndex) {
        mActiveLazyGear = -1;
    }
}

bool HarmonyCannPluginExecutor::ensureLazyGearLoaded(int gearIndex) {
    if (!mUseLazyPerGear) {
        return mGearExecutors[gearIndex] != nullptr;
    }
    if (mActiveLazyGear == gearIndex && mGearExecutors[gearIndex] != nullptr) {
        return true;
    }
    if (mActiveLazyGear >= 0) {
        evictLazyGear(mActiveLazyGear);
    }
    const std::string& p =
        !mConfig.gears[gearIndex].omcPath.empty() ? mConfig.gears[gearIndex].omcPath : mConfig.omcPath;
    OH_NNExecutor* exec = buildExecutorFromPath(p);
    if (!exec) {
        return false;
    }
    mGearExecutors[gearIndex] = exec;
    if (!bindGearInternal(gearIndex, exec)) {
        evictLazyGear(gearIndex);
        return false;
    }
    mActiveLazyGear = gearIndex;
    return true;
}

bool HarmonyCannPluginExecutor::rebuildGearWithDedicatedSharedTensors(int gearIndex) {
    OH_NNExecutor* exec = mGearExecutors[gearIndex];
    const auto& gear    = mConfig.gears[gearIndex];
    const auto& inputs  = mBoundInputBufs[gearIndex];
    size_t nnInCount    = mGearInputs[gearIndex].size();

    mGearMirrorInputs[gearIndex].clear();
    mGearUsesFdShare[gearIndex] = false;
    std::vector<bool> inUsed(inputs.size(), false);
    for (size_t nnIdx = 0; nnIdx < nnInCount; ++nnIdx) {
        NN_TensorDesc* desc = OH_NNExecutor_CreateInputTensorDesc(exec, nnIdx);
        if (!desc) {
            return false;
        }
        const char* rawName = nullptr;
        std::string nnName;
        if (OH_NNTensorDesc_GetName(desc, &rawName) == OH_NN_SUCCESS && rawName != nullptr) {
            nnName = rawName;
        }
        const int pIdx = findSpecIndexForNnSlot(nnName, nnIdx, gear.inputSpecs, inUsed);
        if (pIdx < 0) {
            OH_NNTensorDesc_Destroy(&desc);
            return false;
        }
        inUsed[pIdx] = true;
        auto it      = mSharedTensors.find(inputs[pIdx].get());
        if (it != mSharedTensors.end() && it->second.ownerExec != exec) {
            NN_Tensor* t = bindTensorFromDesc(exec, gearIndex, desc, inputs[pIdx],
                                              /*isPersistentState=*/true, /*isOutput=*/false,
                                              /*copyInitialHostData=*/true, /*forceDedicatedTensor=*/true,
                                              nnName.empty() ? gear.inputSpecs[pIdx].name : nnName);
            OH_NNTensorDesc_Destroy(&desc);
            if (!t) {
                return false;
            }
            mGearInputs[gearIndex][nnIdx] = t;
        } else {
            OH_NNTensorDesc_Destroy(&desc);
        }
    }
    std::printf("[CANN_PLUGIN] Rebuilt gear %d with %zu dedicated mirror KV tensors\n", gearIndex,
                mGearMirrorInputs[gearIndex].size());
    std::fflush(stdout);
    return true;
}

bool HarmonyCannPluginExecutor::execute(int gearIndex) {
    if (gearIndex < 0 || gearIndex >= static_cast<int>(mGearExecutors.size())) {
        return false;
    }
    if (!ensureLazyGearLoaded(gearIndex)) {
        return false;
    }

    auto syncInputs = [&]() {
        for (const auto& io : mGearInputCopies[gearIndex]) {
            if (io.hostBuf && io.hostBuf->ptr && io.gearTensor) {
                void* dst = OH_NNTensor_GetDataBuffer(io.gearTensor);
                if (dst && io.bytes > 0) {
                    const size_t n = std::min(io.bytes, io.hostBuf->bytes);
                    ::memcpy(dst, io.hostBuf->ptr, n);
                }
            }
        }
        for (const auto& ms : mGearMirrorInputs[gearIndex]) {
            if (ms.canonicalBuf && ms.canonicalBuf->ptr && ms.gearTensor) {
                void* dst = OH_NNTensor_GetDataBuffer(ms.gearTensor);
                if (dst && ms.bytes > 0) {
                    const size_t n = std::min(ms.bytes, ms.canonicalBuf->bytes);
                    ::memcpy(dst, ms.canonicalBuf->ptr, n);
                }
            }
        }
    };

    syncInputs();
    auto& ins            = mGearInputs[gearIndex];
    auto& outs           = mGearOutputs[gearIndex];
    OH_NN_ReturnCode ret = OH_NNExecutor_RunSync(mGearExecutors[gearIndex], ins.data(), ins.size(), outs.data(),
                                                 outs.size());
    if (ret != OH_NN_SUCCESS && mGearUsesFdShare[gearIndex] && !mGearTriedDedicatedFallback[gearIndex]) {
        mGearTriedDedicatedFallback[gearIndex] = true;
        std::printf("[CANN_PLUGIN] WARN: RunSync gear=%d failed ret=%d with CreateWithFd; retrying with dedicated KV tensors\n",
                    gearIndex, static_cast<int>(ret));
        std::fflush(stdout);
        if (rebuildGearWithDedicatedSharedTensors(gearIndex)) {
            syncInputs();
            ret = OH_NNExecutor_RunSync(mGearExecutors[gearIndex], ins.data(), ins.size(), outs.data(), outs.size());
        }
    }
    if (ret != OH_NN_SUCCESS) {
        CANN_LOGE("OH_NNExecutor_RunSync failed gear=%{public}d ret=%{public}d", gearIndex, static_cast<int>(ret));
        std::printf("[CANN_PLUGIN] ERROR: RunSync failed gear=%d ret=%d\n", gearIndex, static_cast<int>(ret));
        std::fflush(stdout);
        return false;
    }

    for (const auto& io : mGearOutputCopies[gearIndex]) {
        if (io.hostBuf && io.hostBuf->ptr && io.gearTensor) {
            void* src = OH_NNTensor_GetDataBuffer(io.gearTensor);
            if (src && io.bytes > 0) {
                const size_t n = std::min(io.bytes, io.hostBuf->bytes);
                ::memcpy(io.hostBuf->ptr, src, n);
            }
        }
    }
    return true;
}

void HarmonyCannPluginExecutor::unload() {
    for (size_t g = 0; g < mGearOwnedTensors.size(); ++g) {
        for (NN_Tensor* t : mGearOwnedTensors[g]) {
            if (t) {
                OH_NNTensor_Destroy(&t);
            }
        }
    }
    mGearOwnedTensors.clear();

    for (NN_Tensor* t : mPersistentTensors) {
        if (t) {
            OH_NNTensor_Destroy(&t);
        }
    }
    mPersistentTensors.clear();
    mSharedTensors.clear();
    mGearInputs.clear();
    mGearOutputs.clear();
    mBoundInputBufs.clear();
    mBoundOutputBufs.clear();
    mGearMirrorInputs.clear();
    mGearInputCopies.clear();
    mGearOutputCopies.clear();
    mGearUsesFdShare.clear();
    mGearTriedDedicatedFallback.clear();

    if (mUseLazyPerGear) {
        for (OH_NNExecutor*& exec : mGearExecutors) {
            if (exec) {
                OH_NNExecutor_Destroy(&exec);
            }
        }
    }
    mGearExecutors.clear();

    for (auto& kv : mExecutorsByPath) {
        if (kv.second) {
            OH_NNExecutor_Destroy(&kv.second);
        }
    }
    mExecutorsByPath.clear();
    mActiveLazyGear = -1;
    mUseLazyPerGear = false;
}

#else

std::shared_ptr<MNN::plugin::CannBuffer> HarmonyCannPluginExecutor::allocBuffer(size_t) { return nullptr; }
bool HarmonyCannPluginExecutor::loadModel(const MNN::plugin::CannModelLoadConfig&) { return false; }
bool HarmonyCannPluginExecutor::bindGearBuffers(int,
                                                const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>&,
                                                const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>&) {
    return false;
}
bool HarmonyCannPluginExecutor::execute(int) { return false; }
void HarmonyCannPluginExecutor::unload() {}

#endif
