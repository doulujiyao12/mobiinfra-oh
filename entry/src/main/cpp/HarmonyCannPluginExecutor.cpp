//
//  HarmonyCannPluginExecutor.cpp
//  Production HarmonyOS NEXT NNRt + CANN Kit executor for MNN OpType_Plugin("CANN").
//
//  Link against: libneural_network_core.so, libhiai_foundation.so, libhilog_ndk.z.so
//

#include "HarmonyCannPluginExecutor.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef __OHOS__
#include <CANNKit/hiai_helper.h>
#include <CANNKit/hiai_options.h>
#include <fcntl.h>
#include <hilog/log.h>
#include <neural_network_runtime/neural_network_core.h>
#include <sys/stat.h>
#include <unistd.h>

#undef LOG_DOMAIN
#define LOG_DOMAIN 0x0000
#undef LOG_TAG
#define LOG_TAG "CannPluginExec"
#define CANN_LOGI(fmt, ...)                                                               \
    do {                                                                                  \
        OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__);         \
    } while (0)
#define CANN_LOGE(fmt, ...)                                                               \
    do {                                                                                  \
        OH_LOG_Print(LOG_APP, LOG_ERROR, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__);        \
    } while (0)
#endif

namespace {

int g_cannDeviceMemoryReusePlan = 2; // HIAI_DEVICE_MEMORY_REUSE_PLAN_HIGH

#ifdef __OHOS__
bool hasSuffix(const std::string& full, const std::string& suffix) {
    if (suffix.empty() || full.size() < suffix.size()) {
        return false;
    }
    return full.compare(full.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool matchTensorName(const std::string& nnName, const std::string& specName) {
    if (nnName.empty() || specName.empty()) {
        return false;
    }
    if (nnName == specName) {
        return true;
    }
    if (hasSuffix(nnName, "/" + specName) || hasSuffix(nnName, ":" + specName)) {
        return true;
    }
    // Some ATC graphs append ":0" to output tensor names
    if (nnName == specName + ":0" || hasSuffix(nnName, "/" + specName + ":0")) {
        return true;
    }
    return false;
}

bool hasSiblingWeightFile(const std::string& omcPath) {
    auto slash = omcPath.rfind('/');
    if (slash == std::string::npos) {
        return false;
    }
    std::string weightPath = omcPath.substr(0, slash) + "/SubGraph_0.weight";
    struct stat st;
    return ::stat(weightPath.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    off_t sz = ::lseek(fd, 0, SEEK_END);
    if (sz <= 0) {
        ::close(fd);
        return false;
    }
    ::lseek(fd, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    size_t total = 0;
    while (total < out.size()) {
        ssize_t n = ::read(fd, out.data() + total, out.size() - total);
        if (n <= 0) {
            ::close(fd);
            out.clear();
            return false;
        }
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
}

int findSpecIndexForNnSlot(const std::string& nnName,
                           size_t nnIdx,
                           const std::vector<MNN::plugin::CannTensorSpec>& specs,
                           const std::vector<bool>& used) {
    // 1. Exact or suffix name match
    if (!nnName.empty()) {
        for (size_t i = 0; i < specs.size(); ++i) {
            if (!used[i] && matchTensorName(nnName, specs[i].name)) {
                return static_cast<int>(i);
            }
        }
    }
    // 2. Fallback to positional index if available
    if (nnIdx < specs.size() && !used[nnIdx]) {
        return static_cast<int>(nnIdx);
    }
    // 3. First unused slot
    for (size_t i = 0; i < specs.size(); ++i) {
        if (!used[i]) {
            return static_cast<int>(i);
        }
    }
    return -1;
}
#endif

} // namespace

void HarmonyCannPluginExecutor::setDeviceMemoryReusePlan(int plan) {
    if (plan < 0 || plan > 2) {
        plan = 2;
    }
    g_cannDeviceMemoryReusePlan = plan;
}

int HarmonyCannPluginExecutor::getDeviceMemoryReusePlan() {
    return g_cannDeviceMemoryReusePlan;
}

#ifdef __OHOS__

bool HarmonyCannPluginExecutor::findHiaiDevice(size_t& outDeviceId) {
    const size_t* allDevices = nullptr;
    uint32_t deviceCount     = 0;
    if (OH_NNDevice_GetAllDevicesID(&allDevices, &deviceCount) != OH_NN_SUCCESS || deviceCount == 0 ||
        allDevices == nullptr) {
        CANN_LOGE("OH_NNDevice_GetAllDevicesID failed");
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

std::shared_ptr<MNN::plugin::CannBuffer> HarmonyCannPluginExecutor::allocBuffer(size_t bytes) {
    if (mDeviceId == 0) {
        findHiaiDevice(mDeviceId);
    }
    // Allocate 64-byte aligned host staging buffer; during bindGearBuffers()
    // ownership migrates into an NNRt-owned ION NN_Tensor buffer (or zero-copy
    // OH_NNTensor_CreateWithFd when buf->fd >= 0).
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
        // Only free host staging memory if NOT migrated to an NN_Tensor or ION fd
        if (b && b->ptr && b->native == nullptr && b->fd < 0) {
            free(b->ptr);
            b->ptr = nullptr;
        }
    });
}

OH_NNExecutor* HarmonyCannPluginExecutor::getOrLoadExecutor(const std::string& omcPath) {
    auto it = mExecutorsByPath.find(omcPath);
    if (it != mExecutorsByPath.end()) {
        return it->second;
    }

    // Prefer ConstructWithOfflineModelFile so external weights (SubGraph_0.weight
    // beside the .omc) are resolved natively by NNRt / HIAI_F.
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

    // Apply CANN Kit options matching HIAIModelManager.cpp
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

    std::printf("[CANN_PLUGIN] Loaded OMC executor: %s (reusePlan=%d)\n", omcPath.c_str(),
                g_cannDeviceMemoryReusePlan);
    std::fflush(stdout);
    mExecutorsByPath[omcPath] = exec;
    return exec;
}

NN_Tensor* HarmonyCannPluginExecutor::createOrReuseTensorFromDesc(
    NN_TensorDesc* desc,
    const std::shared_ptr<MNN::plugin::CannBuffer>& buf,
    bool copyInitialHostData,
    const std::string& label) {
    if (!desc || !buf) {
        return nullptr;
    }
    size_t descBytes = 0;
    OH_NNTensorDesc_GetByteSize(desc, &descBytes);

    // Critical for multi-gear zero-copy KV Cache & past_kv_mask sharing:
    // If this CannBuffer was already bound for an earlier gear with the same
    // byte size, return the EXACT SAME NN_Tensor* handle!
    auto it = mSharedTensors.find(buf.get());
    if (it != mSharedTensors.end() && (descBytes == 0 || it->second.bytes == descBytes)) {
        return it->second.tensor;
    }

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
        std::printf("[CANN_PLUGIN] WARN: tensor '%s' bytes plugin=%zu vs nnrt=%zu\n", label.c_str(), buf->bytes,
                    actualBytes);
        std::fflush(stdout);
    }

    mOwnedTensors.push_back(tensor);
    if (buf->fd < 0 && buf->native == nullptr) {
        void* nnData = OH_NNTensor_GetDataBuffer(tensor);
        if (nnData) {
            const size_t effectiveBytes = actualBytes > 0 ? actualBytes : buf->bytes;
            if (buf->ptr) {
                if (copyInitialHostData && buf->bytes > 0 && effectiveBytes > 0) {
                    const size_t copyN = std::min(buf->bytes, effectiveBytes);
                    ::memcpy(nnData, buf->ptr, copyN);
                }
                free(buf->ptr);
            }
            buf->ptr    = nnData;
            buf->bytes  = effectiveBytes;
            buf->native = tensor;
        }
    }

    CachedTensor cached;
    cached.tensor             = tensor;
    cached.bytes              = actualBytes > 0 ? actualBytes : buf->bytes;
    mSharedTensors[buf.get()] = cached;
    return tensor;
}

bool HarmonyCannPluginExecutor::loadModel(const MNN::plugin::CannModelLoadConfig& config) {
    unload();
    mConfig = config;
    if (!findHiaiDevice(mDeviceId)) {
        return false;
    }
    const size_t numGears = config.gears.size();
    mGearExecutors.resize(numGears, nullptr);
    for (size_t g = 0; g < numGears; ++g) {
        const std::string path = config.gears[g].omcPath.empty() ? config.omcPath : config.gears[g].omcPath;
        if (path.empty()) {
            CANN_LOGE("Gear %{public}zu has empty omcPath", g);
            unload();
            return false;
        }
        OH_NNExecutor* exec = getOrLoadExecutor(path);
        if (!exec) {
            unload();
            return false;
        }
        mGearExecutors[g] = exec;
    }
    mGearInputs.resize(numGears);
    mGearOutputs.resize(numGears);
    return true;
}

bool HarmonyCannPluginExecutor::bindGearBuffers(
    int gearIndex,
    const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>& inputs,
    const std::vector<std::shared_ptr<MNN::plugin::CannBuffer>>& outputs) {
    if (gearIndex < 0 || gearIndex >= static_cast<int>(mConfig.gears.size()) ||
        mGearExecutors[gearIndex] == nullptr) {
        return false;
    }
    OH_NNExecutor* exec = mGearExecutors[gearIndex];
    const auto& gear    = mConfig.gears[gearIndex];

    size_t nnInCount  = 0;
    size_t nnOutCount = 0;
    if (OH_NNExecutor_GetInputCount(exec, &nnInCount) != OH_NN_SUCCESS ||
        OH_NNExecutor_GetOutputCount(exec, &nnOutCount) != OH_NN_SUCCESS) {
        CANN_LOGE("GetInputCount/GetOutputCount failed for gear %{public}d", gearIndex);
        return false;
    }
    if (nnInCount != inputs.size() || nnOutCount != outputs.size() ||
        inputs.size() != gear.inputSpecs.size() || outputs.size() != gear.outputSpecs.size()) {
        CANN_LOGE("IO count mismatch on gear %{public}d: nnrt(%zu,%zu) vs plugin(%zu,%zu)", gearIndex, nnInCount,
                  nnOutCount, inputs.size(), outputs.size());
        std::printf("[CANN_PLUGIN] ERROR: IO count mismatch gear=%d nnrt=(%zu,%zu) plugin=(%zu,%zu)\n", gearIndex,
                    nnInCount, nnOutCount, inputs.size(), outputs.size());
        std::fflush(stdout);
        return false;
    }

    // Bind inputs using authentic executor descriptors with name-based routing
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
        NN_Tensor* t = createOrReuseTensorFromDesc(desc, inputs[pIdx], /*copyInitialHostData=*/true,
                                                   nnName.empty() ? gear.inputSpecs[pIdx].name : nnName);
        OH_NNTensorDesc_Destroy(&desc);
        if (!t) {
            return false;
        }
        mGearInputs[gearIndex][nnIdx] = t;
    }

    // Bind outputs using authentic executor descriptors with name-based routing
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
        NN_Tensor* t  = createOrReuseTensorFromDesc(desc, outputs[pIdx], /*copyInitialHostData=*/false,
                                                    nnName.empty() ? gear.outputSpecs[pIdx].name : nnName);
        OH_NNTensorDesc_Destroy(&desc);
        if (!t) {
            return false;
        }
        mGearOutputs[gearIndex][nnIdx] = t;
    }

    std::printf("[CANN_PLUGIN] Bound gear %d (seq=%d): in=%zu out=%zu sharedTensors=%zu ownedTensors=%zu\n",
                gearIndex, gear.seqLen, nnInCount, nnOutCount, mSharedTensors.size(), mOwnedTensors.size());
    std::fflush(stdout);
    return true;
}

bool HarmonyCannPluginExecutor::execute(int gearIndex) {
    if (gearIndex < 0 || gearIndex >= static_cast<int>(mGearExecutors.size()) ||
        mGearExecutors[gearIndex] == nullptr) {
        return false;
    }
    auto& ins            = mGearInputs[gearIndex];
    auto& outs           = mGearOutputs[gearIndex];
    OH_NN_ReturnCode ret = OH_NNExecutor_RunSync(mGearExecutors[gearIndex], ins.data(), ins.size(), outs.data(),
                                                 outs.size());
    if (ret != OH_NN_SUCCESS) {
        CANN_LOGE("OH_NNExecutor_RunSync failed gear=%{public}d ret=%{public}d", gearIndex, static_cast<int>(ret));
        std::printf("[CANN_PLUGIN] ERROR: RunSync failed gear=%d ret=%d\n", gearIndex, static_cast<int>(ret));
        std::fflush(stdout);
        return false;
    }
    return true;
}

void HarmonyCannPluginExecutor::unload() {
    for (NN_Tensor* t : mOwnedTensors) {
        if (t) {
            OH_NNTensor_Destroy(&t);
        }
    }
    mOwnedTensors.clear();
    mSharedTensors.clear();
    mGearInputs.clear();
    mGearOutputs.clear();
    mGearExecutors.clear();
    for (auto& kv : mExecutorsByPath) {
        if (kv.second) {
            OH_NNExecutor_Destroy(&kv.second);
        }
    }
    mExecutorsByPath.clear();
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
