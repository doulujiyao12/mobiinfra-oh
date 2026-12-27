//
//  CannLlmPluginBridge.cpp
//  HarmonyOS NEXT DevEco app integration bridge for CANN `.omc` OpType_Plugin.
//

#include "CannLlmPluginBridge.hpp"
#include "HarmonyCannPluginExecutor.hpp"

#include <MNN/Interpreter.hpp>
#include <MNN/KVMeta.hpp>
#include <MNN/MNNForwardType.h>
#include <MNN/expr/Executor.hpp>
#include <MNN/expr/ExprCreator.hpp>
#include <MNN/expr/Module.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <vector>

namespace {

using namespace MNN;
using namespace MNN::Express;
using namespace MNN::plugin;

std::mutex& bridgeMutex() {
    static std::mutex mtx;
    return mtx;
}

MNN_CannPluginExecutorCreateFn g_customCreatorForTest = nullptr;
bool g_mnnPluginActive                                = false;

ICannPluginExecutor* createDefaultExecutor() {
    if (g_customCreatorForTest != nullptr) {
        return g_customCreatorForTest();
    }
    return new HarmonyCannPluginExecutor();
}

bool isRegularFile(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

bool isDir(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string joinPath(const std::string& a, const std::string& b) {
    if (b.empty()) {
        return a;
    }
    if (b[0] == '/' || a.empty() || a == ".") {
        return b;
    }
    if (a.back() == '/') {
        return a + b;
    }
    return a + "/" + b;
}

std::string readWholeFile(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.good()) {
        return "";
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::string findFirstMnnPluginFile(const std::string& dirPath) {
    DIR* dir = ::opendir(dirPath.c_str());
    if (!dir) {
        return "";
    }
    std::string found;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        std::string name(ent->d_name);
        if (name.size() > 16 && name.compare(name.size() - 16, 16, "_cann_plugin.mnn") == 0) {
            found = joinPath(dirPath, name);
            break;
        }
    }
    ::closedir(dir);
    return found;
}

// Lightweight JSON extractors (no exceptions, C++11)
bool findKeyPos(const std::string& json, const std::string& key, size_t startPos, size_t& valStart) {
    const std::string needle = "\"" + key + "\"";
    size_t pos               = json.find(needle, startPos);
    if (pos == std::string::npos) {
        return false;
    }
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) {
        return false;
    }
    ++col;
    while (col < json.size() && (json[col] == ' ' || json[col] == '\t' || json[col] == '\r' || json[col] == '\n')) {
        ++col;
    }
    valStart = col;
    return col < json.size();
}

std::string jsonGetString(const std::string& json, const std::string& key, size_t startPos = 0) {
    size_t pos = 0;
    if (!findKeyPos(json, key, startPos, pos) || json[pos] != '"') {
        return "";
    }
    size_t q2 = json.find('"', pos + 1);
    if (q2 == std::string::npos) {
        return "";
    }
    return json.substr(pos + 1, q2 - pos - 1);
}

int jsonGetInt(const std::string& json, const std::string& key, int fallback, size_t startPos = 0) {
    size_t pos = 0;
    if (!findKeyPos(json, key, startPos, pos)) {
        return fallback;
    }
    char* endPtr = nullptr;
    long v       = std::strtol(json.c_str() + pos, &endPtr, 10);
    if (endPtr == json.c_str() + pos) {
        return fallback;
    }
    return static_cast<int>(v);
}

std::vector<int32_t> jsonGetIntArray(const std::string& json, const std::string& key, size_t startPos = 0) {
    std::vector<int32_t> out;
    size_t pos = 0;
    if (!findKeyPos(json, key, startPos, pos) || json[pos] != '[') {
        return out;
    }
    size_t rb = json.find(']', pos + 1);
    if (rb == std::string::npos) {
        return out;
    }
    const char* p   = json.c_str() + pos + 1;
    const char* end = json.c_str() + rb;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == ',' || *p == '\t' || *p == '\r' || *p == '\n')) {
            ++p;
        }
        if (p >= end) {
            break;
        }
        char* next = nullptr;
        long v     = std::strtol(p, &next, 10);
        if (next == p) {
            ++p;
            continue;
        }
        out.push_back(static_cast<int32_t>(v));
        p = next;
    }
    return out;
}

std::vector<std::string> jsonGetStringArray(const std::string& json, const std::string& key, size_t startPos = 0) {
    std::vector<std::string> out;
    size_t pos = 0;
    if (!findKeyPos(json, key, startPos, pos) || json[pos] != '[') {
        return out;
    }
    size_t rb = json.find(']', pos + 1);
    if (rb == std::string::npos) {
        return out;
    }
    size_t cur = pos + 1;
    while (cur < rb) {
        size_t q1 = json.find('"', cur);
        if (q1 == std::string::npos || q1 >= rb) {
            break;
        }
        size_t q2 = json.find('"', q1 + 1);
        if (q2 == std::string::npos || q2 >= rb) {
            break;
        }
        out.push_back(json.substr(q1 + 1, q2 - q1 - 1));
        cur = q2 + 1;
    }
    return out;
}

struct ParsedPluginMeta {
    std::vector<int32_t> seqLens;
    std::vector<std::string> gearOmcPaths;
    std::string singleOmcFilename;
    int hiddenSize = 2048;
    int kvHeads    = 8;
    int headDim    = 128;
    int maxCtx     = 2048;
    int stateCount = 8;
    int stateAxis  = 2;
};

bool parsePluginMetaJson(const std::string& jsonText, ParsedPluginMeta& meta) {
    if (jsonText.empty()) {
        return false;
    }
    meta.seqLens           = jsonGetIntArray(jsonText, "seq_len");
    meta.gearOmcPaths      = jsonGetStringArray(jsonText, "gear_omc_paths");
    meta.singleOmcFilename = jsonGetString(jsonText, "omc_filename");
    if (meta.seqLens.empty()) {
        meta.seqLens = {1, 64};
    }

    // Infer hiddenSize & headDim from allInputShape:
    //   [1, g0, hiddenSize,  1, 1, g0, headDim,  1, 1, g0, headDim,  1, 1, g0, g0, ...]
    auto allShapes = jsonGetIntArray(jsonText, "allInputShape");
    if (allShapes.size() >= 15) {
        meta.hiddenSize = allShapes[2];
        meta.headDim    = allShapes[6];
    }

    size_t statePos = jsonText.find("\"state\"");
    if (statePos != std::string::npos) {
        meta.stateCount = jsonGetInt(jsonText, "number", 8, statePos);
        meta.maxCtx     = jsonGetInt(jsonText, "max_length", 2048, statePos);
        meta.stateAxis  = jsonGetInt(jsonText, "axis", 2, statePos);
        size_t shapePos = jsonText.find("\"shape\"", statePos);
        if (shapePos != std::string::npos) {
            size_t b1 = jsonText.find('[', shapePos);
            size_t b2 = (b1 != std::string::npos) ? jsonText.find('[', b1 + 1) : std::string::npos;
            size_t e2 = (b2 != std::string::npos) ? jsonText.find(']', b2 + 1) : std::string::npos;
            if (b2 != std::string::npos && e2 != std::string::npos) {
                std::string fake = "{\"d\":" + jsonText.substr(b2, e2 - b2 + 1) + "}";
                auto dims        = jsonGetIntArray(fake, "d");
                if (dims.size() == 4) {
                    meta.kvHeads = dims[1];
                    meta.maxCtx  = dims[2];
                    meta.headDim = dims[3];
                }
            }
        }
    }
    return true;
}

inline uint16_t float32ToFp16(float value) {
    uint32_t bits = 0;
    ::memcpy(&bits, &value, sizeof(bits));
    uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp   = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<uint16_t>(sign);
        }
        mant = (mant | 0x00800000u) >> (1 - exp);
        if (mant & 0x00001000u) {
            mant += 0x00002000u;
        }
        return static_cast<uint16_t>(sign | (mant >> 13));
    }
    if (mant & 0x00001000u) {
        mant += 0x00002000u;
        if (mant & 0x00800000u) {
            mant = 0;
            exp += 1;
        }
    }
    if (exp > 30) {
        return static_cast<uint16_t>(sign | 0x7BFFu);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

struct TensorStats {
    size_t count     = 0;
    size_t nonFinite = 0;
    float minVal     = 0.0f;
    float maxVal     = 0.0f;
    float meanAbs    = 0.0f;
    std::vector<float> sample;
};

TensorStats computeStats(const float* data, size_t n) {
    TensorStats st;
    st.count = n;
    if (!data || n == 0) {
        return st;
    }
    st.minVal   = std::numeric_limits<float>::max();
    st.maxVal   = std::numeric_limits<float>::lowest();
    double sumA = 0.0;
    for (size_t i = 0; i < n; ++i) {
        float v = data[i];
        if (!std::isfinite(v)) {
            ++st.nonFinite;
            continue;
        }
        if (v < st.minVal) {
            st.minVal = v;
        }
        if (v > st.maxVal) {
            st.maxVal = v;
        }
        sumA += std::fabs(v);
    }
    st.meanAbs = static_cast<float>(sumA / static_cast<double>(n));
    for (size_t i = 0; i < std::min<size_t>(n, 4); ++i) {
        st.sample.push_back(data[i]);
    }
    return st;
}

void fillCausalLocalMask(float* dst, int qLen) {
    for (int i = 0; i < qLen; ++i) {
        for (int j = 0; j < qLen; ++j) {
            dst[i * qLen + j] = (j <= i) ? 0.0f : -32700.0f;
        }
    }
}

void fillDummyRope(float* cosDst, float* sinDst, int qLen, int headDim, int posOffset) {
    for (int t = 0; t < qLen; ++t) {
        const float pos = static_cast<float>(posOffset + t);
        for (int d = 0; d < headDim; ++d) {
            const float freq                = pos * 0.001f * static_cast<float>(d + 1);
            cosDst[t * headDim + d]         = std::cos(freq);
            sinDst[t * headDim + d]         = std::sin(freq);
        }
    }
}

void fillDummyHidden(float* dst, int qLen, int hiddenSize, float seed) {
    for (int t = 0; t < qLen; ++t) {
        for (int h = 0; h < hiddenSize; ++h) {
            dst[t * hiddenSize + h] = seed + 0.01f * static_cast<float>((t + h) % 17 - 8);
        }
    }
}

// Path A: Run real MNN OpType_Plugin("CANN") graph through MNN::Express::Module
std::string runViaMnnPluginGraph(const std::string& mnnPath,
                                 const std::string& omcBaseDir,
                                 const ParsedPluginMeta& pmeta) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "=== CANN LLM Plugin Test [MNN_PLUGIN_GRAPH] ===\n";
    oss << "MNN Graph : " << mnnPath << "\n";
    oss << "OMC Dir   : " << omcBaseDir << "\n";
    oss << "Gears     : [";
    for (size_t i = 0; i < pmeta.seqLens.size(); ++i) {
        if (i) {
            oss << ", ";
        }
        oss << pmeta.seqLens[i];
    }
    oss << "], max_ctx=" << pmeta.maxCtx << ", states=" << pmeta.stateCount << "\n";

    ScheduleConfig scfg;
    scfg.type = MNN_FORWARD_CPU;
    std::shared_ptr<Executor::RuntimeManager> rtm(Executor::RuntimeManager::createRuntimeManager(scfg));
    if (!rtm) {
        oss << "[FAIL] createRuntimeManager failed\n";
        return oss.str();
    }

    KVMeta kvMeta{};
    rtm->setExternalPath(omcBaseDir, Interpreter::EXTERNAL_NPU_FILE_DIR);
    rtm->setHintPtr(Interpreter::KVCACHE_INFO, &kvMeta);

    Module::Config mcfg;
    mcfg.shapeMutable = true;
    mcfg.rearrange    = false;

    auto tLoad0 = std::chrono::high_resolution_clock::now();
    std::unique_ptr<Module> module(Module::load(
        {"hidden_states", "rotary_cos", "rotary_sin", "local_mask"},
        {"final_out"},
        mnnPath.c_str(),
        rtm,
        &mcfg));
    auto tLoad1 = std::chrono::high_resolution_clock::now();
    if (!module) {
        oss << "[FAIL] Module::load failed for " << mnnPath << "\n";
        return oss.str();
    }
    const double loadMs = std::chrono::duration<double, std::milli>(tLoad1 - tLoad0).count();
    oss << "Module Load: " << loadMs << " ms (lazy NPU OMC load occurs on first forward)\n";

    const int decodeGear  = pmeta.seqLens.front();
    const int prefillGear = pmeta.seqLens.back();
    int curPos            = 0;

    auto runStep = [&](int seqLen, int addTokens, int removeTokens, double& msOut, TensorStats& stOut) -> bool {
        kvMeta.remove = static_cast<size_t>(removeTokens);
        kvMeta.add    = static_cast<size_t>(addTokens);

        auto hVar   = _Input({1, seqLen, pmeta.hiddenSize}, NCHW, halide_type_of<float>());
        auto cosVar = _Input({1, 1, seqLen, pmeta.headDim}, NCHW, halide_type_of<float>());
        auto sinVar = _Input({1, 1, seqLen, pmeta.headDim}, NCHW, halide_type_of<float>());
        auto mskVar = _Input({1, 1, seqLen, seqLen}, NCHW, halide_type_of<float>());

        fillDummyHidden(hVar->writeMap<float>(), seqLen, pmeta.hiddenSize, 0.1f);
        fillDummyRope(cosVar->writeMap<float>(), sinVar->writeMap<float>(), seqLen, pmeta.headDim,
                      std::max(0, curPos - removeTokens));
        fillCausalLocalMask(mskVar->writeMap<float>(), seqLen);

        auto t0      = std::chrono::high_resolution_clock::now();
        auto outputs = module->onForward({hVar, cosVar, sinVar, mskVar});
        if (outputs.empty() || outputs[0].get() == nullptr) {
            return false;
        }
        const float* outPtr = outputs[0]->readMap<float>();
        auto t1             = std::chrono::high_resolution_clock::now();
        msOut               = std::chrono::duration<double, std::milli>(t1 - t0).count();
        auto info           = outputs[0]->getInfo();
        if (!outPtr || !info || info->dim.size() != 3 || info->dim[1] != seqLen) {
            return false;
        }
        stOut = computeStats(outPtr, static_cast<size_t>(info->size));
        kvMeta.sync();
        curPos = curPos - removeTokens + addTokens;
        return stOut.nonFinite == 0;
    };

    double ms = 0.0;
    TensorStats st;

    // 1. Prefill (first call also triggers OMC load + ION KV allocation)
    if (!runStep(prefillGear, prefillGear, 0, ms, st)) {
        oss << "[FAIL] Step 1 Prefill(seq=" << prefillGear << ") failed\n";
        return oss.str();
    }
    oss << "[PASS] 1. Prefill(seq=" << prefillGear << ", add=" << prefillGear << ", incl. first OMC init): "
        << ms << " ms | meanAbs=" << st.meanAbs << " range=[" << st.minVal << ", " << st.maxVal << "]\n";

    // 2. Padded Prefill tail (warm NPU!)
    const int tailValid = std::min(8, prefillGear);
    if (!runStep(prefillGear, tailValid, 0, ms, st)) {
        oss << "[FAIL] Step 2 Padded Tail(seq=" << prefillGear << ", add=" << tailValid << ") failed\n";
        return oss.str();
    }
    const double prefillTps = (ms > 0.0) ? (1000.0 * prefillGear / ms) : 0.0;
    oss << "[PASS] 2. Padded Tail(seq=" << prefillGear << ", add=" << tailValid << "): "
        << ms << " ms (" << prefillTps << " tok/s) | KV=" << curPos << "\n";

    // 3. Dynamic switch -> Decode x 10 tokens
    constexpr int kDecodeSteps = 10;
    double decSum = 0.0, decMin = 1e9, decMax = 0.0;
    for (int i = 0; i < kDecodeSteps; ++i) {
        if (!runStep(decodeGear, decodeGear, 0, ms, st)) {
            oss << "[FAIL] Step 3 Decode[" << i << "] failed\n";
            return oss.str();
        }
        decSum += ms;
        decMin = std::min(decMin, ms);
        decMax = std::max(decMax, ms);
    }
    const double decAvg = decSum / kDecodeSteps;
    const double decTps = (decAvg > 0.0) ? (1000.0 / decAvg) : 0.0;
    oss << "[PASS] 3. Decode(seq=" << decodeGear << ") x" << kDecodeSteps << ": avg=" << decAvg
        << " ms (min=" << decMin << ", max=" << decMax << ", " << decTps << " tok/s) | KV=" << curPos << "\n";

    // 4. Speculative rollback (remove=2, add=1)
    if (!runStep(decodeGear, decodeGear, 2, ms, st)) {
        oss << "[FAIL] Step 4 Speculative Rollback failed\n";
        return oss.str();
    }
    oss << "[PASS] 4. Rollback(remove=2, add=1): " << ms << " ms | KV=" << curPos << "\n";

    // 5. Multi-turn switch back (decode -> prefill)
    if (!runStep(prefillGear, std::min(4, prefillGear), 0, ms, st)) {
        oss << "[FAIL] Step 5 Multi-turn Switch failed\n";
        return oss.str();
    }
    oss << "[PASS] 5. Multi-turn(1->" << prefillGear << ", add=4): " << ms << " ms | KV=" << curPos << "\n";
    oss << "\nRESULT: ALL PASSED (Full MNN OpType_Plugin(\"CANN\") mode)\n";
    return oss.str();
}

// Path B: Direct HarmonyCannPluginExecutor fallback when bundled libMNN.so has MNN_WITH_PLUGIN=OFF
std::string runDirectExecutorFallback(const std::string& omcBaseDir, const ParsedPluginMeta& pmeta) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "=== CANN LLM Plugin Test [DIRECT_HARMONY_EXECUTOR] ===\n";
    oss << "NOTE: Bundled libMNN.so was compiled with MNN_WITH_PLUGIN=OFF.\n";
    oss << "      Running real HarmonyCannPluginExecutor + Kirin 9030 NPU `.omc` directly.\n";
    oss << "      Rebuild libMNN.so with project/harmony/build_64_cann_plugin.sh to enable MNN_PLUGIN_GRAPH.\n";
    oss << "OMC Dir: " << omcBaseDir << "\n";

    std::shared_ptr<ICannPluginExecutor> exec(createDefaultExecutor());
    if (!exec) {
        oss << "[FAIL] Failed to create HarmonyCannPluginExecutor\n";
        return oss.str();
    }

    const int numGears = static_cast<int>(pmeta.seqLens.size());
    CannModelLoadConfig cfg;
    cfg.omcPath = pmeta.singleOmcFilename.empty() ? "" : joinPath(omcBaseDir, pmeta.singleOmcFilename);
    cfg.gears.resize(numGears);
    cfg.maskInputIndex = 4;

    // Allocate shared zero-copy ION past_kv_mask + persistent KV cache across all gears
    auto maskBuf = exec->allocBuffer(static_cast<size_t>(pmeta.maxCtx) * sizeof(uint16_t));
    if (!maskBuf || !maskBuf->ptr) {
        oss << "[FAIL] allocBuffer(past_kv_mask) failed (not running on HarmonyOS device?)\n";
        return oss.str();
    }
    const uint16_t negInf16 = float32ToFp16(-32700.0f);
    const uint16_t zero16   = float32ToFp16(0.0f);
    for (int i = 0; i < pmeta.maxCtx; ++i) {
        static_cast<uint16_t*>(maskBuf->ptr)[i] = negInf16;
    }

    const size_t kvFullBytes = static_cast<size_t>(pmeta.kvHeads) * static_cast<size_t>(pmeta.maxCtx) *
                               static_cast<size_t>(pmeta.headDim) * sizeof(uint16_t);
    std::vector<std::shared_ptr<CannBuffer>> kvStates(pmeta.stateCount);
    std::vector<std::vector<std::shared_ptr<CannBuffer>>> kvUpdates(
        pmeta.stateCount, std::vector<std::shared_ptr<CannBuffer>>(numGears));
    for (int s = 0; s < pmeta.stateCount; ++s) {
        kvStates[s] = exec->allocBuffer(kvFullBytes);
        if (!kvStates[s] || !kvStates[s]->ptr) {
            oss << "[FAIL] allocBuffer(kvState[" << s << "]) failed\n";
            return oss.str();
        }
        ::memset(kvStates[s]->ptr, 0, kvFullBytes);
        cfg.stateInputIndices.push_back(5 + s);
        cfg.stateOutputIndices.push_back(1 + s);
        for (int g = 0; g < numGears; ++g) {
            const size_t deltaBytes = static_cast<size_t>(pmeta.kvHeads) * static_cast<size_t>(pmeta.seqLens[g]) *
                                      static_cast<size_t>(pmeta.headDim) * sizeof(uint16_t);
            kvUpdates[s][g] = exec->allocBuffer(deltaBytes);
            if (!kvUpdates[s][g] || !kvUpdates[s][g]->ptr) {
                oss << "[FAIL] allocBuffer(kvUpdate) failed\n";
                return oss.str();
            }
        }
    }

    std::vector<std::vector<std::shared_ptr<CannBuffer>>> gearInBufs(numGears);
    std::vector<std::vector<std::shared_ptr<CannBuffer>>> gearOutBufs(numGears);

    for (int g = 0; g < numGears; ++g) {
        const int qLen       = pmeta.seqLens[g];
        auto& gear           = cfg.gears[g];
        gear.seqLen          = qLen;
        if (static_cast<size_t>(g) < pmeta.gearOmcPaths.size() && !pmeta.gearOmcPaths[g].empty()) {
            gear.omcPath = joinPath(omcBaseDir, pmeta.gearOmcPaths[g]);
        }

        auto addIn = [&](const std::string& name, const std::vector<int32_t>& dims, CannDataType dt,
                         std::shared_ptr<CannBuffer> existing = nullptr) -> bool {
            CannTensorSpec sp;
            sp.name  = name;
            sp.dims  = dims;
            sp.dtype = dt;
            gear.inputSpecs.push_back(sp);
            if (existing) {
                gearInBufs[g].push_back(existing);
                return true;
            }
            size_t elems = 1;
            for (int32_t d : dims) {
                elems *= static_cast<size_t>(d);
            }
            auto b = exec->allocBuffer(elems * (dt == CannDataType::FP16 ? 2 : 4));
            if (!b || !b->ptr) {
                return false;
            }
            gearInBufs[g].push_back(b);
            return true;
        };

        if (!addIn("hidden_states", {1, qLen, pmeta.hiddenSize}, CannDataType::FP32) ||
            !addIn("rotary_cos", {1, 1, qLen, pmeta.headDim}, CannDataType::FP32) ||
            !addIn("rotary_sin", {1, 1, qLen, pmeta.headDim}, CannDataType::FP32) ||
            !addIn("local_mask", {1, 1, qLen, qLen}, CannDataType::FP32) ||
            !addIn("past_kv_mask", {1, 1, 1, pmeta.maxCtx}, CannDataType::FP16, maskBuf)) {
            oss << "[FAIL] Failed to prepare input buffers for gear " << g << "\n";
            return oss.str();
        }
        for (int s = 0; s < pmeta.stateCount; ++s) {
            std::string nm = ((s % 2 == 0) ? "past_k_" : "past_v_") + std::to_string(s / 2);
            addIn(nm, {1, pmeta.kvHeads, pmeta.maxCtx, pmeta.headDim}, CannDataType::FP16, kvStates[s]);
        }

        // Outputs: hidden_states_out + new_k/v_i
        CannTensorSpec hOut;
        hOut.name  = "hidden_states_out";
        hOut.dims  = {1, qLen, pmeta.hiddenSize};
        hOut.dtype = CannDataType::FP32;
        gear.outputSpecs.push_back(hOut);
        auto hOutBuf = exec->allocBuffer(static_cast<size_t>(qLen) * pmeta.hiddenSize * sizeof(float));
        if (!hOutBuf || !hOutBuf->ptr) {
            oss << "[FAIL] Failed to allocate hidden_states_out\n";
            return oss.str();
        }
        gearOutBufs[g].push_back(hOutBuf);

        for (int s = 0; s < pmeta.stateCount; ++s) {
            CannTensorSpec dSp;
            dSp.name  = ((s % 2 == 0) ? "new_k_" : "new_v_") + std::to_string(s / 2);
            dSp.dims  = {1, pmeta.kvHeads, qLen, pmeta.headDim};
            dSp.dtype = CannDataType::FP16;
            gear.outputSpecs.push_back(dSp);
            gearOutBufs[g].push_back(kvUpdates[s][g]);
        }
    }

    auto tLoad0 = std::chrono::high_resolution_clock::now();
    if (!exec->loadModel(cfg)) {
        oss << "[FAIL] HarmonyCannPluginExecutor::loadModel failed (check .omc paths & Runtime Logs)\n";
        return oss.str();
    }
    for (int g = 0; g < numGears; ++g) {
        if (!exec->bindGearBuffers(g, gearInBufs[g], gearOutBufs[g])) {
            oss << "[FAIL] bindGearBuffers failed on gear " << g << "\n";
            exec->unload();
            return oss.str();
        }
    }
    auto tLoad1 = std::chrono::high_resolution_clock::now();
    oss << "NPU Load+Bind (" << numGears << " gears): "
        << std::chrono::duration<double, std::milli>(tLoad1 - tLoad0).count() << " ms\n";

    int stateCur            = 0;
    const int decodeIdx     = 0;
    const int prefillIdx    = numGears - 1;
    const int decodeSeq     = pmeta.seqLens[decodeIdx];
    const int prefillSeq    = pmeta.seqLens[prefillIdx];

    auto execGearStep = [&](int gearIdx, int addTokens, int removeTokens, double& msOut, TensorStats& stOut) -> bool {
        const int qLen = pmeta.seqLens[gearIdx];
        if (removeTokens > 0 && removeTokens <= stateCur) {
            stateCur -= removeTokens;
            uint16_t* mp = static_cast<uint16_t*>(maskBuf->ptr);
            for (int i = 0; i < removeTokens; ++i) {
                mp[stateCur + i] = negInf16;
            }
        }
        fillDummyHidden(static_cast<float*>(gearInBufs[gearIdx][0]->ptr), qLen, pmeta.hiddenSize, 0.1f);
        fillDummyRope(static_cast<float*>(gearInBufs[gearIdx][1]->ptr),
                      static_cast<float*>(gearInBufs[gearIdx][2]->ptr), qLen, pmeta.headDim, stateCur);
        fillCausalLocalMask(static_cast<float*>(gearInBufs[gearIdx][3]->ptr), qLen);

        auto t0 = std::chrono::high_resolution_clock::now();
        bool ok = exec->execute(gearIdx);
        auto t1 = std::chrono::high_resolution_clock::now();
        msOut   = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (!ok) {
            return false;
        }
        stOut = computeStats(static_cast<const float*>(gearOutBufs[gearIdx][0]->ptr),
                             static_cast<size_t>(qLen) * pmeta.hiddenSize);

        // State-Delta in-place KV writeback (ONLY addTokens valid tokens!)
        // Handles both FP16 new_k/v (direct memcpy) and FP32 new_k/v (FP32->FP16 cast).
        if (addTokens > 0 && stateCur + addTokens <= pmeta.maxCtx) {
            uint16_t* mp = static_cast<uint16_t*>(maskBuf->ptr);
            for (int i = 0; i < addTokens; ++i) {
                mp[stateCur + i] = zero16;
            }
            const size_t totalDeltaElems =
                static_cast<size_t>(pmeta.kvHeads) * static_cast<size_t>(qLen) * static_cast<size_t>(pmeta.headDim);
            const size_t copyElems = static_cast<size_t>(addTokens) * static_cast<size_t>(pmeta.headDim);
            for (int s = 0; s < pmeta.stateCount; ++s) {
                const bool deltaIsFp32 = (kvUpdates[s][gearIdx]->bytes == totalDeltaElems * sizeof(float));
                if (deltaIsFp32) {
                    uint16_t* dst    = static_cast<uint16_t*>(kvStates[s]->ptr);
                    const float* src = static_cast<const float*>(kvUpdates[s][gearIdx]->ptr);
                    for (int h = 0; h < pmeta.kvHeads; ++h) {
                        const size_t dstOff = (static_cast<size_t>(h) * pmeta.maxCtx + stateCur) * pmeta.headDim;
                        const size_t srcOff = static_cast<size_t>(h) * qLen * pmeta.headDim;
                        for (size_t e = 0; e < copyElems; ++e) {
                            dst[dstOff + e] = float32ToFp16(src[srcOff + e]);
                        }
                    }
                } else {
                    uint8_t* dst           = static_cast<uint8_t*>(kvStates[s]->ptr);
                    const uint8_t* src     = static_cast<const uint8_t*>(kvUpdates[s][gearIdx]->ptr);
                    const size_t copyBytes = copyElems * sizeof(uint16_t);
                    for (int h = 0; h < pmeta.kvHeads; ++h) {
                        const size_t dstOff =
                            (static_cast<size_t>(h) * pmeta.maxCtx + stateCur) * pmeta.headDim * sizeof(uint16_t);
                        const size_t srcOff = static_cast<size_t>(h) * qLen * pmeta.headDim * sizeof(uint16_t);
                        ::memcpy(dst + dstOff, src + srcOff, copyBytes);
                    }
                }
            }
            stateCur += addTokens;
        }
        return stOut.nonFinite == 0;
    };

    double ms = 0.0;
    TensorStats st;

    if (!execGearStep(prefillIdx, prefillSeq, 0, ms, st)) {
        oss << "[FAIL] 1. Prefill(seq=" << prefillSeq << ") failed\n";
        double decProbeMs = 0.0;
        TensorStats decProbeSt;
        if (execGearStep(decodeIdx, decodeSeq, 0, decProbeMs, decProbeSt)) {
            oss << "[INFO] Probe Decode(seq=" << decodeSeq << ") SUCCEEDED: " << decProbeMs << " ms | meanAbs="
                << decProbeSt.meanAbs << "\n";
        } else {
            oss << "[INFO] Probe Decode(seq=" << decodeSeq << ") also failed\n";
        }
        exec->unload();
        return oss.str();
    }
    oss << "[PASS] 1. Prefill(seq=" << prefillSeq << ", add=" << prefillSeq << "): " << ms << " ms ("
        << (ms > 0.0 ? 1000.0 * prefillSeq / ms : 0.0) << " tok/s) | meanAbs=" << st.meanAbs << " range=["
        << st.minVal << ", " << st.maxVal << "]\n";

    if (!execGearStep(prefillIdx, std::min(8, prefillSeq), 0, ms, st)) {
        oss << "[FAIL] 2. Padded Tail failed\n";
        exec->unload();
        return oss.str();
    }
    oss << "[PASS] 2. Padded Tail(seq=" << prefillSeq << ", add=8): " << ms << " ms | KV=" << stateCur << "\n";

    constexpr int kDecodeSteps = 10;
    double decSum = 0.0, decMin = 1e9, decMax = 0.0;
    for (int i = 0; i < kDecodeSteps; ++i) {
        if (!execGearStep(decodeIdx, decodeSeq, 0, ms, st)) {
            oss << "[FAIL] 3. Decode[" << i << "] failed\n";
            exec->unload();
            return oss.str();
        }
        decSum += ms;
        decMin = std::min(decMin, ms);
        decMax = std::max(decMax, ms);
    }
    const double decAvg = decSum / kDecodeSteps;
    oss << "[PASS] 3. Decode(seq=" << decodeSeq << ") x" << kDecodeSteps << ": avg=" << decAvg
        << " ms (min=" << decMin << ", max=" << decMax << ", " << (decAvg > 0.0 ? 1000.0 / decAvg : 0.0)
        << " tok/s) | KV=" << stateCur << "\n";

    if (!execGearStep(decodeIdx, decodeSeq, 2, ms, st)) {
        oss << "[FAIL] 4. Rollback failed\n";
        exec->unload();
        return oss.str();
    }
    oss << "[PASS] 4. Rollback(remove=2, add=1): " << ms << " ms | KV=" << stateCur << "\n";

    if (!execGearStep(prefillIdx, std::min(4, prefillSeq), 0, ms, st)) {
        oss << "[FAIL] 5. Multi-turn switch failed\n";
        exec->unload();
        return oss.str();
    }
    oss << "[PASS] 5. Multi-turn(1->" << prefillSeq << ", add=4): " << ms << " ms | KV=" << stateCur << "\n";

    exec->unload();
    oss << "\nRESULT: ALL PASSED (DIRECT_HARMONY_EXECUTOR mode)\n";
    return oss.str();
}

} // namespace

void SetCannPluginCustomCreatorForTest(MNN_CannPluginExecutorCreateFn creator) {
    std::lock_guard<std::mutex> lock(bridgeMutex());
    g_customCreatorForTest = creator;
}

bool RegisterHarmonyCannPluginForMnn(std::string* detailOut) {
    std::lock_guard<std::mutex> lock(bridgeMutex());
    void* sym = ::dlsym(RTLD_DEFAULT, "MNN_RegisterCannPluginExecutorCreator");
    if (sym == nullptr) {
        g_mnnPluginActive = false;
        if (detailOut) {
            *detailOut = "MNN_RegisterCannPluginExecutorCreator not found in libMNN.so (MNN_WITH_PLUGIN=OFF)";
        }
        return false;
    }
    typedef void (*RegisterFn)(MNN_CannPluginExecutorCreateFn);
    RegisterFn regFn = reinterpret_cast<RegisterFn>(sym);
    regFn(&createDefaultExecutor);
    g_mnnPluginActive = true;
    if (detailOut) {
        *detailOut = "Registered HarmonyCannPluginExecutor into libMNN.so OpType_Plugin(\"CANN\")";
    }
    return true;
}

std::string GetCannPluginStatusJson() {
    std::string detail;
    const bool active = RegisterHarmonyCannPluginForMnn(&detail);
    std::ostringstream oss;
    oss << "{\"mnnPluginActive\":" << (active ? "true" : "false")
        << ",\"memoryReusePlan\":" << HarmonyCannPluginExecutor::getDeviceMemoryReusePlan()
        << ",\"lazyGearMode\":" << (HarmonyCannPluginExecutor::getLazyGearMode() ? "true" : "false")
#ifdef __OHOS__
        << ",\"ohos\":true"
#else
        << ",\"ohos\":false"
#endif
        << ",\"detail\":\"" << detail << "\"}";
    return oss.str();
}

std::string RunCannLlmPluginSelfTest(const std::string& modelDir) {
    if (modelDir.empty() || !isDir(modelDir)) {
        return "[FAIL] Model directory does not exist: " + modelDir +
               "\n请先切换到 model_cann_llm 目录并下载 CANN LLM Plugin 模型文件";
    }

    // Auto-locate plugin_meta.json and omcBaseDir (supports flat bundle or route_dir/omc_output layout)
    std::string metaPath = joinPath(modelDir, "plugin_meta.json");
    std::string omcBaseDir = modelDir;
    if (isDir(joinPath(modelDir, "omc_output"))) {
        omcBaseDir = joinPath(modelDir, "omc_output");
        if (!isRegularFile(metaPath) && isRegularFile(joinPath(omcBaseDir, "plugin_meta.json"))) {
            metaPath = joinPath(omcBaseDir, "plugin_meta.json");
        }
    }

    ParsedPluginMeta pmeta;
    if (!isRegularFile(metaPath) || !parsePluginMetaJson(readWholeFile(metaPath), pmeta)) {
        return "[FAIL] Missing or invalid plugin_meta.json under: " + modelDir +
               "\n请确保目录包含 plugin_meta.json 及 gear_1/、gear_64/ 下的 .omc 和 SubGraph_0.weight";
    }

    std::string regDetail;
    const bool pluginActive = RegisterHarmonyCannPluginForMnn(&regDetail);

    // Check for packed *_cann_plugin.mnn file
    std::string mnnPath = findFirstMnnPluginFile(omcBaseDir);
    if (mnnPath.empty() && omcBaseDir != modelDir) {
        mnnPath = findFirstMnnPluginFile(modelDir);
    }

    if (pluginActive && !mnnPath.empty()) {
        return runViaMnnPluginGraph(mnnPath, omcBaseDir, pmeta);
    }
    return runDirectExecutorFallback(omcBaseDir, pmeta);
}
