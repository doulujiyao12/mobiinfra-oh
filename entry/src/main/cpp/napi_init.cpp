


#include <napi/native_api.h>
#include <hilog/log.h>
#include <string>
#include <sstream>
#include <map>
#include <mutex>
#include <cstdlib>
#include <unistd.h>
#include <fcntl.h>
#include <thread>
#include <deque>
#include <atomic>
#include <cstdarg>
#include <algorithm>
#include <cctype>
#include <dirent.h>
#include <fstream>
#include <memory>
#include <limits>
#include <sys/stat.h>
#include <vector>
#include <errno.h>

#include "llm/llm.hpp"
#include "llm/npu_chunk_executor.hpp"
#include "rawfile/raw_dir.h"
#include "rawfile/raw_file.h"
#include "rawfile/raw_file_manager.h"

#include <MNN/expr/Expr.hpp>
#include <MNN/expr/ExprCreator.hpp>
#include <MNN/expr/NeuralNetWorkOp.hpp>
#include <MNN/expr/Executor.hpp>
#include <MNN/expr/ExecutorScope.hpp>
#include <MNN/expr/Module.hpp>
#include <MNN/Interpreter.hpp>
#include <MNN/MNNForwardType.h>
#include <cmath>
#include <chrono>

// NNRT header for OMC test (HarmonyOS SDK)
#include "HIAIModelManager.h"
#include "HarmonyCannPluginExecutor.hpp"
#include "CannLlmPluginBridge.hpp"
#include "CANNKit/hiai_helper.h"
#include <fstream>

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "MnnLlm"
#define LOGI(...) OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) OH_LOG_Print(LOG_APP, LOG_ERROR, LOG_DOMAIN, LOG_TAG, __VA_ARGS__)

using namespace MNN::Transformer;

static std::unique_ptr<Llm> g_llm = nullptr;
static std::mutex g_mutex;
static ChatMessages g_messages;
static std::string g_runtimeSandboxDir;

// OM source selection for visual NPU chunks.
//   true  -> prefer the engine's online-compilation cache
//            (<npu_model_dir>/chunk_<i>/om_cache_v2/<shape>/vision.om)
//   false -> prefer the pre-compiled offline OMG artefacts
//            (visual_blocks_npu_<i>.om / visual_blocks_offline_om)
// Whichever source is not preferred still fills chunks the preferred one lacks.
static bool g_useOnlineOmCache = true;

// Prefer the engine's own HiAI (NPUBackend) path for visual NPU chunks, with
// eager warm-up at load() time.
//
//   true  (default) -> do NOT inject HiaiNpuChunkExecutor. The chunks run
//          through the engine's HiAI backend, which is markedly faster than the
//          NNRt/OM executor path, and still consumes the online OM cache via
//          [NPU_CACHE]. Because that backend builds its graph lazily on the
//          first forward (which for vision only happens on the first image),
//          Llm::setPrewarmVisualChunks() is also enabled so the chunks are
//          built/loaded during load() instead of on the first image turn.
//   false -> current behaviour: inject HiaiNpuChunkExecutor (NNRt + OM).
static bool g_preferHiaiPrewarm = true;

// Visual sequence length baked into the NPU chunks (the app sends
// <hw>600,270</hw>, which qwen2VisionProcess rounds to 608). Only used by the
// HiAI prewarm path above; overridable via setHiaiPrewarm().
static int g_hiaiPrewarmSeqLen = 608;

// Release each chunk's host-side OM copy after it has been loaded onto the NPU.
//
// HIAIModelManager::LoadModelFromBuffer hands the buffer to
// OH_NNCompilation_ConstructWithOfflineModelBuffer, which only stores the
// POINTER (no copy) and requires the memory to stay valid until the compilation
// is destroyed. LoadModelFromBuffer immediately calls OH_NNCompilation_Destroy
// after OH_NNExecutor_Construct, so once it returns the buffer is no longer
// referenced by anything. The engine's own cache path
// (NPUBackend::bulidIRModelAndLoad) uses a function-local vector in exactly the
// same way, i.e. it already releases the bytes right after loading.
//
// Releasing therefore does NOT unload the model and does NOT cause any
// re-loading at inference time: runChunk only talks to the already-built
// OH_NNExecutor. It only drops the 6 x ~97MB host copies, easing overall memory
// pressure (which is what makes the 4th+ chunk loads fail on device).
static bool g_omReleaseHostBuffer = true;

// Device-side memory overcommitment (reuse) plan for the NNRt builds.
//
// Why this matters: this executor keeps ALL chunks resident at once (one
// HIAIModelManager per chunk), whereas the engine's own HiAI_MR path loads one
// model at a time. With the NNRt default (UNSET = no overcommit) the 6 chunks'
// feature maps compete for device memory and the 4th load fails with
// "AllocateFeatureMapMemory failed" / "alloc dma memory fail".
//
// The value itself is stored in HIAIModelManager (single source of truth, it is
// consumed inside LoadModelFromBuffer); this local copy only mirrors it for logs.
//   0 = UNSET (NNRt default) | 1 = LOW (more device mem, better perf)
//   2 = HIGH  (less device mem, slightly lower perf)  <- default
static int g_omMemoryReusePlan = 2;

// ==================== Runtime log capture ====================
namespace {
struct LogCapture {
    std::mutex mu;
    std::deque<std::string> ring;
    size_t maxLines = 4000;
    FILE* file = nullptr;
    std::string filePath;
    std::atomic<bool> started{false};
    int origStdout = -1;
    int origStderr = -1;

    void append(const std::string& line) {
        std::lock_guard<std::mutex> g(mu);
        ring.push_back(line);
        if (ring.size() > maxLines) ring.pop_front();
        if (file) {
            fputs(line.c_str(), file);
            fputc('\n', file);
            fflush(file);
        }
    }
};
static LogCapture gLog;

static void logReader(int readFd) {
    char buf[4096];
    std::string pending;
    while (true) {
        ssize_t n = read(readFd, buf, sizeof(buf));
        if (n <= 0) break;
        OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, "MnnLlmCap", "%.*s", (int)n, buf);
        pending.append(buf, n);
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!line.empty()) gLog.append(line);
        }
    }
}

static void initLogCapture(const std::string& path) {
    bool expected = false;
    if (!gLog.started.compare_exchange_strong(expected, true)) return;
    gLog.filePath = path;

    // Load previous session's log into ring buffer (survives crash/restart)
    FILE* rf = fopen(path.c_str(), "r");
    if (rf) {
        char linebuf[2048];
        while (fgets(linebuf, sizeof(linebuf), rf)) {
            std::string line(linebuf);
            if (!line.empty() && line.back() == '\n') line.pop_back();
            if (!line.empty()) gLog.append(line);
        }
        fclose(rf);
    }

    gLog.file = fopen(path.c_str(), "a");

    // Also redirect stdout/stderr for any printf-based logging
    int pipefd[2];
    if (pipe(pipefd) == 0) {
        gLog.origStdout = dup(STDOUT_FILENO);
        gLog.origStderr = dup(STDERR_FILENO);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IOLBF, 0);
        std::thread(logReader, pipefd[0]).detach();
    }
    gLog.append("==== session started ====");
}

static napi_value InitLogFile(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char path[1024] = {0};
    size_t len = 0;
    napi_get_value_string_utf8(env, args[0], path, sizeof(path), &len);
    initLogCapture(std::string(path, len));
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}

static napi_value GetLogs(napi_env env, napi_callback_info) {
    std::string all;
    {
        std::lock_guard<std::mutex> g(gLog.mu);
        all.reserve(gLog.ring.size() * 80);
        for (auto& l : gLog.ring) {
            all += l;
            all += '\n';
        }
    }
    napi_value ret;
    napi_create_string_utf8(env, all.c_str(), all.size(), &ret);
    return ret;
}

static napi_value ClearLogs(napi_env env, napi_callback_info) {
    {
        std::lock_guard<std::mutex> g(gLog.mu);
        gLog.ring.clear();
        if (gLog.file) {
            fclose(gLog.file);
            gLog.file = fopen(gLog.filePath.c_str(), "w");
        }
    }
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}
} // anonymous namespace

// Strip HiLog privacy annotations (%{public}d -> %d) so vsnprintf can parse cleanly
static std::string stripHiLogFmt(const char* fmt) {
    std::string out;
    for (const char* p = fmt; *p; ++p) {
        if (*p == '%' && *(p + 1) == '{') {
            out += '%';
            p += 2;
            while (*p && *p != '}') ++p; // skip to closing '}'
        } else {
            out += *p;
        }
    }
    return out;
}

static void appLog(const char* fmt, ...) {
    std::string cleanFmt = stripHiLogFmt(fmt);
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), cleanFmt.c_str(), ap);
    va_end(ap);
    gLog.append(buf);
}

// Redefine LOGI/LOGE to write to both HiLog and the in-app ring buffer
#undef LOGI
#undef LOGE
#define LOGI(fmt, ...) do { \
    OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__); \
    appLog(fmt, ##__VA_ARGS__); \
} while(0)
#define LOGE(fmt, ...) do { \
    OH_LOG_Print(LOG_APP, LOG_ERROR, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__); \
    appLog("[ERR] " fmt, ##__VA_ARGS__); \
} while(0)

// Agent mode state (prefix KV cache reuse)
static bool g_agent_mode = false;
static size_t g_prefix_pos = 0;
static int g_agent_step = 0;

// ======================= 基础工具函数 =======================

struct AsyncData {
    napi_async_work work;
    napi_deferred deferred;
    std::string inputStr;
    std::string outputStr;
    bool success;
    napi_threadsafe_function tsfn = nullptr;  // for token streaming
};

static std::string joinPath(const std::string& lhs, const std::string& rhs) {
    if (lhs.empty()) return rhs;
    if (rhs.empty()) return lhs;
    if (lhs.back() == '/') return lhs + rhs;
    return lhs + "/" + rhs;
}

static std::string parentDir(const std::string& path) {
    size_t pos = path.find_last_of('/');
    if (pos == std::string::npos) return "";
    if (pos == 0) return "/";
    return path.substr(0, pos);
}

static bool ensureDirectoryRecursive(const std::string& path) {
    if (path.empty() || path == "/") return true;
    struct stat st;
    if (::stat(path.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    std::string parent = parentDir(path);
    if (!parent.empty() && !ensureDirectoryRecursive(parent)) {
        return false;
    }
    if (::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST) {
        return true;
    }
    return false;
}

static bool pathExistsLocal(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

static void prependEnvPath(const char* key, const std::string& path) {
    const char* current = ::getenv(key);
    if (current == nullptr || std::string(current).empty()) {
        ::setenv(key, path.c_str(), 1);
        return;
    }
    std::string currentStr(current);
    if (currentStr == path || currentStr.find(path + ":") == 0 ||
        currentStr.find(":" + path) != std::string::npos) {
        return;
    }
    std::string merged = path + ":" + currentStr;
    ::setenv(key, merged.c_str(), 1);
}

static bool writeFileBytes(const std::string& path, const uint8_t* data, size_t len, std::string& err) {
    std::string dir = parentDir(path);
    if (!ensureDirectoryRecursive(dir)) {
        err = "create directory failed: " + dir;
        return false;
    }
    FILE* fp = ::fopen(path.c_str(), "wb");
    if (fp == nullptr) {
        err = "open file failed: " + path;
        return false;
    }
    size_t written = len == 0 ? 0 : ::fwrite(data, 1, len, fp);
    ::fclose(fp);
    if (written != len) {
        err = "write file failed: " + path;
        return false;
    }
    return true;
}

static bool copyRawFileToSandbox(NativeResourceManager* mgr,
                                 const std::string& rawPath,
                                 const std::string& dstPath,
                                 std::string& err) {
    RawFile* rawFile = OH_ResourceManager_OpenRawFile(mgr, rawPath.c_str());
    if (rawFile == nullptr) {
        err = "open raw file failed: " + rawPath;
        return false;
    }
    long len = OH_ResourceManager_GetRawFileSize(rawFile);
    if (len < 0) {
        OH_ResourceManager_CloseRawFile(rawFile);
        err = "invalid raw file size: " + rawPath;
        return false;
    }
    std::vector<uint8_t> buffer(static_cast<size_t>(len));
    int readLen = len == 0 ? 0 : OH_ResourceManager_ReadRawFile(rawFile, buffer.data(), buffer.size());
    OH_ResourceManager_CloseRawFile(rawFile);
    if (readLen < 0 || static_cast<size_t>(readLen) != buffer.size()) {
        err = "read raw file failed: " + rawPath;
        return false;
    }
    return writeFileBytes(dstPath, buffer.data(), buffer.size(), err);
}

static bool copyRawDirRecursive(NativeResourceManager* mgr,
                                const std::string& rawDirPath,
                                const std::string& dstDirPath,
                                std::string& err) {
    if (!ensureDirectoryRecursive(dstDirPath)) {
        err = "create destination directory failed: " + dstDirPath;
        return false;
    }
    RawDir* rawDir = OH_ResourceManager_OpenRawDir(mgr, rawDirPath.c_str());
    if (rawDir == nullptr) {
        err = "open raw directory failed: " + rawDirPath;
        return false;
    }
    int count = OH_ResourceManager_GetRawFileCount(rawDir);
    for (int i = 0; i < count; ++i) {
        const char* name = OH_ResourceManager_GetRawFileName(rawDir, i);
        if (name == nullptr || name[0] == '\0') {
            continue;
        }
        std::string childName(name);
        if (childName == "." || childName == "..") {
            continue;
        }
        std::string childRawPath = joinPath(rawDirPath, childName);
        std::string childDstPath = joinPath(dstDirPath, childName);
        if (OH_ResourceManager_IsRawDir(mgr, childRawPath.c_str())) {
            if (!copyRawDirRecursive(mgr, childRawPath, childDstPath, err)) {
                OH_ResourceManager_CloseRawDir(rawDir);
                return false;
            }
            continue;
        }
        if (!copyRawFileToSandbox(mgr, childRawPath, childDstPath, err)) {
            OH_ResourceManager_CloseRawDir(rawDir);
            return false;
        }
    }
    OH_ResourceManager_CloseRawDir(rawDir);
    return true;
}

static bool configureCustomOppRuntime(const std::string& sandboxRoot, std::string& err) {
    const std::string customRoot = joinPath(sandboxRoot, "vendors/customize");
    const std::string libDir = joinPath(customRoot, "lib");
    const std::string markerSo = joinPath(libDir, "libcustom_op.so");
    const std::string markerJson =
        joinPath(customRoot, "op_impl/ai_core/tbe/config/kirin9030/aic-kirin9030-ops-info.json");
    const std::string tmpDir = joinPath(sandboxRoot, "tmp");
    if (!pathExistsLocal(markerSo)) {
        err = "custom op library missing: " + markerSo;
        return false;
    }
    if (!pathExistsLocal(markerJson)) {
        err = "custom op config missing: " + markerJson;
        return false;
    }
    if (!ensureDirectoryRecursive(tmpDir)) {
        err = "create runtime tmp failed: " + tmpDir;
        return false;
    }
    ::setenv("ASCEND_CUSTOM_OPP_PATH", customRoot.c_str(), 1);
    prependEnvPath("LD_LIBRARY_PATH", libDir);
    g_runtimeSandboxDir = sandboxRoot;
    LOGI("Prepared custom OPP in sandbox: %{public}s", customRoot.c_str());
    return true;
}

static bool customOppSandboxReady(const std::string& sandboxRoot) {
    const std::string customRoot = joinPath(sandboxRoot, "vendors/customize");
    const std::string libSo = joinPath(customRoot, "lib/libcustom_op.so");
    const std::string kernelSo = joinPath(customRoot, "lib/libascendc_custom_kernels.so");
    const std::string infoJson =
        joinPath(customRoot, "op_impl/ai_core/tbe/config/kirin9030/aic-kirin9030-ops-info.json");
    return pathExistsLocal(libSo) && pathExistsLocal(kernelSo) && pathExistsLocal(infoJson);
}

static napi_value PrepareCustomOpp(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    std::string err;
    if (argc < 2) {
        err = "prepareCustomOpp needs resourceManager and sandbox path";
    }

    char sandboxPath[1024] = {0};
    size_t len = 0;
    if (err.empty()) {
        napi_get_value_string_utf8(env, args[1], sandboxPath, sizeof(sandboxPath), &len);
    }
    std::string sandboxRoot(sandboxPath, len);
    if (err.empty() && sandboxRoot.empty()) {
        err = "sandbox path is empty";
    }

    NativeResourceManager* mgr = nullptr;
    if (err.empty()) {
        mgr = OH_ResourceManager_InitNativeResourceManager(env, args[0]);
        if (mgr == nullptr) {
            err = "init native resource manager failed";
        }
    }

    if (err.empty()) {
        RawDir* probe = OH_ResourceManager_OpenRawDir(mgr, "custom_opp");
        if (probe == nullptr) {
            LOGI("No custom_opp rawfile resources, skip custom OPP setup");
            OH_ResourceManager_ReleaseNativeResourceManager(mgr);
            napi_value ret;
            napi_create_string_utf8(env, "ok", NAPI_AUTO_LENGTH, &ret);
            return ret;
        }
        OH_ResourceManager_CloseRawDir(probe);
    }

    if (err.empty() && customOppSandboxReady(sandboxRoot)) {
        LOGI("Reuse existing custom OPP from sandbox: %{public}s", sandboxRoot.c_str());
    } else if (err.empty()) {
        if (!copyRawDirRecursive(mgr, "custom_opp", sandboxRoot, err)) {
            LOGE("Copy custom OPP rawfile failed: %{public}s", err.c_str());
        }
    }
    if (mgr != nullptr) {
        OH_ResourceManager_ReleaseNativeResourceManager(mgr);
    }

    if (err.empty() && !configureCustomOppRuntime(sandboxRoot, err)) {
        LOGE("Configure custom OPP runtime failed: %{public}s", err.c_str());
    }

    napi_value ret;
    if (err.empty()) {
        napi_create_string_utf8(env, "ok", NAPI_AUTO_LENGTH, &ret);
    } else {
        std::string msg = "error: " + err;
        napi_create_string_utf8(env, msg.c_str(), NAPI_AUTO_LENGTH, &ret);
    }
    return ret;
}

// ======================= Token streaming via TSFN =======================

// Called on JS main thread for each token
static void TokenTsfnCallback(napi_env env, napi_value js_callback, void* /*context*/, void* data) {
    if (data) {
        std::string* token = static_cast<std::string*>(data);
        napi_value argv;
        napi_create_string_utf8(env, token->c_str(), token->size(), &argv);
        napi_value undefined;
        napi_get_undefined(env, &undefined);
        napi_call_function(env, undefined, js_callback, 1, &argv, nullptr);
        delete token;
    }
}

// Custom streambuf: accumulates full output AND streams each token chunk via TSFN
class TsfnStreambuf : public std::streambuf {
public:
    TsfnStreambuf(napi_threadsafe_function tsfn) : tsfn_(tsfn) {}
    std::string str() const { return accumulated_; }

protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        accumulated_.append(s, n);
        if (tsfn_ && n > 0) {
            std::string* data = new std::string(s, n);
            napi_call_threadsafe_function(tsfn_, data, napi_tsfn_blocking);
        }
        return n;
    }

    int_type overflow(int_type ch) override {
        if (ch != EOF) {
            char c = static_cast<char>(ch);
            accumulated_ += c;
            if (tsfn_) {
                std::string* data = new std::string(1, c);
                napi_call_threadsafe_function(tsfn_, data, napi_tsfn_blocking);
            }
        }
        return ch;
    }

private:
    napi_threadsafe_function tsfn_;
    std::string accumulated_;
};

// ========== 1. 拷贝模型到沙箱 (不耗时太多，可保留同步) ==========
static napi_value CopyModel(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char src[1024] = {0}, dst[1024] = {0};
    size_t len;
    napi_get_value_string_utf8(env, args[0], src, sizeof(src), &len);
    napi_get_value_string_utf8(env, args[1], dst, sizeof(dst), &len);

    std::string cmd = "cp -r ";
    cmd += src;
    cmd += " ";
    cmd += dst;
    int ret = system(cmd.c_str());

    napi_value result;
    napi_create_string_utf8(env, ret == 0 ? "ok" : "copy failed", NAPI_AUTO_LENGTH, &result);
    return result;
}

// ========== 1b. HarmonyOS OM Executor (INpuChunkExecutor for omni.cpp) ==========

namespace {

// Returns a sparse array indexed by chunk number: vec[chunkIdx] = path, or "" if absent.
// Max chunk index determines the vector size.
static std::vector<std::string> listOmChunkFiles(const std::string& omDir) {
    auto extractIdx = [](const std::string& name) -> int {
        const std::string pfx = "visual_blocks_npu_";
        size_t p = pfx.size();
        int v = 0;
        while (p < name.size() && std::isdigit((unsigned char)name[p])) {
            v = v * 10 + (name[p] - '0');
            ++p;
        }
        return v;
    };

    std::map<int, std::string> found;
    printf("[OM] scanning dir: %s\n", omDir.c_str());
    fflush(stdout);
    DIR* dir = ::opendir(omDir.c_str());
    if (dir == nullptr) {
        printf("[OM] opendir FAILED for: %s (errno=%d)\n", omDir.c_str(), errno);
        fflush(stdout);
        return {};
    }
    printf("[OM] opendir OK\n");
    fflush(stdout);
    struct dirent* ent = nullptr;
    const std::string prefix = "visual_blocks_npu_";
    while ((ent = ::readdir(dir)) != nullptr) {
        std::string name(ent->d_name);
        printf("[OM]   readdir: '%s'\n", name.c_str());
        fflush(stdout);
        if (name.size() < prefix.size() + 4) continue;
        if (name.compare(0, prefix.size(), prefix) != 0) continue;
        if (name.find(".om") == std::string::npos) continue;
        size_t p = prefix.size();
        if (!std::isdigit((unsigned char)name[p])) continue;
        int idx = extractIdx(name);
        printf("[OM]   MATCHED: '%s'  idx=%d\n", name.c_str(), idx);
        fflush(stdout);
        found[idx] = omDir + "/" + name;
    }
    ::closedir(dir);
    if (found.empty()) {
        printf("[OM] total matched: 0 file(s)\n");
        fflush(stdout);
        return {};
    }
    int maxIdx = found.rbegin()->first;
    std::vector<std::string> out(maxIdx + 1, "");  // sparse: empty string for missing chunks
    for (auto& kv : found) {
        out[kv.first] = kv.second;
    }
    printf("[OM] total matched: %zu file(s), maxIdx=%d\n", found.size(), maxIdx);
    fflush(stdout);
    return out;
}

// Scan the engine's online-compilation OM cache.
//
// Layout written by NPUBackend (MNN_HIAI_CACHE_OM_BY_CHUNK):
//   <npu_model_dir>/chunk_<i>/om_cache_v2/<shape_key>/vision.om
//
// A chunk may accumulate several <shape_key> directories (one per input shape
// seen). We pick the newest vision.om by mtime so a changed input shape wins
// over a stale one, matching what the engine would itself reload.
//
// Returns the same sparse array shape as listOmChunkFiles: vec[chunkIdx] = path.
static std::vector<std::string> listCachedOmChunkFiles(const std::string& cacheRoot) {
    std::map<int, std::string> found;
    std::map<int, time_t> foundTime;
    printf("[OM] scanning cached om dir: %s\n", cacheRoot.c_str());
    fflush(stdout);

    DIR* root = ::opendir(cacheRoot.c_str());
    if (root == nullptr) {
        printf("[OM] cached om dir absent: %s (errno=%d)\n", cacheRoot.c_str(), errno);
        fflush(stdout);
        return {};
    }

    struct dirent* ent = nullptr;
    const std::string chunkPrefix = "chunk_";
    while ((ent = ::readdir(root)) != nullptr) {
        const std::string chunkName(ent->d_name);
        if (chunkName.size() <= chunkPrefix.size()) continue;
        if (chunkName.compare(0, chunkPrefix.size(), chunkPrefix) != 0) continue;
        size_t p = chunkPrefix.size();
        if (!std::isdigit((unsigned char)chunkName[p])) continue;
        const int chunkIdx = std::atoi(chunkName.c_str() + chunkPrefix.size());
        if (chunkIdx < 0) continue;

        const std::string v2Dir = cacheRoot + "/" + chunkName + "/om_cache_v2";
        DIR* v2 = ::opendir(v2Dir.c_str());
        if (v2 == nullptr) continue;

        struct dirent* shapeEnt = nullptr;
        while ((shapeEnt = ::readdir(v2)) != nullptr) {
            const std::string shapeName(shapeEnt->d_name);
            if (shapeName == "." || shapeName == "..") continue;
            const std::string omPath = v2Dir + "/" + shapeName + "/vision.om";
            struct stat st;
            if (::stat(omPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
                continue;
            }
            // Prefer the most recently written cache entry for this chunk.
            auto it = foundTime.find(chunkIdx);
            if (it == foundTime.end() || st.st_mtime > it->second) {
                found[chunkIdx] = omPath;
                foundTime[chunkIdx] = st.st_mtime;
            }
        }
        ::closedir(v2);
    }
    ::closedir(root);

    if (found.empty()) {
        printf("[OM] cached om: 0 chunk(s)\n");
        fflush(stdout);
        return {};
    }
    int maxIdx = found.rbegin()->first;
    std::vector<std::string> out((size_t)maxIdx + 1, "");
    for (auto& kv : found) {
        out[(size_t)kv.first] = kv.second;
    }
    printf("[OM] cached om: %zu chunk(s), maxIdx=%d\n", found.size(), maxIdx);
    fflush(stdout);
    for (auto& kv : found) {
        printf("[OM]   chunk %d -> %s\n", kv.first, kv.second.c_str());
    }
    fflush(stdout);
    return out;
}

class HiaiNpuChunkExecutor : public INpuChunkExecutor {
public:
    explicit HiaiNpuChunkExecutor(const std::string& modelDir) : mModelDir(modelDir) {}

    bool loadChunk(int chunkIdx, const std::string& omPath) override {
        using Clock = std::chrono::high_resolution_clock;
        using Ms = std::chrono::duration<double, std::milli>;

        if (chunkIdx < 0) return false;
        if (chunkIdx >= (int)mChunks.size()) {
            mChunks.resize(chunkIdx + 1);
        }

        // Read OM file into buffer (once, at load time)
        auto t0 = Clock::now();
        std::ifstream file(omPath, std::ios::binary | std::ios::ate);
        if (!file) {
            LOGE("OM loadChunk[%{public}d]: cannot open %{public}s", chunkIdx, omPath.c_str());
            return false;
        }
        size_t modelSize = file.tellg();
        file.seekg(0);
        auto& chunk = mChunks[chunkIdx];
        chunk.modelPath = omPath;
        chunk.modelBuf.resize(modelSize);
        file.read(reinterpret_cast<char*>(chunk.modelBuf.data()), modelSize);
        file.close();
        double readMs = Ms(Clock::now() - t0).count();

        // Create a dedicated HIAIModelManager instance for this chunk.
        // The model stays loaded for the lifetime of the executor.
        auto t1 = Clock::now();
        chunk.mgr.reset(new HIAIModelManager());
        OH_NN_ReturnCode ret = chunk.mgr->LoadModelFromBuffer(chunk.modelBuf.data(), modelSize);
        if (ret != OH_NN_SUCCESS) {
            LOGE("OM loadChunk[%{public}d]: LoadModelFromBuffer failed ret=%{public}d", chunkIdx, (int)ret);
            chunk.mgr.reset();
            return false;
        }
        ret = chunk.mgr->InitIOTensors();
        if (ret != OH_NN_SUCCESS) {
            LOGE("OM loadChunk[%{public}d]: InitIOTensors failed ret=%{public}d", chunkIdx, (int)ret);
            chunk.mgr.reset();
            return false;
        }
        double loadMs = Ms(Clock::now() - t1).count();

        // Resolve semantic routing for this OM. The offline OMG order is
        // [hidden, rotary, mask] while the engine-online order is
        // [rotary, hidden, mask]; both are resolved by shape/name so the same
        // code path is correct for either artefact.
        if (!resolveChunkRouting(chunkIdx, *chunk.mgr)) {
            LOGE("OM loadChunk[%{public}d]: cannot resolve input routing from OM", chunkIdx);
            chunk.mgr.reset();
            return false;
        }

        // Drop the host-side OM copy now that the model lives on the NPU.
        // Safe here: LoadModelFromBuffer already destroyed its OH_NNCompilation,
        // and InitIOTensors/routing only use the OH_NNExecutor. The model itself
        // stays loaded (chunk.mgr), so runChunk never re-reads or re-builds it.
        size_t releasedKb = 0;
        if (g_omReleaseHostBuffer) {
            releasedKb = chunk.modelBuf.size() / 1024;
            std::vector<uint8_t>().swap(chunk.modelBuf);  // free, don't just clear
        }

        chunk.loaded = true;
        printf("[OM] load chunk %d OK  read=%.1fms  init=%.1fms  size=%zuKB  seq_len=%zu  n_out=%d  released_host=%zuKB  file=%s\n",
               chunkIdx, readMs, loadMs, modelSize / 1024, chunk.seqLen,
               (int)chunk.outputIsDeepstack.size(), releasedKb,
               omPath.c_str() + mModelDir.size() + 1);
        fflush(stdout);
        LOGI("OM loadChunk[%{public}d] = %{public}s", chunkIdx, omPath.c_str());
        return true;
    }

    bool runChunk(int chunkIdx,
                  const std::vector<float>& hidden,
                  const std::vector<float>& rotary,
                  const std::vector<float>& mask,
                  std::vector<std::vector<float>>& outputs) override {
        using Clock = std::chrono::high_resolution_clock;
        using Ms = std::chrono::duration<double, std::milli>;

        if (chunkIdx < 0 || chunkIdx >= (int)mChunks.size() || !mChunks[chunkIdx].loaded) {
            LOGE("OM runChunk[%{public}d]: not loaded", chunkIdx);
            return false;
        }
        auto& chunk = mChunks[chunkIdx];
        auto* mgr = chunk.mgr.get();

        // Feed the three inputs to their semantic slots. chunk.inputSlot maps
        // InputRole -> OM input index and was resolved from the OM's own tensor
        // shapes at load time, so this works for both the offline OMG order
        // ([hidden, rotary, mask]) and the engine-online order
        // ([rotary, hidden, mask]).
        const std::vector<float>* roleData[3] = {&hidden, &rotary, &mask};
        auto t0 = Clock::now();
        for (int role = 0; role < 3; role++) {
            const int slot = chunk.inputSlot[role];
            if (slot < 0) {
                LOGE("OM runChunk[%{public}d]: missing input slot for role %{public}d", chunkIdx, role);
                return false;
            }
            OH_NN_ReturnCode setRet = mgr->SetInputData(slot, roleData[role]->data(), roleData[role]->size());
            if (setRet != OH_NN_SUCCESS) {
                LOGE("OM runChunk[%{public}d]: SetInputData[%{public}d] role=%{public}d failed",
                     chunkIdx, slot, role);
                return false;
            }
        }
        double setInputMs = Ms(Clock::now() - t0).count();

        OH_NN_ReturnCode ret = mgr->RunModel();
        auto tRunDone = Clock::now();
        double runMs = Ms(tRunDone - t0).count();
        if (ret != OH_NN_SUCCESS) {
            LOGE("OM runChunk[%{public}d]: RunModel failed ret=%{public}d", chunkIdx, (int)ret);
            return false;
        }

        // Emit outputs in the semantic order the engine expects:
        //   outputs[0] = hidden_states, outputs[1..] = deepstack (in OM order).
        // Roles were classified by tensor name/shape at load time, so a chunk
        // that consolidates hidden==deepstack into a single output still yields
        // exactly one entry here (the engine duplicates it via
        // visual_blocks_om_deepstack_dup when needed).
        const int nOut = mgr->GetOutputCount();
        outputs.clear();
        outputs.reserve((size_t)nOut);
        for (int oi = 0; oi < nOut; oi++) {
            if (oi < (int)chunk.outputIsDeepstack.size() && chunk.outputIsDeepstack[oi]) {
                continue;  // deepstack emitted after hidden below
            }
            outputs.push_back(mgr->GetOutputData(oi));
        }
        for (int oi = 0; oi < nOut; oi++) {
            if (oi < (int)chunk.outputIsDeepstack.size() && chunk.outputIsDeepstack[oi]) {
                outputs.push_back(mgr->GetOutputData(oi));
            }
        }

        printf("[OM] chunk %d/%zu OK  out=%d  set=%.1fms  run=%.1fms  file=%s\n",
               chunkIdx, mChunks.size(), (int)outputs.size(), setInputMs, runMs - setInputMs,
               chunk.modelPath.c_str() + mModelDir.size() + 1);
        fflush(stdout);
        return true;
    }

    // Fixed visual sequence length baked into the loaded OM chunk.
    // The engine (omni.cpp) uses this to validate that the attention mask it
    // marshals matches the OM's fixed input shape. Returns 0 when unknown.
    size_t chunkSequenceLength(int chunkIdx) const override {
        if (chunkIdx < 0 || chunkIdx >= (int)mChunks.size()) {
            return 0;
        }
        return mChunks[chunkIdx].seqLen;
    }

    void unload() override {
        mChunks.clear();  // ~HIAIModelManager auto-unloads
    }

private:
    // Semantic input roles. The engine always hands over (hidden, rotary, mask)
    // in that order; which OM input slot each one belongs to is resolved per
    // chunk at load time.
    enum InputRole { ROLE_HIDDEN = 0, ROLE_ROTARY = 1, ROLE_MASK = 2, ROLE_COUNT = 3 };

    struct ChunkModel {
        std::unique_ptr<HIAIModelManager> mgr;
        std::vector<uint8_t> modelBuf;
        std::string modelPath;
        bool loaded = false;
        // Fixed sequence length of this chunk's OM, derived from the input
        // tensor shapes reported by the runtime at load time.
        size_t seqLen = 0;
        // inputSlot[role] = OM input index that carries that role (-1 if absent).
        int inputSlot[ROLE_COUNT] = {-1, -1, -1};
        // Per OM output index: true when the tensor is a deepstack output.
        std::vector<bool> outputIsDeepstack;
    };

    // Classify one OM input tensor into a semantic role using its tensor name
    // first (most reliable) and its shape as a fallback.
    //
    //   hidden_states_in : [1,S,D]  / [1,1,S,D] / [1,D]   (and [S,D])
    //   rotary_pos_emb   : [2,S,1,R] (OMG rank 4) or 5D before squeeze
    //   attention_mask   : [1,S,S]  / [1,1,S,S]           (square)
    static int classifyInputRole(const std::string& name,
                                 const std::vector<int64_t>& shape) {
        auto lowered = name;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (lowered.find("rotary") != std::string::npos) return ROLE_ROTARY;
        if (lowered.find("mask") != std::string::npos) return ROLE_MASK;
        if (lowered.find("hidden") != std::string::npos) return ROLE_HIDDEN;

        // Shape based fallback.
        if (shape.size() == 3 && shape[1] > 0 && shape[1] == shape[2]) return ROLE_MASK;
        if (shape.size() == 4 && shape[0] == 1 && shape[1] == 1 &&
            shape[2] > 0 && shape[2] == shape[3]) {
            return ROLE_MASK;
        }
        if (shape.size() == 4 && shape[0] == 2) return ROLE_ROTARY;
        // 5D rotary [2,1,S,1,R] as declared by MNN chunk models.
        if (shape.size() == 5 && shape[0] == 2 && shape[2] > 0) return ROLE_ROTARY;
        return ROLE_HIDDEN;
    }

    // True when an OM output tensor carries a deepstack activation.
    static bool isDeepstackOutput(const std::string& name) {
        auto lowered = name;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        return lowered.find("deepstack") != std::string::npos;
    }

    // Resolve per-chunk input slots and output roles from the loaded OM.
    bool resolveChunkRouting(int chunkIdx, HIAIModelManager& mgr) {
        auto& chunk = mChunks[chunkIdx];

        // ---- Inputs: assign every role exactly once ----
        const int nIn = mgr.GetInputCount();
        std::vector<std::vector<int64_t>> shapes((size_t)nIn);
        for (int i = 0; i < nIn; i++) {
            shapes[(size_t)i] = mgr.GetInputShape(i);
        }
        // Pass 1: name-based (authoritative when the runtime exposes names).
        for (int i = 0; i < nIn; i++) {
            const std::string name = mgr.GetInputName(i);
            if (name.empty()) continue;
            const int role = classifyInputRole(name, shapes[(size_t)i]);
            if (chunk.inputSlot[role] < 0) {
                chunk.inputSlot[role] = i;
            }
        }
        // Pass 2: fill any unresolved role by shape.
        for (int i = 0; i < nIn; i++) {
            bool taken = false;
            for (int r = 0; r < ROLE_COUNT; r++) {
                if (chunk.inputSlot[r] == i) { taken = true; break; }
            }
            if (taken) continue;
            const int role = classifyInputRole(std::string(), shapes[(size_t)i]);
            if (chunk.inputSlot[role] < 0) {
                chunk.inputSlot[role] = i;
            }
        }

        if (chunk.inputSlot[ROLE_HIDDEN] < 0 || chunk.inputSlot[ROLE_ROTARY] < 0 ||
            chunk.inputSlot[ROLE_MASK] < 0) {
            LOGE("OM routing[%{public}d]: unresolved input role hidden=%{public}d rotary=%{public}d mask=%{public}d",
                 chunkIdx, chunk.inputSlot[ROLE_HIDDEN], chunk.inputSlot[ROLE_ROTARY],
                 chunk.inputSlot[ROLE_MASK]);
            return false;
        }

        // ---- Sequence length: take it from the mask (unambiguous) ----
        // The attention mask is the only square tensor ([1,S,S] / NCHW
        // [1,1,S,S]), so S is derived from it directly. Hidden must NOT be
        // consulted first: chunk 0 carries a rank-3 hidden with S==1
        // ([1,1,1024]) that does not encode the visual sequence length and
        // would silently yield seq_len=1.
        {
            auto seqFromMask = [](const std::vector<int64_t>& shape) -> size_t {
                if (shape.size() == 3 && shape[1] > 0 && shape[1] == shape[2]) {
                    return (size_t)shape[1];
                }
                if (shape.size() == 4 && shape[0] == 1 && shape[1] == 1 &&
                    shape[2] > 0 && shape[2] == shape[3]) {
                    return (size_t)shape[2];
                }
                return 0;
            };
            chunk.seqLen = seqFromMask(shapes[(size_t)chunk.inputSlot[ROLE_MASK]]);
            if (chunk.seqLen == 0) {
                // Fall back to rotary [2,S,1,R] / [2,1,S,1,R] (S is the 2nd dim).
                const auto& rs = shapes[(size_t)chunk.inputSlot[ROLE_ROTARY]];
                if (rs.size() >= 2 && rs[0] == 2 && rs[1] > 0) {
                    chunk.seqLen = (size_t)rs[1];
                } else if (rs.size() >= 4 && rs[0] == 2 && rs[2] > 0) {
                    chunk.seqLen = (size_t)rs[2];
                }
            }
        }

        // ---- Outputs: mark which ones are deepstack ----
        const int nOut = mgr.GetOutputCount();
        chunk.outputIsDeepstack.assign((size_t)nOut, false);
        int deepstackCount = 0;
        for (int oi = 0; oi < nOut; oi++) {
            if (isDeepstackOutput(mgr.GetOutputName(oi))) {
                chunk.outputIsDeepstack[(size_t)oi] = true;
                deepstackCount++;
            }
        }
        // Fallback when the runtime hides output names: outputs are ordered
        // [hidden, deepstack...] by convention, so everything past the first
        // non-deepstack tensor is treated as deepstack.
        if (deepstackCount == 0 && nOut > 1) {
            for (int oi = 1; oi < nOut; oi++) {
                chunk.outputIsDeepstack[(size_t)oi] = true;
                deepstackCount++;
            }
        }

        printf("[OM] routing chunk %d: slots hidden=%d rotary=%d mask=%d | seq_len=%zu | outputs=%d (deepstack=%d)\n",
               chunkIdx, chunk.inputSlot[ROLE_HIDDEN], chunk.inputSlot[ROLE_ROTARY],
               chunk.inputSlot[ROLE_MASK], chunk.seqLen, nOut, deepstackCount);
        fflush(stdout);
        return chunk.seqLen > 0;
    }

    std::string mModelDir;
    std::vector<ChunkModel> mChunks;
};

} // anonymous namespace

// ========== 2. 异步加载模型 ==========
static void LoadModelExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    LOGI("Loading model from: %{public}s", asyncData->inputStr.c_str());

    std::lock_guard<std::mutex> lock(g_mutex);
    g_llm.reset(Llm::createLLM(asyncData->inputStr));
    if (!g_llm) {
        asyncData->success = false;
        asyncData->outputStr = "error: create LLM failed";
        return;
    }

    std::string modelDir = asyncData->inputStr.substr(0, asyncData->inputStr.rfind('/'));
    std::string tmpPath = g_runtimeSandboxDir.empty() ? modelDir + "/tmp" : joinPath(g_runtimeSandboxDir, "tmp");
    if (!ensureDirectoryRecursive(tmpPath)) {
        g_llm.reset();
        asyncData->success = false;
        asyncData->outputStr = "error: create runtime tmp failed";
        LOGE("Create runtime tmp failed: %{public}s", tmpPath.c_str());
        return;
    }
    std::string tmpConfig = "{\"tmp_path\":\"" + tmpPath + "\"}";
    g_llm->set_config(tmpConfig);

    // OM path selection. Priority (highest first):
    //   1. engine online-compilation cache: <npu_model_dir>/chunk_<i>/om_cache_v2/<shape>/vision.om
    //      Loading these at load() time means the first inference no longer has
    //      to compile (or lazily load) an OM.
    //   2. pre-compiled offline OMG artefacts: <visual_blocks_om_dir or model dir>/visual_blocks_npu_<i>.om
    //   3. neither -> do not install an executor; the engine compiles online and
    //      caches the result for the next launch.
    // Cached and offline entries are merged per chunk (cache wins) so a partial
    // cache still uses the fastest available artefact for every chunk.
    {
        const std::string configPath = asyncData->inputStr;
        std::string configText;
        {
            std::ifstream ifs(configPath);
            if (ifs.good()) {
                std::ostringstream oss;
                oss << ifs.rdbuf();
                configText = oss.str();
            }
        }

        // Inline JSON helpers (extractJsonString lives in a later anonymous
        // namespace and is not visible here).
        auto findStringValue = [&configText](const std::string& key) -> std::string {
            const std::string needle = "\"" + key + "\"";
            auto kpos = configText.find(needle);
            if (kpos == std::string::npos) return std::string();
            auto col = configText.find(':', kpos + needle.size());
            if (col == std::string::npos) return std::string();
            auto q1 = configText.find('"', col + 1);
            if (q1 == std::string::npos) return std::string();
            auto q2 = configText.find('"', q1 + 1);
            if (q2 == std::string::npos) return std::string();
            return configText.substr(q1 + 1, q2 - q1 - 1);
        };
        auto findStringArray = [&configText](const std::string& key) -> std::vector<std::string> {
            std::vector<std::string> out;
            const std::string needle = "\"" + key + "\"";
            auto kpos = configText.find(needle);
            if (kpos == std::string::npos) return out;
            auto lb = configText.find('[', kpos);
            if (lb == std::string::npos) return out;
            auto rb = configText.find(']', lb);
            if (rb == std::string::npos) return out;
            const std::string body = configText.substr(lb + 1, rb - lb - 1);
            size_t pos = 0;
            while (true) {
                auto q1 = body.find('"', pos);
                if (q1 == std::string::npos) break;
                auto q2 = body.find('"', q1 + 1);
                if (q2 == std::string::npos) break;
                out.push_back(body.substr(q1 + 1, q2 - q1 - 1));
                pos = q2 + 1;
            }
            return out;
        };

        const std::string omCfgDir = findStringValue("visual_blocks_om_dir");
        // Mirror LlmConfig::npu_model_dir(): base_dir + config value, default base_dir.
        const std::string npuModelDir = findStringValue("npu_model_dir");
        const std::string cacheRoot = npuModelDir.empty() ? modelDir : (modelDir + "/" + npuModelDir);

        // Offline OMG artefacts (pre-compiled for the device). Discovered by
        // scanning, and additionally via the explicit manifest key
        // "visual_blocks_offline_om", whose entries are paths relative to the
        // model dir (e.g. "om/visual_blocks_npu_0.om") — that is how the
        // published package describes its chunks when they live in a subdir.
        std::vector<std::string> offline =
            omCfgDir.empty() ? listOmChunkFiles(modelDir)
                             : listOmChunkFiles(modelDir + "/" + omCfgDir);
        {
            const std::vector<std::string> offlineList = findStringArray("visual_blocks_offline_om");
            for (size_t i = 0; i < offlineList.size(); i++) {
                const std::string& rel = offlineList[i];
                if (rel.empty()) continue;
                if (i >= offline.size()) offline.resize(i + 1, "");
                if (!offline[i].empty()) continue;  // scan result wins
                const std::string abs = (rel[0] == '/') ? rel : (modelDir + "/" + rel);
                struct stat st;
                if (::stat(abs.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                    offline[i] = abs;
                }
            }
        }

        const std::vector<std::string> cached = listCachedOmChunkFiles(cacheRoot);

        // Merge according to the user's source preference (setOmSource):
        //   g_useOnlineOmCache == true  -> online cache wins, offline fills gaps
        //   g_useOnlineOmCache == false -> offline wins, online cache fills gaps
        // Either way the non-preferred source is only used where the preferred
        // one has no file for that chunk.
        std::vector<std::string> omPaths = g_useOnlineOmCache ? cached : offline;
        const std::vector<std::string>& fallback = g_useOnlineOmCache ? offline : cached;
        if (fallback.size() > omPaths.size()) omPaths.resize(fallback.size(), "");
        size_t cacheHits = 0;
        for (size_t i = 0; i < cached.size(); i++) {
            if (!cached[i].empty()) cacheHits++;
        }
        for (size_t i = 0; i < fallback.size(); i++) {
            if (!fallback[i].empty() && (i >= omPaths.size() || omPaths[i].empty())) {
                if (i >= omPaths.size()) omPaths.resize(i + 1, "");
                omPaths[i] = fallback[i];
            }
        }
        // How many of the resolved chunks actually come from the cache, so the
        // log reports the true source mix rather than the preference.
        size_t usedFromCache = 0;
        for (const auto& p : omPaths) {
            if (!p.empty() && p.find("om_cache_v2") != std::string::npos) usedFromCache++;
        }
        printf("[OM] Load: prefer=%s cache=%zu offline=%zu merged=%zu chunk(s) (from cache=%zu)\n",
               g_useOnlineOmCache ? "online" : "offline",
               cacheHits, offline.size(), omPaths.size(), usedFromCache);
        fflush(stdout);

        // Which chunks must be served from an OM? Only those routed to NPU.
        std::vector<std::string> backends = findStringArray("visual_blocks_chunk_backends");
        std::vector<size_t> required;
        if (!backends.empty()) {
            for (size_t i = 0; i < backends.size(); i++) {
                std::string b = backends[i];
                std::transform(b.begin(), b.end(), b.begin(),
                               [](unsigned char c) { return (char)std::tolower(c); });
                if (b == "npu" || b == "hiai") required.push_back(i);
            }
        } else {
            for (size_t i = 0; i < omPaths.size(); i++) required.push_back(i);
        }
        std::vector<size_t> missing;
        for (size_t idx : required) {
            if (idx >= omPaths.size() || omPaths[idx].empty()) missing.push_back(idx);
        }

        // Does the ONLINE cache cover every NPU chunk? Only then do we take the
        // HiAI path: the engine then consumes the cached OMs itself via
        // [NPU_CACHE], and prewarm builds/loads them during load(). If the cache
        // is incomplete we keep the NNRt + OM executor path (which can also use
        // the offline OMs).
        bool cacheCoversAll = !required.empty();
        for (size_t idx : required) {
            if (idx >= cached.size() || cached[idx].empty()) {
                cacheCoversAll = false;
                break;
            }
        }

        if (g_preferHiaiPrewarm && cacheCoversAll) {
            // HiAI path: let the engine's own NPUBackend handle the NPU chunks by
            // NOT injecting an executor. Prewarm builds/loads them during load()
            // so the first image turn does not pay the HiAI compile/load cost.
            g_llm->setPrewarmVisualChunks(true, g_hiaiPrewarmSeqLen);
            printf("[OM] Load: HiAI prewarm path (%zu NPU chunk(s), seq=%d) → "
                   "engine NPUBackend + warm-up (online cache covers all)\n",
                   required.size(), g_hiaiPrewarmSeqLen);
            fflush(stdout);
        } else if (!required.empty() && missing.empty()) {
            if (g_preferHiaiPrewarm) {
                printf("[OM] Load: HiAI prewarm enabled but online cache incomplete "
                       "(%zu/%zu cached) → NNRt + OM executor\n",
                       cacheHits, required.size());
                fflush(stdout);
            }
            const char* source = usedFromCache == required.size() ? "online cache"
                               : (usedFromCache == 0 ? "offline .om" : "online cache + offline .om");
            LOGI("OM executor enabled: %{public}zu chunks (%{public}s)", omPaths.size(), source);
            printf("[OM] Load: enabling offline-style loading for %zu chunk(s), source=%s\n",
                   omPaths.size(), source);
            fflush(stdout);
            auto executor = std::make_shared<HiaiNpuChunkExecutor>(modelDir);
            if (!g_llm->setNpuChunkExecutor(std::move(executor), omPaths)) {
                LOGE("setNpuChunkExecutor failed: model does not support offline visual NPU chunks");
                g_llm.reset();
                asyncData->success = false;
                asyncData->outputStr = "error: setNpuChunkExecutor failed";
                return;
            }
        } else if (missing.empty()) {
            printf("[OM] Load: no NPU chunks declared → MNN path\n");
            fflush(stdout);
        } else {
            printf("[OM] Load: %zu NPU chunk(s) lack an OM (", missing.size());
            for (size_t k = 0; k < missing.size(); k++) {
                printf("%s%zu", k ? "," : "", missing[k]);
            }
            printf(") → online compile + cache\n");
            fflush(stdout);
        }
    }

    {
        std::string cannRegDetail;
        bool cannActive = RegisterHarmonyCannPluginForMnn(&cannRegDetail);
        printf("[CANN_PLUGIN] LoadModel: active=%d (%s)\n", cannActive ? 1 : 0, cannRegDetail.c_str());
        fflush(stdout);
    }

    bool res = g_llm->load();
    if (res) {
        asyncData->success = true;
        asyncData->outputStr = "ok";
        LOGI("Model loaded OK");
    } else {
        g_llm.reset();
        asyncData->success = false;
        asyncData->outputStr = "error: load failed";
        LOGE("Model load FAILED");
    }
}

static void AsyncComplete(napi_env env, napi_status status, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);

    // Release TSFN if present (token streaming finished)
    if (asyncData->tsfn) {
        napi_release_threadsafe_function(asyncData->tsfn, napi_tsfn_release);
        asyncData->tsfn = nullptr;
    }

    napi_value result;
    napi_create_string_utf8(env, asyncData->outputStr.c_str(), asyncData->outputStr.size(), &result);

    if (asyncData->success) {
        napi_resolve_deferred(env, asyncData->deferred, result);
    } else {
        napi_reject_deferred(env, asyncData->deferred, result);
    }

    napi_delete_async_work(env, asyncData->work);
    delete asyncData;
}

static napi_value LoadModelAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char configPath[1024] = {0};
    size_t len;
    napi_get_value_string_utf8(env, args[0], configPath, sizeof(configPath), &len);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = configPath;

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "LoadModelAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, LoadModelExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 3. 异步单轮推理 ==========
static void GenerateExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::lock_guard<std::mutex> lock(g_mutex);
    
    if (!g_llm) {
        asyncData->success = false;
        asyncData->outputStr = "error: model not loaded";
        return;
    }

    std::ostringstream oss;
    g_llm->response(asyncData->inputStr, &oss);
    asyncData->outputStr = oss.str();

    auto context = g_llm->getContext();
    if(context) {
        float prefill_s = context->prefill_us / 1e6;
        float decode_s = context->decode_us / 1e6;
        char perf[512];
        snprintf(perf, sizeof(perf),
            "\n\n--- perf ---\nprompt tokens: %d\ndecode tokens: %d\nprefill: %.2f tok/s\ndecode:%.2f tok/s",
            context->prompt_len, context->gen_seq_len,
            prefill_s > 0 ? context->prompt_len / prefill_s : 0,
            decode_s > 0 ? context->gen_seq_len / decode_s : 0);
        asyncData->outputStr += perf;
    }
    asyncData->success = true;
}

static napi_value GenerateAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char prompt[4096] = {0};
    size_t len;
    napi_get_value_string_utf8(env, args[0], prompt, sizeof(prompt), &len);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = prompt;

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "GenerateAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, GenerateExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 4. 异步多轮对话 ==========
static void ChatExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::lock_guard<std::mutex> lock(g_mutex);
    
    if (!g_llm) {
        asyncData->success = false;
        asyncData->outputStr = "error: model not loaded";
        return;
    }

    if (asyncData->inputStr == "/reset") {
        g_llm->reset();
        g_messages.clear();
        g_messages.emplace_back("system", "You are a helpful assistant.");
        asyncData->success = true;
        asyncData->outputStr = "reset done";
        return;
    }

    if (g_messages.empty()) {
        g_messages.emplace_back("system", "You are a helpful assistant.");
    }
    g_messages.emplace_back("user", asyncData->inputStr);
    auto context = g_llm->getContext();
    std::ostringstream oss;
    g_llm->response(g_messages, &oss);
    
    if (context) {
        std::string assistant_str = oss.str();
        // printf("Assistant: %s\n", context->generate_str.c_str());
        if (assistant_str.empty()) {
            assistant_str = context->generate_str;
        } else {
            // context->generate_str = assistant_str;
            printf("Assistant: %s\n", context->generate_str.c_str());
        }
        g_messages.emplace_back("assistant", assistant_str);
        asyncData->outputStr = assistant_str;
    }
    asyncData->success = true;
}

static napi_value ChatAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char userMsg[4096] = {0};
    size_t len;
    napi_get_value_string_utf8(env, args[0], userMsg, sizeof(userMsg), &len);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = userMsg;

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "ChatAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, ChatExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 4b. 异步多轮对话 (流式 token) ==========
static void ChatStreamExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::lock_guard<std::mutex> lock(g_mutex);

    if (!g_llm) {
        asyncData->success = false;
        asyncData->outputStr = "error: model not loaded";
        return;
    }

    if (asyncData->inputStr == "/reset") {
        g_llm->reset();
        g_messages.clear();
        g_messages.emplace_back("system", "You are a helpful assistant.");
        asyncData->success = true;
        asyncData->outputStr = "reset done";
        return;
    }

    if (g_messages.empty()) {
        g_messages.emplace_back("system", "You are a helpful assistant.");
    }
    g_messages.emplace_back("user", asyncData->inputStr);

    std::string assistant_str;
    if (asyncData->tsfn) {
        // 流式：每个 token chunk 通过 TSFN 回调 JS
        TsfnStreambuf buf(asyncData->tsfn);
        std::ostream tokenStream(&buf);
        g_llm->response(g_messages, &tokenStream, nullptr, -1);
        assistant_str = buf.str();
    } else {
        std::ostringstream oss;
        g_llm->response(g_messages, &oss);
        assistant_str = oss.str();
    }

    auto context = g_llm->getContext();
    if (context) {
        if (assistant_str.empty()) {
            assistant_str = context->generate_str;
        }
        g_messages.emplace_back("assistant", assistant_str);
        asyncData->outputStr = assistant_str;
    }
    asyncData->success = true;
}

static napi_value ChatStreamAsync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    // 动态长度字符串提取，支持长 prompt（含图片标签路径）
    size_t strLen = 0;
    napi_get_value_string_utf8(env, args[0], nullptr, 0, &strLen);
    std::string userMsg(strLen, '\0');
    napi_get_value_string_utf8(env, args[0], &userMsg[0], strLen + 1, &strLen);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = std::move(userMsg);

    // 可选第 2 个参数：onToken 回调，用于逐字流式显示
    if (argc >= 2) {
        napi_valuetype argType;
        napi_typeof(env, args[1], &argType);
        if (argType == napi_function) {
            napi_value tsfnName;
            napi_create_string_utf8(env, "ChatStreamTokenCb", NAPI_AUTO_LENGTH, &tsfnName);
            napi_create_threadsafe_function(env, args[1], nullptr, tsfnName,
                0, 1, nullptr, nullptr, nullptr, TokenTsfnCallback, &asyncData->tsfn);
        }
    }

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "ChatStreamAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, ChatStreamExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 5. Agent Prefill (prefix KV cache reuse) ==========
static void AgentPrefillExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::lock_guard<std::mutex> lock(g_mutex);

    if (!g_llm) {
        asyncData->success = false;
        asyncData->outputStr = "error: model not loaded";
        return;
    }

    // If already in agent mode, reset first
    if (g_agent_mode) {
        g_llm->reset();
        g_agent_mode = false;
    }

    // Configure for prefix reuse
    g_llm->set_config("{\"reuse_kv\":true}");
    g_llm->set_config("{\"use_template\":false}");

    // Prefill prefix only (max_new_tokens = 0)
    g_llm->response(asyncData->inputStr, nullptr, nullptr, 0);
    g_prefix_pos = g_llm->getCurrentHistory();
    g_agent_mode = true;
    g_agent_step = 0;

    LOGI("AgentPrefill: prefix cached at %{public}zu tokens", g_prefix_pos);
    asyncData->success = true;
    asyncData->outputStr = "ok:" + std::to_string(g_prefix_pos);
}

static napi_value AgentPrefillAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    // Dynamic string extraction for large prefix
    size_t strLen = 0;
    napi_get_value_string_utf8(env, args[0], nullptr, 0, &strLen);
    std::string prefix(strLen, '\0');
    napi_get_value_string_utf8(env, args[0], &prefix[0], strLen + 1, &strLen);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = std::move(prefix);

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "AgentPrefillAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, AgentPrefillExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 6. Agent Step (erase + prefill variable + generate) ==========
static void AgentStepExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::lock_guard<std::mutex> lock(g_mutex);

    if (!g_llm) {
        asyncData->success = false;
        asyncData->outputStr = "error: model not loaded";
        return;
    }
    if (!g_agent_mode) {
        asyncData->success = false;
        asyncData->outputStr = "error: agent mode not active, call agentPrefill first";
        return;
    }

    // Erase previous step's variable + generated tokens, keep prefix KV
    if (g_agent_step > 0) {
        g_llm->eraseHistory(g_prefix_pos, 0);
        LOGI("AgentStep: erased KV after prefix pos %{public}zu", g_prefix_pos);
    }

    // Prefill variable part and generate (with optional token streaming)
    std::string response;
    if (asyncData->tsfn) {
        TsfnStreambuf buf(asyncData->tsfn);
        std::ostream tokenStream(&buf);
        g_llm->response(asyncData->inputStr, &tokenStream, nullptr, -1);
        response = buf.str();
    } else {
        std::ostringstream oss;
        g_llm->response(asyncData->inputStr, &oss, nullptr, -1);
        response = oss.str();
    }
    g_agent_step++;
    auto context = g_llm->getContext();
    if (context) {
        float prefill_s = context->prefill_us / 1e6;
        float decode_s = context->decode_us / 1e6;
        LOGI("AgentStep %{public}d: prompt=%{public}d decode=%{public}d prefill=%.2f tok/s decode=%.2f tok/s kv=%{public}zu",
             g_agent_step, context->prompt_len, context->gen_seq_len,
             prefill_s > 0 ? context->prompt_len / prefill_s : 0,
             decode_s > 0 ? context->gen_seq_len / decode_s : 0,
             g_llm->getCurrentHistory());
    }

    asyncData->success = true;
    asyncData->outputStr = response;
}

static napi_value AgentStepAsync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    // Dynamic string extraction
    size_t strLen = 0;
    napi_get_value_string_utf8(env, args[0], nullptr, 0, &strLen);
    std::string variable(strLen, '\0');
    napi_get_value_string_utf8(env, args[0], &variable[0], strLen + 1, &strLen);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = std::move(variable);

    // Optional 2nd arg: onToken callback for streaming to floating window
    if (argc >= 2) {
        napi_valuetype argType;
        napi_typeof(env, args[1], &argType);
        if (argType == napi_function) {
            napi_value tsfnName;
            napi_create_string_utf8(env, "AgentStepTokenCb", NAPI_AUTO_LENGTH, &tsfnName);
            napi_create_threadsafe_function(env, args[1], nullptr, tsfnName,
                0, 1, nullptr, nullptr, nullptr, TokenTsfnCallback, &asyncData->tsfn);
        }
    }

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "AgentStepAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, AgentStepExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 7. Agent Reset (exit agent mode, restore defaults) ==========
static void AgentResetExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::lock_guard<std::mutex> lock(g_mutex);

    if (g_llm) {
        g_llm->reset();
        g_llm->set_config("{\"reuse_kv\":false}");
        g_llm->set_config("{\"use_template\":true}");
    }
    g_agent_mode = false;
    g_prefix_pos = 0;
    g_agent_step = 0;
    g_messages.clear();
    g_messages.emplace_back("system", "You are a helpful assistant.");

    LOGI("AgentReset: agent mode disabled, LLM restored to default");
    asyncData->success = true;
    asyncData->outputStr = "ok";
}

static napi_value AgentResetAsync(napi_env env, napi_callback_info info) {
    AsyncData* asyncData = new AsyncData();

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "AgentResetAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, AgentResetExecute, AsyncComplete, asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== 8. 重置对话 ==========
static napi_value Reset(napi_env env, napi_callback_info info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_llm) {
        g_llm->reset();
    }
    g_messages.clear();
    g_messages.emplace_back("system", "You are a helpful assistant.");

    napi_value result;
    napi_create_string_utf8(env, "ok", NAPI_AUTO_LENGTH, &result);
    return result;
}

// ========== 9. CPU BackendConfig overrides for op precision test ==========
// These globals are consumed by runConvTest / runConvTestInt8 when building
// the CPU Executor. HiAI side is unaffected (its backend has no use for
// BackendConfig). Values map directly onto MNN::BackendConfig::PrecisionMode
// and MemoryMode enums.
static MNN::BackendConfig::PrecisionMode g_cpuPrecision = MNN::BackendConfig::Precision_Normal;
static MNN::BackendConfig::MemoryMode    g_cpuMemory    = MNN::BackendConfig::Memory_Normal;

static MNN::BackendConfig makeCpuBackendConfig() {
    MNN::BackendConfig cfg;
    cfg.precision = g_cpuPrecision;
    cfg.memory    = g_cpuMemory;
    return cfg;
}

static const char* precisionName(MNN::BackendConfig::PrecisionMode p) {
    switch (p) {
        case MNN::BackendConfig::Precision_Normal:    return "Normal(fp32)";
        case MNN::BackendConfig::Precision_High:      return "High(fp32)";
        case MNN::BackendConfig::Precision_Low:       return "Low(fp16/ARM82)";
        case MNN::BackendConfig::Precision_Low_BF16:  return "Low_BF16";
        default:                                      return "?";
    }
}
static const char* memoryName(MNN::BackendConfig::MemoryMode m) {
    switch (m) {
        case MNN::BackendConfig::Memory_Normal: return "Normal";
        case MNN::BackendConfig::Memory_High:   return "High";
        case MNN::BackendConfig::Memory_Low:    return "Low";
        default:                                return "?";
    }
}

static napi_value SetCpuPrecision(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char mode[32] = {0}; size_t len = 0;
    if (argc >= 1) napi_get_value_string_utf8(env, args[0], mode, sizeof(mode), &len);
    if      (std::strcmp(mode, "high") == 0)     g_cpuPrecision = MNN::BackendConfig::Precision_High;
    else if (std::strcmp(mode, "low") == 0)      g_cpuPrecision = MNN::BackendConfig::Precision_Low;
    else if (std::strcmp(mode, "low_bf16") == 0) g_cpuPrecision = MNN::BackendConfig::Precision_Low_BF16;
    else                                         g_cpuPrecision = MNN::BackendConfig::Precision_Normal;
    LOGI("cpu precision=%{public}s", precisionName(g_cpuPrecision));
    napi_value ret; napi_create_string_utf8(env, "ok", 2, &ret); return ret;
}

static napi_value SetCpuMemory(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char mode[32] = {0}; size_t len = 0;
    if (argc >= 1) napi_get_value_string_utf8(env, args[0], mode, sizeof(mode), &len);
    if      (std::strcmp(mode, "high") == 0) g_cpuMemory = MNN::BackendConfig::Memory_High;
    else if (std::strcmp(mode, "low") == 0)  g_cpuMemory = MNN::BackendConfig::Memory_Low;
    else                                     g_cpuMemory = MNN::BackendConfig::Memory_Normal;
    LOGI("cpu memory=%{public}s", memoryName(g_cpuMemory));
    napi_value ret; napi_create_string_utf8(env, "ok", 2, &ret); return ret;
}

// ========== 10. HiAI Conv mode override (auto / matmul / conv) ==========
// Mirrors HIAI_CONV_MODE env consumed by HiAIConvExecution.cpp.
// Must be called BEFORE opTest (env is read during compileHiAIModel).
static napi_value SetConvMode(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char mode[32] = {0};
    size_t len = 0;
    if (argc >= 1) {
        napi_get_value_string_utf8(env, args[0], mode, sizeof(mode), &len);
    }

    if (len == 0 || std::strcmp(mode, "auto") == 0) {
        unsetenv("HIAI_CONV_MODE");
        LOGI("HIAI_CONV_MODE unset (auto)");
    } else {
        setenv("HIAI_CONV_MODE", mode, 1);
        LOGI("HIAI_CONV_MODE=%{public}s", mode);
    }
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}

// ========== 10b. HiAI int8 quant path override ==========
// Mirrors HIAI_CONV_QUANT env consumed by HiAIConvExecution.cpp.
// Values:
//   auto / on (default): weight-only int8 — x_quant_type=0, filter int8 per-OC.
//                        fp16 CUBE MAC; int8 just compresses weight storage.
//   full:                genuine int8×int8 inside QuantizedConvolution —
//                        x_quant_type=1, x_quant_scale from HIAI_INT8_X_SCALE.
//   matmul_int8:         QuantizeV2 → MatMul(uint8×int8→int32) → DequantizeV2.
//                        Real int8 CUBE MAC + MatMul engine + per-channel
//                        weight quant via DequantizeV2.deq_scale. Only active
//                        when the op shape is 1×1 linear; other shapes
//                        degrade to the weight-only path automatically.
//   off:                 legacy — dequantize to fp32 at compile time.
// Must be called BEFORE opTest (env is read during compileHiAIModel).
static napi_value SetConvQuant(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char mode[32] = {0};
    size_t len = 0;
    if (argc >= 1) {
        napi_get_value_string_utf8(env, args[0], mode, sizeof(mode), &len);
    }

    if (len == 0 || std::strcmp(mode, "auto") == 0 || std::strcmp(mode, "on") == 0) {
        unsetenv("HIAI_CONV_QUANT");
        LOGI("HIAI_CONV_QUANT unset (auto: weight-only int8)");
    } else {
        setenv("HIAI_CONV_QUANT", mode, 1);
        LOGI("HIAI_CONV_QUANT=%{public}s", mode);
    }
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}

// ========== 10c. HiAI int8 x_scale override (used only in 'full' mode) =========
// Sets HIAI_INT8_X_SCALE consumed by HiAIConvExecution.cpp when building a
// QuantizedConvolution with x_quant_type=1. Pass 0 (or any <=0) to clear.
static napi_value SetInt8XScale(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    double v = 0.0;
    if (argc >= 1) {
        napi_get_value_double(env, args[0], &v);
    }
    if (v > 0.0 && std::isfinite(v)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%.8g", v);
        setenv("HIAI_INT8_X_SCALE", buf, 1);
        LOGI("HIAI_INT8_X_SCALE=%{public}s", buf);
    } else {
        unsetenv("HIAI_INT8_X_SCALE");
        LOGI("HIAI_INT8_X_SCALE unset (default 1/127)");
    }
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}

// Select which OM source the offline-style loader prefers for NPU chunks.
//   "online" / "cache" / "1" / "true"  -> prefer the online-compilation cache
//   "offline" / "om"  / "0" / "false"  -> prefer the pre-compiled offline .om
// The non-preferred source is still used to fill chunks the preferred one lacks.
static napi_value SetOmSource(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    bool preferOnline = true;  // default: online cache first
    if (argc >= 1) {
        napi_valuetype type = napi_undefined;
        napi_typeof(env, args[0], &type);
        if (type == napi_boolean) {
            napi_get_value_bool(env, args[0], &preferOnline);
        } else if (type == napi_number) {
            int32_t v = 0;
            napi_get_value_int32(env, args[0], &v);
            preferOnline = (v != 0);
        } else if (type == napi_string) {
            char buf[32] = {0};
            size_t len = 0;
            napi_get_value_string_utf8(env, args[0], buf, sizeof(buf), &len);
            std::string s(buf, len);
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            preferOnline = (s == "1" || s == "true" || s == "online" || s == "cache");
        }
    }

    g_useOnlineOmCache = preferOnline;
    LOGI("OM source preference = %{public}s", preferOnline ? "online cache" : "offline .om");
    printf("[OM] source preference = %s\n", preferOnline ? "online cache" : "offline .om");
    fflush(stdout);

    napi_value ret;
    napi_create_string_utf8(env, preferOnline ? "online" : "offline", NAPI_AUTO_LENGTH, &ret);
    return ret;
}

// Enable/disable releasing each chunk's host-side OM copy once the model has
// been loaded onto the NPU (default: enabled).
//
// The model itself stays resident on the NPU — runChunk talks only to the
// OH_NNExecutor — so this does NOT cause runtime re-loading; it merely drops the
// 6 x ~97MB host buffers after load, easing memory pressure.
//
//   true / "1" / "on"  -> release host buffers after load (default)
//   false / "0" / "off"-> keep the buffers resident (for A/B comparison)
static napi_value SetOmReleaseBuffer(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    bool release = true;  // default: release
    if (argc >= 1) {
        napi_valuetype type = napi_undefined;
        napi_typeof(env, args[0], &type);
        if (type == napi_boolean) {
            napi_get_value_bool(env, args[0], &release);
        } else if (type == napi_number) {
            int32_t v = 0;
            napi_get_value_int32(env, args[0], &v);
            release = (v != 0);
        } else if (type == napi_string) {
            char buf[16] = {0};
            size_t len = 0;
            napi_get_value_string_utf8(env, args[0], buf, sizeof(buf), &len);
            std::string s(buf, len);
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            release = !(s == "0" || s == "false" || s == "off" || s == "no");
        }
    }

    g_omReleaseHostBuffer = release;
    LOGI("OM release host buffer = %{public}s", release ? "on" : "off");
    printf("[OM] release host buffer = %s\n", release ? "on" : "off");
    fflush(stdout);

    napi_value ret;
    napi_create_string_utf8(env, release ? "on" : "off", NAPI_AUTO_LENGTH, &ret);
    return ret;
}

// Set the device-side memory overcommitment (reuse) plan for the NNRt builds.
//
//   "high" / "2"  -> HIAI_DEVICE_MEMORY_REUSE_PLAN_HIGH  (least device memory) <- default
//   "low"  / "1"  -> HIAI_DEVICE_MEMORY_REUSE_PLAN_LOW   (more device memory, better perf)
//   "unset"/ "0"  -> HIAI_DEVICE_MEMORY_REUSE_PLAN_UNSET (NNRt default, no overcommit)
//
// This executor keeps ALL visual chunks resident at once, whereas the engine's
// own HiAI_MR path holds only one model at a time. Without overcommit the 6
// chunks' feature maps exhaust device memory and e.g. the 4th load fails with
// "AllocateFeatureMapMemory failed". Call before loadModel().
static napi_value SetOmMemoryReusePlan(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    int plan = 2;  // default: HIGH
    if (argc >= 1) {
        napi_valuetype type = napi_undefined;
        napi_typeof(env, args[0], &type);
        if (type == napi_number) {
            napi_get_value_int32(env, args[0], &plan);
        } else if (type == napi_string) {
            char buf[16] = {0};
            size_t len = 0;
            napi_get_value_string_utf8(env, args[0], buf, sizeof(buf), &len);
            std::string s(buf, len);
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            if (s == "0" || s == "unset" || s == "none") {
                plan = 0;
            } else if (s == "1" || s == "low") {
                plan = 1;
            } else {
                plan = 2;  // "2" / "high" / anything else
            }
        } else if (type == napi_boolean) {
            // Convenience: true -> HIGH, false -> UNSET.
            bool b = false;
            napi_get_value_bool(env, args[0], &b);
            plan = b ? 2 : 0;
        }
    }
    if (plan < 0 || plan > 2) plan = 2;

    g_omMemoryReusePlan = plan;
    HIAIModelManager::SetDeviceMemoryReusePlan(plan);
    HarmonyCannPluginExecutor::setDeviceMemoryReusePlan(plan);
    const char *name = plan == 0 ? "UNSET" : (plan == 1 ? "LOW" : "HIGH");
    LOGI("OM device memory reuse plan = %{public}s", name);
    printf("[OM] device memory reuse plan = %s (%d)\n", name, plan);
    fflush(stdout);

    napi_value ret;
    napi_create_string_utf8(env, name, NAPI_AUTO_LENGTH, &ret);
    return ret;
}

// Prefer the engine's HiAI (NPUBackend) path with eager warm-up for the visual
// NPU chunks.
//
//   true  (default) -> do not inject the NNRt/OM executor; the chunks run
//          through the engine's HiAI backend (fast) and are built/loaded during
//          loadModel() instead of on the first image turn (the online OM cache
//          is still used via [NPU_CACHE]).
//   false -> inject HiaiNpuChunkExecutor (NNRt + pre-compiled OM).
//
// Optional second argument overrides the visual sequence length used by the
// warm-up (default 608, matching the <hw>600,270</hw> the UI sends). Must be
// called before loadModel().
static napi_value SetHiaiPrewarm(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    bool enable = g_preferHiaiPrewarm;
    if (argc >= 1) {
        napi_valuetype type = napi_undefined;
        napi_typeof(env, args[0], &type);
        if (type == napi_boolean) {
            napi_get_value_bool(env, args[0], &enable);
        } else if (type == napi_number) {
            int32_t v = 0;
            napi_get_value_int32(env, args[0], &v);
            enable = (v != 0);
        } else if (type == napi_string) {
            char buf[16] = {0};
            size_t len = 0;
            napi_get_value_string_utf8(env, args[0], buf, sizeof(buf), &len);
            std::string s(buf, len);
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            enable = !(s == "0" || s == "false" || s == "off" || s == "no");
        }
    }
    int seqLen = g_hiaiPrewarmSeqLen;
    if (argc >= 2) {
        napi_valuetype t2 = napi_undefined;
        napi_typeof(env, args[1], &t2);
        if (t2 == napi_number) {
            int32_t v = 0;
            napi_get_value_int32(env, args[1], &v);
            if (v > 0) seqLen = (int)v;
        }
    }

    g_preferHiaiPrewarm = enable;
    if (seqLen > 0) g_hiaiPrewarmSeqLen = seqLen;
    LOGI("HiAI prewarm = %{public}s (seq=%{public}d)", enable ? "on" : "off", seqLen);
    printf("[OM] HiAI prewarm = %s (seq=%d)\n", enable ? "on" : "off", seqLen);
    fflush(stdout);

    napi_value ret;
    napi_create_string_utf8(env, enable ? "on" : "off", NAPI_AUTO_LENGTH, &ret);
    return ret;
}

// ========== 10d. OMC Visual Block NPU Test (HarmonyOS NNRT API) ==========

struct OmcTestAsyncData {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string modelDir;
    std::string result;
};

static void OmcTestExecute(napi_env env, void* data) {
    auto* d = static_cast<OmcTestAsyncData*>(data);

    // 1. Find model file in modelDir by suffix
    static const std::string kModelSuffix = ".omc";  // change to ".om" for OM models
    std::string omcPath;
    DIR* dir = opendir(d->modelDir.c_str());
    if (!dir) { d->result = "{\"ok\":false,\"error\":\"cannot open modelDir\"}"; return; }
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name(entry->d_name);
        if (name.size() >= kModelSuffix.size() &&
            name.compare(name.size() - kModelSuffix.size(), kModelSuffix.size(), kModelSuffix) == 0) {
            omcPath = d->modelDir + "/" + name;
            break;
        }
    }
    closedir(dir);
    if (omcPath.empty()) { d->result = "{\"ok\":false,\"error\":\"no *" + kModelSuffix + " file found\"}"; return; }
    LOGI("OMC file: %{public}s", omcPath.c_str());

    // Read OMC file into buffer (POSIX)
    int fd = open(omcPath.c_str(), O_RDONLY);
    if (fd < 0) {
        LOGE("OMC open failed: %{public}s (errno=%{public}d)", omcPath.c_str(), errno);
        d->result = "{\"ok\":false,\"error\":\"cannot open omc file\"}";
        return;
    }
    off_t modelSize = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    std::unique_ptr<uint8_t[]> modelData = std::make_unique<uint8_t[]>(modelSize);
    ssize_t n = read(fd, modelData.get(), modelSize);
    close(fd);
    if (n != (ssize_t)modelSize) {
        LOGE("OMC read incomplete: %{public}zd / %{public}lld", n, (long long)modelSize);
        d->result = "{\"ok\":false,\"error\":\"read omc file incomplete\"}";
        return;
    }
    LOGI("OMC model size: %{public}lld bytes", (long long)modelSize);

    // 2. Compatibility check
    HiAI_Compatibility comp = HMS_HiAICompatibility_CheckFromBuffer(modelData.get(), modelSize);
    LOGI("OMC model compatibility: %{public}d", (int)comp);

    // 3. Load model via NNRT
    OH_NN_ReturnCode ret = HIAIModelManager::GetInstance().LoadModelFromBuffer(modelData.get(), modelSize);
    if (ret != OH_NN_SUCCESS) {
        LOGE("OMC LoadModelFromBuffer failed: %{public}d", (int)ret);
        d->result = "{\"ok\":false,\"error\":\"LoadModelFromBuffer failed, ret=" + std::to_string(ret) + "\"}";
        return;
    }
    LOGI("OMC LoadModel OK");

    // 4. Init I/O tensors (shapes auto-detected from model)
    ret = HIAIModelManager::GetInstance().InitIOTensors();
    if (ret != OH_NN_SUCCESS) {
        LOGE("OMC InitIOTensors failed: %{public}d", (int)ret);
        d->result = "{\"ok\":false,\"error\":\"InitIOTensors failed, ret=" + std::to_string(ret) + "\"}";
        return;
    }

    // 5. Fill input data (dummy 0.1) with exact sizes
    int S = 608;
    struct {
        std::vector<float> buf;
        const char* name;
    } bufs[3] = {
        {std::vector<float>(2 * S * 64, 0.1f),   "rotary_pos_emb"},
        {std::vector<float>(1 * S * 1024, 0.1f), "hidden_states_in"},
        {std::vector<float>(1 * S * S, 0.1f),    "attention_mask"},
    };
    int nIn = HIAIModelManager::GetInstance().GetInputCount();
    for (int i = 0; i < nIn; i++) {
        size_t inSize = HIAIModelManager::GetInstance().GetInputSize(i) / sizeof(float);
        bool matched = false;
        for (int j = 0; j < 3; j++) {
            if (inSize == bufs[j].buf.size()) {
                ret = HIAIModelManager::GetInstance().SetInputData(i, bufs[j].buf.data(), bufs[j].buf.size());
                if (ret != OH_NN_SUCCESS) {
                    LOGE("OMC SetInputData[%d](%s) failed", i, bufs[j].name);
                    d->result = "{\"ok\":false,\"error\":\"SetInputData failed\"}";
                    return;
                }
                LOGI("OMC input[%d] size=%zu floats -> %s", i, inSize, bufs[j].name);
                matched = true;
                break;
            }
        }
        if (!matched) {
            LOGE("OMC input[%d] size=%zu floats, expected %zu/%zu/%zu",
                 i, inSize, bufs[0].buf.size(), bufs[1].buf.size(), bufs[2].buf.size());
            d->result = "{\"ok\":false,\"error\":\"input size mismatch\"}";
            return;
        }
    }

    // 6. Run
    auto t0 = std::chrono::high_resolution_clock::now();
    ret = HIAIModelManager::GetInstance().RunModel();
    auto t1 = std::chrono::high_resolution_clock::now();
    double latencyMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // Read output (tensor is still valid right after RunSync)
    std::ostringstream json;
    json << "{\"ok\":" << (ret == OH_NN_SUCCESS ? "true" : "false");
    json << ",\"runRet\":" << (int)ret;
    json << ",\"latencyMs\":" << latencyMs;

    if (ret == OH_NN_SUCCESS) {
        int nOut = HIAIModelManager::GetInstance().GetOutputCount();
        json << ",\"outputCount\":" << nOut;
        json << ",\"outputs\":{";
        for (int oi = 0; oi < nOut; oi++) {
            if (oi) json << ",";
            LOGI("OMC step_get_data out=%{public}d", oi);
            auto outData = HIAIModelManager::GetInstance().GetOutputData(oi);
            LOGI("OMC data_ok out=%{public}d size=%{public}zu", oi, outData.size());
            json << "\"out" << oi << "\":{\"size\":" << outData.size();
            if (!outData.empty()) {
                json << ",\"sample\":[";
                for (size_t j = 0; j < std::min(outData.size(), (size_t)5); j++) {
                    if (j) json << ",";
                    json << outData[j];
                }
                json << "]";
            }
            json << "}";
        }
        json << "}";
    }
    json << "}";
    LOGI("OMC test done");
    HIAIModelManager::GetInstance().UnloadModel();
    d->result = json.str();
}

static void OmcTestComplete(napi_env env, napi_status status, void* data) {
    auto* d = static_cast<OmcTestAsyncData*>(data);
    napi_value result;
    napi_create_string_utf8(env, d->result.c_str(), d->result.size(), &result);
    napi_resolve_deferred(env, d->deferred, result);
    napi_delete_async_work(env, d->work);
    delete d;
}

static napi_value OmcTestAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* d = new OmcTestAsyncData();
    if (argc >= 1) {
        size_t len = 0;
        napi_get_value_string_utf8(env, args[0], nullptr, 0, &len);
        d->modelDir.resize(len);
        napi_get_value_string_utf8(env, args[0], &d->modelDir[0], len + 1, &len);
    }
    napi_value promise, resourceName;
    napi_create_promise(env, &d->deferred, &promise);
    napi_create_string_utf8(env, "OmcTest", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, OmcTestExecute, OmcTestComplete, d, &d->work);
    napi_queue_async_work(env, d->work);
    return promise;
}

// ========== 9b. CANN .omc Plugin 动态 Shape LLM 多档位测试 ==========
static void CannLlmPluginTestExecute(napi_env env, void* data) {
    auto* d = static_cast<OmcTestAsyncData*>(data);
    LOGI("CannLlmPluginTest start: %{public}s", d->modelDir.c_str());
    d->result = RunCannLlmPluginSelfTest(d->modelDir);
    LOGI("CannLlmPluginTest done");
}

static napi_value CannLlmPluginTestAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* d = new OmcTestAsyncData();
    if (argc >= 1) {
        size_t len = 0;
        napi_get_value_string_utf8(env, args[0], nullptr, 0, &len);
        d->modelDir.resize(len);
        napi_get_value_string_utf8(env, args[0], &d->modelDir[0], len + 1, &len);
    }
    napi_value promise, resourceName;
    napi_create_promise(env, &d->deferred, &promise);
    napi_create_string_utf8(env, "CannLlmPluginTest", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, CannLlmPluginTestExecute, OmcTestComplete, d, &d->work);
    napi_queue_async_work(env, d->work);
    return promise;
}

static napi_value GetCannPluginStatus(napi_env env, napi_callback_info info) {
    std::string status = GetCannPluginStatusJson();
    napi_value ret;
    napi_create_string_utf8(env, status.c_str(), status.size(), &ret);
    return ret;
}

// ========== 10. 单算子精度测试 (Convolution on CPU vs HiAI Delegate) ==========
using namespace MNN::Express;

// batch: input batch size (N); warmup/repeat: timing iterations
static std::string runConvTest(int ic, int oc, int ih, int iw, int kh, int kw,
                               int strideH, int strideW, int group,
                               int batch = 1, int warmup = 3, int repeat = 10) {
    std::ostringstream log;
    log << "=== Conv Test: N=" << batch << " ic=" << ic << " oc=" << oc
        << " ih=" << ih << " iw=" << iw
        << " kh=" << kh << " kw=" << kw
        << " stride=" << strideH << " group=" << group << " ===\n";

    int weightSize = oc * (ic / group) * kh * kw;
    std::vector<float> weight(weightSize);
    std::vector<float> bias(oc);
    for (int i = 0; i < weightSize; i++) weight[i] = (float)((i % 7) - 3) * 0.1f;
    for (int i = 0; i < oc; i++) bias[i] = (float)((i % 5) - 2) * 0.05f;

    int inputSize = batch * ic * ih * iw;
    std::vector<float> inputData(inputSize);
    for (int i = 0; i < inputSize; i++) inputData[i] = (float)((i % 11) - 5) * 0.1f;

    using Clock = std::chrono::high_resolution_clock;
    using Ms    = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };

    // ── CPU ──────────────────────────────────────────────────────────────
    log << "CPU cfg: memory=" << memoryName(g_cpuMemory)
        << " precision=" << precisionName(g_cpuPrecision) << "\n";
    std::vector<float> cpuOutput;
    double cpuFirstMs = -1, cpuAvgMs = -1;
    std::vector<double> cpuWarmupMs;
    {
        auto exe = Executor::newExecutor(MNN_FORWARD_CPU, makeCpuBackendConfig(), 1);
        ExecutorScope scope(exe);
        auto x = _Input({batch, ic, ih, iw}, NCHW);
        ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
        auto convWeight = weight;
        auto convBias   = bias;
        auto y = _Conv(std::move(convWeight), std::move(convBias), x,
                       {ic, oc}, {kw, kh}, VALID, {strideW, strideH}, {1, 1}, group);
        y = _Convert(y, NCHW);

        // first call: includes kernel selection + weight packing
        auto t0 = Clock::now();
        auto ptr = y->readMap<float>();
        cpuFirstMs = elapsed(t0, Clock::now());
        if (!ptr) { log << "ERROR: CPU conv output is null\n"; return log.str(); }
        cpuOutput.assign(ptr, ptr + y->getInfo()->size);
        log << "CPU output: " << cpuOutput.size() << " elems  shape="
            << y->getInfo()->dim[0] << "x" << y->getInfo()->dim[1]
            << "x" << y->getInfo()->dim[2] << "x" << y->getInfo()->dim[3] << "\n";

        // warmup – record each iteration
        for (int i = 0; i < warmup; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            auto tw0 = Clock::now();
            y->readMap<float>();
            cpuWarmupMs.push_back(elapsed(tw0, Clock::now()));
        }
        // steady-state
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            y->readMap<float>();
        }
        cpuAvgMs = elapsed(ts0, Clock::now()) / repeat;
    }

    // ── HiAI ─────────────────────────────────────────────────────────────
    std::vector<float> hiaiOutput;
    double hiaiFirstMs = -1, hiaiAvgMs = -1;
    std::vector<double> hiaiWarmupMs;
    {
        auto exe = Executor::newExecutor(MNN_FORWARD_USER_1, MNN::BackendConfig(), 1);
        ExecutorScope scope(exe);
        auto x = _Input({batch, ic, ih, iw}, NCHW);
        ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
        auto convWeight = weight;
        auto convBias   = bias;
        auto y = _Conv(std::move(convWeight), std::move(convBias), x,
                       {ic, oc}, {kw, kh}, VALID, {strideW, strideH}, {1, 1}, group);
        y = _Convert(y, NCHW);

        // first call: includes BuildIRModel + Load + 1st NPU inference
        auto t0 = Clock::now();
        auto ptr = y->readMap<float>();
        hiaiFirstMs = elapsed(t0, Clock::now());
        if (!ptr) { log << "ERROR: HiAI conv output is null (backend not available?)\n"; return log.str(); }
        hiaiOutput.assign(ptr, ptr + y->getInfo()->size);
        log << "HiAI output: " << hiaiOutput.size() << " elems\n";

        // warmup – record each iteration
        for (int i = 0; i < warmup; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            auto tw0 = Clock::now();
            y->readMap<float>();
            hiaiWarmupMs.push_back(elapsed(tw0, Clock::now()));
        }
        // steady-state
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            y->readMap<float>();
        }
        hiaiAvgMs = elapsed(ts0, Clock::now()) / repeat;
    }

    // ── Precision ────────────────────────────────────────────────────────
    if (cpuOutput.size() != hiaiOutput.size()) {
        log << "FAIL: size mismatch CPU=" << cpuOutput.size()
            << " HiAI=" << hiaiOutput.size() << "\n";
        return log.str();
    }
    float maxRef = 0.0f;
    for (auto v : cpuOutput) maxRef = std::max(maxRef, std::abs(v));
    if (maxRef < 1e-6f) maxRef = 1e-6f;
    float maxDiff = 0.0f;
    int maxDiffIdx = 0, failCount = 0;
    for (int i = 0; i < (int)cpuOutput.size(); i++) {
        float diff = std::abs(cpuOutput[i] - hiaiOutput[i]);
        if (diff > maxDiff) { maxDiff = diff; maxDiffIdx = i; }
        if (diff / maxRef > 0.01f) failCount++;
    }
    float relError = maxDiff / maxRef;
    log << "max|ref|=" << maxRef << "  maxDiff=" << maxDiff
        << "  relErr=" << (relError * 100.0f) << "%"
        << "  @idx=" << maxDiffIdx << "\n";
    log << "fail_count=" << failCount << "/" << cpuOutput.size() << "\n";

    // ── Timing report ────────────────────────────────────────────────────
    char buf[256];
    // CPU
    snprintf(buf, sizeof(buf), "CPU  first=%.2fms", cpuFirstMs);
    log << buf;
    for (int i = 0; i < (int)cpuWarmupMs.size(); i++) {
        snprintf(buf, sizeof(buf), "  w%d=%.2fms", i, cpuWarmupMs[i]);
        log << buf;
    }
    snprintf(buf, sizeof(buf), "  steady(x%d)=%.2fms\n", repeat, cpuAvgMs);
    log << buf;

    // HiAI
    snprintf(buf, sizeof(buf), "HiAI first=%.2fms(compile+infer)", hiaiFirstMs);
    log << buf;
    for (int i = 0; i < (int)hiaiWarmupMs.size(); i++) {
        snprintf(buf, sizeof(buf), "  w%d=%.2fms", i, hiaiWarmupMs[i]);
        log << buf;
    }
    snprintf(buf, sizeof(buf), "  steady(x%d)=%.2fms\n", repeat, hiaiAvgMs);
    log << buf;

    // speedup
    snprintf(buf, sizeof(buf),
             "speedup(steady) CPU/HiAI=%.2fx  (>1=NPU faster)\n",
             hiaiAvgMs > 0 ? cpuAvgMs / hiaiAvgMs : 0.0);
    log << buf;

    if (relError < 0.01f) {
        log << "PASS\n";
    } else if (relError < 0.05f) {
        log << "WARN: relErr=" << (relError * 100.0f) << "% (>1% threshold)\n";
    } else {
        log << "FAIL: relErr=" << (relError * 100.0f) << "% (>5%)\n";
    }

    return log.str();
}

// Per-channel int8 symmetric quant helper — thin wrapper around the public
// MNN::Express::_HybridInt8Conv (DynamicQuant-style float-IO + int8 weight).
// Equivalent to what mnn_converter.py::rebuild_linear emits for
// --quant_bit=8 --quant_block=0 (channel-wise).
static MNN::Express::VARP _PerChannelInt8Conv(
    const std::vector<float>& weight,
    const std::vector<float>& bias,
    MNN::Express::VARP x,
    int ic, int oc, int kh, int kw,
    int strideH, int strideW, int group) {
    using namespace MNN::Express;
    std::vector<float> w = weight;
    std::vector<float> b = bias;
    return _HybridInt8Conv(std::move(w), std::move(b), x,
                           /*channel=*/{ic, oc},
                           /*kernelSize=*/{kw, kh},
                           /*pad=*/VALID,
                           /*stride=*/{strideW, strideH},
                           /*dilate=*/{1, 1},
                           /*group=*/group,
                           /*pads=*/{0, 0},
                           /*relu=*/false, /*relu6=*/false,
                           /*nbits=*/8, /*quantBlock=*/0);
}

// ── Int8 per-channel variant of runConvTest ───────────────────────────────
// CPU side: MNN picks the DynamicQuant hybrid int8 kernel (float I/O, int8 weight).
// HiAI side: by default (HIAI_CONV_QUANT=auto) HiAIConvExecution now builds a
//            hiai::op::QuantizedConvolution graph with DT_INT8 filter +
//            per-OC filter_quant_scales, so the Da Vinci CUBE runs its
//            int8 MAC path. Set HIAI_CONV_QUANT=off to fall back to the
//            legacy dequant-to-fp32 Convolution/MatMul graph for comparison.
static std::string runConvTestInt8(int ic, int oc, int ih, int iw, int kh, int kw,
                                    int strideH, int strideW, int group,
                                    int batch = 1, int warmup = 3, int repeat = 10) {
    using namespace MNN::Express;
    std::ostringstream log;
    log << "=== INT8 per-channel: N=" << batch << " ic=" << ic << " oc=" << oc
        << " ih=" << ih << " iw=" << iw
        << " kh=" << kh << " kw=" << kw
        << " stride=" << strideH << " group=" << group << " ===\n";

    int weightSize = oc * (ic / group) * kh * kw;
    std::vector<float> weight(weightSize);
    std::vector<float> bias(oc);
    for (int i = 0; i < weightSize; i++) weight[i] = (float)((i % 7) - 3) * 0.1f;
    for (int i = 0; i < oc; i++) bias[i] = (float)((i % 5) - 2) * 0.05f;

    int inputSize = batch * ic * ih * iw;
    std::vector<float> inputData(inputSize);
    for (int i = 0; i < inputSize; i++) inputData[i] = (float)((i % 11) - 5) * 0.1f;

    using Clock = std::chrono::high_resolution_clock;
    using Ms    = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };

    // ── CPU (int8 per-channel weight, fp32/fp16 I/O depending on config) ──
    // Note: int8 weight is only kept when memory==Memory_Low (gated by
    // MNN_LOW_MEMORY). If user picks Memory_Normal/High, weights will be
    // dequantized to fp32 at load time and CPU will fall back to the same
    // kernel as the fp32 test — useful for A/B inspection.
    log << "CPU cfg: memory=" << memoryName(g_cpuMemory)
        << " precision=" << precisionName(g_cpuPrecision);
    if (g_cpuMemory != MNN::BackendConfig::Memory_Low) {
        log << "  [WARN: non-Low memory → int8 weights get dequantized]";
    }
    log << "\n";
    std::vector<float> cpuOutput;
    double cpuFirstMs = -1, cpuAvgMs = -1;
    std::vector<double> cpuWarmupMs;
    {
        auto exe = Executor::newExecutor(MNN_FORWARD_CPU, makeCpuBackendConfig(), 1);
        ExecutorScope scope(exe);
        auto x = _Input({batch, ic, ih, iw}, NCHW);
        ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
        auto y = _PerChannelInt8Conv(weight, bias, x, ic, oc, kh, kw,
                                     strideH, strideW, group);
        y = _Convert(y, NCHW);

        auto t0 = Clock::now();
        auto ptr = y->readMap<float>();
        cpuFirstMs = elapsed(t0, Clock::now());
        if (!ptr) { log << "ERROR: CPU int8 output null\n"; return log.str(); }
        cpuOutput.assign(ptr, ptr + y->getInfo()->size);

        for (int i = 0; i < warmup; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            auto tw0 = Clock::now();
            y->readMap<float>();
            cpuWarmupMs.push_back(elapsed(tw0, Clock::now()));
        }
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            y->readMap<float>();
        }
        cpuAvgMs = elapsed(ts0, Clock::now()) / repeat;
    }

    // ── HiAI (same quant op; HiAIConvExecution dequant to fp32 internally) ──
    std::vector<float> hiaiOutput;
    double hiaiFirstMs = -1, hiaiAvgMs = -1;
    std::vector<double> hiaiWarmupMs;
    {
        // In 'full' / 'matmul_int8' int8 modes the NPU needs a fixed x_scale
        // at compile time. Auto-calibrate from the test input's amax so the
        // A/B is semantically meaningful (user doesn't have to guess).
        const char* qm = std::getenv("HIAI_CONV_QUANT");
        bool needXScale = qm != nullptr &&
                          (std::strcmp(qm, "full")        == 0 ||
                           std::strcmp(qm, "matmul_int8") == 0 ||
                           std::strcmp(qm, "fc_int8")     == 0);
        if (needXScale) {
            float amax = 1e-8f;
            for (int i = 0; i < inputSize; i++) {
                float v = std::fabs(inputData[i]);
                if (v > amax) amax = v;
            }
            float xScale = amax / 127.0f;
            char buf[64];
            snprintf(buf, sizeof(buf), "%.8g", xScale);
            setenv("HIAI_INT8_X_SCALE", buf, 1);
            log << qm << " x_scale (amax/127) = " << buf << "\n";
        }

        auto exe = Executor::newExecutor(MNN_FORWARD_USER_1, MNN::BackendConfig(), 1);
        ExecutorScope scope(exe);
        auto x = _Input({batch, ic, ih, iw}, NCHW);
        ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
        auto y = _PerChannelInt8Conv(weight, bias, x, ic, oc, kh, kw,
                                     strideH, strideW, group);
        y = _Convert(y, NCHW);

        auto t0 = Clock::now();
        auto ptr = y->readMap<float>();
        hiaiFirstMs = elapsed(t0, Clock::now());
        if (!ptr) { log << "ERROR: HiAI int8 output null\n"; return log.str(); }
        hiaiOutput.assign(ptr, ptr + y->getInfo()->size);

        for (int i = 0; i < warmup; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            auto tw0 = Clock::now();
            y->readMap<float>();
            hiaiWarmupMs.push_back(elapsed(tw0, Clock::now()));
        }
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; i++) {
            ::memcpy(x->writeMap<float>(), inputData.data(), inputSize * sizeof(float));
            y->readMap<float>();
        }
        hiaiAvgMs = elapsed(ts0, Clock::now()) / repeat;
    }

    // ── Precision vs each other ─────────────────────────────────────────
    if (cpuOutput.size() != hiaiOutput.size()) {
        log << "FAIL: size mismatch CPU=" << cpuOutput.size()
            << " HiAI=" << hiaiOutput.size() << "\n";
        return log.str();
    }
    float maxRef = 0.0f;
    for (auto v : cpuOutput) maxRef = std::max(maxRef, std::abs(v));
    if (maxRef < 1e-6f) maxRef = 1e-6f;
    float maxDiff = 0.0f;
    int failCount = 0;
    for (int i = 0; i < (int)cpuOutput.size(); i++) {
        float diff = std::abs(cpuOutput[i] - hiaiOutput[i]);
        if (diff > maxDiff) maxDiff = diff;
        if (diff / maxRef > 0.02f) failCount++;  // looser threshold vs fp32 (quant noise)
    }
    float relError = maxDiff / maxRef;
    log << "max|ref|=" << maxRef << "  maxDiff=" << maxDiff
        << "  relErr=" << (relError * 100.0f) << "%"
        << "  fail=" << failCount << "/" << cpuOutput.size() << "\n";

    char buf[256];
    snprintf(buf, sizeof(buf), "CPU  (int8 DynamicQuant) first=%.2fms", cpuFirstMs);
    log << buf;
    for (int i = 0; i < (int)cpuWarmupMs.size(); i++) {
        snprintf(buf, sizeof(buf), "  w%d=%.2fms", i, cpuWarmupMs[i]);
        log << buf;
    }
    snprintf(buf, sizeof(buf), "  steady(x%d)=%.2fms\n", repeat, cpuAvgMs);
    log << buf;

    const char* hiaiLbl = "HiAI (int8 weight, fp16 MAC)";
    if (const char* qm = std::getenv("HIAI_CONV_QUANT")) {
        if      (std::strcmp(qm, "off")         == 0) hiaiLbl = "HiAI (dequant->fp16)";
        else if (std::strcmp(qm, "full")        == 0) hiaiLbl = "HiAI (int8 MAC, Conv)";
        else if (std::strcmp(qm, "matmul_int8") == 0) hiaiLbl = "HiAI (int8 MAC, MatMul chain)";
        else if (std::strcmp(qm, "fc_int8")     == 0) hiaiLbl = "HiAI (int8 MAC, QuantizedFullyConnection)";
    }
    snprintf(buf, sizeof(buf), "%s first=%.2fms(compile+infer)", hiaiLbl, hiaiFirstMs);
    log << buf;
    for (int i = 0; i < (int)hiaiWarmupMs.size(); i++) {
        snprintf(buf, sizeof(buf), "  w%d=%.2fms", i, hiaiWarmupMs[i]);
        log << buf;
    }
    snprintf(buf, sizeof(buf), "  steady(x%d)=%.2fms\n", repeat, hiaiAvgMs);
    log << buf;

    snprintf(buf, sizeof(buf),
             "speedup(steady) CPU/HiAI=%.2fx  (>1=NPU faster)\n",
             hiaiAvgMs > 0 ? cpuAvgMs / hiaiAvgMs : 0.0);
    log << buf;

    if (relError < 0.02f) log << "PASS\n";
    else if (relError < 0.05f) log << "WARN: relErr=" << (relError * 100.0f) << "% (>2%)\n";
    else log << "FAIL: relErr=" << (relError * 100.0f) << "% (>5%)\n";
    return log.str();
}

// ── Attention (fused OpType_Attention) precision test ────────────────────
// Builds a 4-input VARP graph (Q,K,V,[mask]) with _Attention, serializes it
// once via Variable::save, then loads it back as a Module twice — once with
// a CPU RuntimeManager and once with a HiAI NPU (MNN_FORWARD_USER_0)
// RuntimeManager. Going through Module (rather than raw VARP + ExecutorScope)
// is the only path where Variable::save populates the op's inputIndexes/
// outputIndexes — the Express lazy-eval path leaves those null, which
// NPUAttention::onResize dereferences at line 68 → SIGSEGV.
static std::string runAttentionTest(int batch, int seqLen, int numHead, int headDim,
                                    bool useMask,
                                    int warmup = 1, int repeat = 2) {
    std::ostringstream log;
    log << "=== Attention Test: B=" << batch << " S=" << seqLen
        << " H=" << numHead << " D=" << headDim
        << " mask=" << (useMask ? "yes" : "no") << " ===\n";

    const int qkvElem  = batch * seqLen * numHead * headDim;
    const int maskElem = batch * seqLen * seqLen;
    std::vector<float> qData(qkvElem), kData(qkvElem), vData(qkvElem);
    std::vector<float> maskData(useMask ? maskElem : 0, 0.0f);
    // Deterministic small-magnitude inputs so softmax stays numerically
    // stable across fp32/fp16 paths — we're measuring algorithmic divergence
    // between CPU and NPU, not fp over/underflow.
    for (int i = 0; i < qkvElem; i++) qData[i] = (float)((i % 13) - 6) * 0.02f;
    for (int i = 0; i < qkvElem; i++) kData[i] = (float)((i % 11) - 5) * 0.02f;
    for (int i = 0; i < qkvElem; i++) vData[i] = (float)((i % 9)  - 4) * 0.05f;
    // Mask stays all-zero (every position visible) — matches Qwen3VL visual
    // encoder where a single-image packed sequence has no boundaries to hide.
    (void)maskData;

    using Clock = std::chrono::high_resolution_clock;
    using Ms    = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };

    // ── Build VARP graph once and serialize to a buffer ──────────────────
    // The buffer is constructed under the default (CPU) executor scope. No
    // kernels run here — Variable::save just walks the Expr tree and writes
    // a flatbuffer, filling inputIndexes/outputIndexes from tensor positions.
    std::vector<int8_t> graphBuffer;
    {
        auto q = _Input({batch, seqLen, numHead, headDim}, NCHW);
        auto k = _Input({batch, seqLen, numHead, headDim}, NCHW);
        auto v = _Input({batch, seqLen, numHead, headDim}, NCHW);
        q->setName("attn_q");
        k->setName("attn_k");
        v->setName("attn_v");
        VARP mask = nullptr;
        if (useMask) {
            mask = _Input({batch, seqLen, seqLen}, NCHW);
            mask->setName("attn_mask");
        }
        auto y = _Attention(q, k, v, mask, /*kv_cache=*/false);
        if (y.get() == nullptr) {
            log << "ERROR: _Attention returned null (MNN_SUPPORT_TRANSFORMER_FUSE off?)\n";
            return log.str();
        }
        y->setName("attn_out");
        graphBuffer = Variable::save({y});
        if (graphBuffer.empty()) {
            log << "ERROR: Variable::save produced empty buffer\n";
            return log.str();
        }
    }

    // Build a fresh input VARP batch (with real data copied in) for one
    // forward pass. New VARPs per call keeps the Module's input lifetime
    // simple — the Module doesn't reuse host buffers across invocations.
    auto makeInputs = [&]() -> std::vector<VARP> {
        std::vector<VARP> ins;
        auto qv = _Input({batch, seqLen, numHead, headDim}, NCHW);
        ::memcpy(qv->writeMap<float>(), qData.data(), qkvElem * sizeof(float));
        ins.push_back(qv);
        auto kv = _Input({batch, seqLen, numHead, headDim}, NCHW);
        ::memcpy(kv->writeMap<float>(), kData.data(), qkvElem * sizeof(float));
        ins.push_back(kv);
        auto vv = _Input({batch, seqLen, numHead, headDim}, NCHW);
        ::memcpy(vv->writeMap<float>(), vData.data(), qkvElem * sizeof(float));
        ins.push_back(vv);
        if (useMask) {
            auto mv = _Input({batch, seqLen, seqLen}, NCHW);
            ::memcpy(mv->writeMap<float>(), maskData.data(), maskElem * sizeof(float));
            ins.push_back(mv);
        }
        return ins;
    };

    // Per-backend run: build RuntimeManager + Module, do first+warmup+steady.
    // Same code path for CPU and NPU; only the ScheduleConfig.type differs.
    auto runOnBackend = [&](MNNForwardType fwdType,
                            const MNN::BackendConfig& bnCfgIn,
                            std::vector<float>& outVec,
                            double& firstMs,
                            std::vector<double>& warmupLog,
                            double& avgMs,
                            std::string& errOut) -> bool {
        MNN::ScheduleConfig sched;
        sched.type      = fwdType;
        sched.numThread = 1;
        MNN::BackendConfig bnCfg = bnCfgIn; // copy so the ptr we hand out lives
        sched.backendConfig = &bnCfg;

        std::shared_ptr<Executor::RuntimeManager> rtmgr(
            Executor::RuntimeManager::createRuntimeManager(sched));
        if (rtmgr.get() == nullptr) {
            errOut = "createRuntimeManager failed";
            return false;
        }

        // NPUBackend compiles the HiAI OM model at load time and expects a
        // fixed shape — shapeMutable must be false or resize-time shape
        // re-inference would blow away the compiled graph. Mirrors
        // omni.cpp::loadVisual's npuModuleCfg for MNN_FORWARD_USER_0/USER_1.
        Module::Config mcfg;
        if (fwdType == MNN_FORWARD_USER_0 || fwdType == MNN_FORWARD_USER_1) {
            mcfg.shapeMutable = false;
            mcfg.rearrange    = false;
        }

        std::shared_ptr<Module> m(Module::load(
            /*inputs=*/{}, /*outputs=*/{},
            reinterpret_cast<const uint8_t*>(graphBuffer.data()),
            graphBuffer.size(),
            rtmgr, &mcfg));
        if (m.get() == nullptr) {
            errOut = "Module::load returned nullptr";
            return false;
        }

        // ── First call: includes graph compile + weight packing + 1st infer
        auto t0 = Clock::now();
        auto ins = makeInputs();
        auto outs = m->onForward(ins);
        if (outs.empty() || outs[0].get() == nullptr) {
            errOut = "onForward returned empty/null output";
            return false;
        }
        auto ptr = outs[0]->readMap<float>();
        firstMs = elapsed(t0, Clock::now());
        if (ptr == nullptr) {
            errOut = "output readMap returned null";
            return false;
        }
        auto info = outs[0]->getInfo();
        outVec.assign(ptr, ptr + info->size);

        // ── Warmup (per-iteration timing)
        for (int i = 0; i < warmup; i++) {
            auto tw_ins = makeInputs();
            auto tw0 = Clock::now();
            auto o = m->onForward(tw_ins);
            o[0]->readMap<float>();
            warmupLog.push_back(elapsed(tw0, Clock::now()));
        }
        // ── Steady-state average
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; i++) {
            auto st_ins = makeInputs();
            auto o = m->onForward(st_ins);
            o[0]->readMap<float>();
        }
        avgMs = elapsed(ts0, Clock::now()) / repeat;

        // Dump output shape (first pass only — same across iterations).
        if (info != nullptr) {
            std::ostringstream shapeStr;
            for (int d = 0; d < (int)info->dim.size(); d++) {
                shapeStr << info->dim[d] << (d + 1 < (int)info->dim.size() ? "x" : "");
            }
            errOut = shapeStr.str(); // repurpose errOut to return the shape string
        }
        return true;
    };

    // ── CPU ──────────────────────────────────────────────────────────────
    log << "CPU cfg: memory=" << memoryName(g_cpuMemory)
        << " precision=" << precisionName(g_cpuPrecision) << "\n";
    std::vector<float> cpuOutput;
    double cpuFirstMs = -1, cpuAvgMs = -1;
    std::vector<double> cpuWarmupMs;
    std::string cpuInfo;
    if (!runOnBackend(MNN_FORWARD_CPU, makeCpuBackendConfig(),
                      cpuOutput, cpuFirstMs, cpuWarmupMs, cpuAvgMs, cpuInfo)) {
        log << "ERROR: CPU Module path failed (" << cpuInfo << ")\n";
        return log.str();
    }
    log << "CPU output: " << cpuOutput.size() << " elems  shape=" << cpuInfo << "\n";

    // ── HiAI NPU (MNN_FORWARD_USER_0 — the full NPUBackend where
    //    NPUAttention is registered; not the conv-only delegate on USER_1) ─
    std::vector<float> hiaiOutput;
    double hiaiFirstMs = -1, hiaiAvgMs = -1;
    std::vector<double> hiaiWarmupMs;
    std::string hiaiInfo;
    
    // Fix: Set memory mode to High to disable memory reuse for NPU tensor matching
    MNN::BackendConfig npuConfig;
    npuConfig.memory = MNN::BackendConfig::Memory_High;
    
    if (!runOnBackend(MNN_FORWARD_USER_0, npuConfig,
                      hiaiOutput, hiaiFirstMs, hiaiWarmupMs, hiaiAvgMs, hiaiInfo)) {
        log << "ERROR: HiAI NPU Module path failed (" << hiaiInfo << ")\n";
        return log.str();
    }
    log << "HiAI output: " << hiaiOutput.size() << " elems  shape=" << hiaiInfo << "\n";

    // ── Precision ────────────────────────────────────────────────────────
    if (cpuOutput.size() != hiaiOutput.size()) {
        log << "FAIL: size mismatch CPU=" << cpuOutput.size()
            << " HiAI=" << hiaiOutput.size() << "\n";
        return log.str();
    }
    float maxRef = 0.0f;
    for (auto v : cpuOutput) maxRef = std::max(maxRef, std::abs(v));
    if (maxRef < 1e-6f) maxRef = 1e-6f;
    float maxDiff = 0.0f;
    int maxDiffIdx = 0, failCount = 0;
    for (int i = 0; i < (int)cpuOutput.size(); i++) {
        float diff = std::abs(cpuOutput[i] - hiaiOutput[i]);
        if (diff > maxDiff) { maxDiff = diff; maxDiffIdx = i; }
        if (diff / maxRef > 0.01f) failCount++;
    }
    float relError = maxDiff / maxRef;
    log << "max|ref|=" << maxRef << "  maxDiff=" << maxDiff
        << "  relErr=" << (relError * 100.0f) << "%"
        << "  @idx=" << maxDiffIdx << "\n";
    log << "fail_count=" << failCount << "/" << cpuOutput.size() << "\n";

    // ── Timing report ────────────────────────────────────────────────────
    char buf[256];
    snprintf(buf, sizeof(buf), "CPU  first=%.2fms(load+compile+infer)", cpuFirstMs);
    log << buf;
    for (int i = 0; i < (int)cpuWarmupMs.size(); i++) {
        snprintf(buf, sizeof(buf), "  w%d=%.2fms", i, cpuWarmupMs[i]);
        log << buf;
    }
    snprintf(buf, sizeof(buf), "  steady(x%d)=%.2fms\n", repeat, cpuAvgMs);
    log << buf;

    snprintf(buf, sizeof(buf), "HiAI first=%.2fms(load+compile+infer)", hiaiFirstMs);
    log << buf;
    for (int i = 0; i < (int)hiaiWarmupMs.size(); i++) {
        snprintf(buf, sizeof(buf), "  w%d=%.2fms", i, hiaiWarmupMs[i]);
        log << buf;
    }
    snprintf(buf, sizeof(buf), "  steady(x%d)=%.2fms\n", repeat, hiaiAvgMs);
    log << buf;

    snprintf(buf, sizeof(buf),
             "speedup(steady) CPU/HiAI=%.2fx  (>1=NPU faster)\n",
             hiaiAvgMs > 0 ? cpuAvgMs / hiaiAvgMs : 0.0);
    log << buf;

    // Attention through softmax amplifies small fp accumulation errors, so
    // we widen the PASS gate to 2% (vs 1% for conv) but still flag >5% as
    // FAIL — anything past that is a real algorithmic divergence.
    if (relError < 0.02f) {
        log << "PASS\n";
    } else if (relError < 0.05f) {
        log << "WARN: relErr=" << (relError * 100.0f) << "% (>2% threshold)\n";
    } else {
        log << "FAIL: relErr=" << (relError * 100.0f) << "% (>5%)\n";
    }

    return log.str();
}

namespace {

struct ChunkBenchResult {
    VARPS outputs;
    double firstMs = -1.0;
    double avgMs = -1.0;
    std::vector<double> warmupMs;
    std::string info;
};

static bool fileExists(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

static bool isDirectory(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::string readTextFile(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.good()) {
        return "";
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

static size_t skipJsonWs(const std::string& s, size_t i) {
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        ++i;
    }
    return i;
}

static bool findJsonKeyValueStart(const std::string& jsonText,
                                 const std::string& key,
                                 size_t& valuePosOut) {
    std::string needle = "\"" + key + "\"";
    size_t kpos = jsonText.find(needle);
    if (kpos == std::string::npos) return false;
    size_t colon = jsonText.find(':', kpos + needle.size());
    if (colon == std::string::npos) return false;
    valuePosOut = skipJsonWs(jsonText, colon + 1);
    return valuePosOut < jsonText.size();
}

static int extractJsonInt(const std::string& jsonText, const std::string& key, int defaultValue) {
    size_t pos = 0;
    if (!findJsonKeyValueStart(jsonText, key, pos)) return defaultValue;
    bool neg = false;
    if (jsonText[pos] == '-') {
        neg = true;
        ++pos;
    }
    if (pos >= jsonText.size() || !std::isdigit((unsigned char)jsonText[pos])) return defaultValue;
    long long v = 0;
    while (pos < jsonText.size() && std::isdigit((unsigned char)jsonText[pos])) {
        v = v * 10 + (jsonText[pos] - '0');
        ++pos;
    }
    if (neg) v = -v;
    if (v > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
    if (v < std::numeric_limits<int>::min()) return std::numeric_limits<int>::min();
    return (int)v;
}

static std::string extractJsonString(const std::string& jsonText, const std::string& key,
                                     const std::string& defaultValue) {
    size_t pos = 0;
    if (!findJsonKeyValueStart(jsonText, key, pos)) return defaultValue;
    if (jsonText[pos] != '"') return defaultValue;
    ++pos;
    std::string out;
    while (pos < jsonText.size()) {
        char c = jsonText[pos++];
        if (c == '"') break;
        if (c == '\\' && pos < jsonText.size()) {
            char esc = jsonText[pos++];
            if (esc == '"' || esc == '\\' || esc == '/') out.push_back(esc);
            else if (esc == 'b') out.push_back('\b');
            else if (esc == 'f') out.push_back('\f');
            else if (esc == 'n') out.push_back('\n');
            else if (esc == 'r') out.push_back('\r');
            else if (esc == 't') out.push_back('\t');
            else out.push_back(esc);
            continue;
        }
        out.push_back(c);
    }
    if (out.empty()) return defaultValue;
    return out;
}

static int extractChunkIndexFromName(const std::string& name) {
    const std::string prefix = "visual_blocks_npu_";
    const std::string suffix = ".mnn";
    if (name.size() <= prefix.size() + suffix.size()) return std::numeric_limits<int>::max();
    if (name.compare(0, prefix.size(), prefix) != 0) return std::numeric_limits<int>::max();
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return std::numeric_limits<int>::max();
    size_t p = prefix.size();
    if (!std::isdigit((unsigned char)name[p])) return std::numeric_limits<int>::max();
    int v = 0;
    while (p < name.size() - suffix.size() && std::isdigit((unsigned char)name[p])) {
        v = v * 10 + (name[p] - '0');
        ++p;
    }
    if (p != name.size() - suffix.size()) return std::numeric_limits<int>::max();
    return v;
}

static std::string basenameOf(const std::string& path) {
    auto pos = path.find_last_of('/');
    if (pos == std::string::npos) {
        return path;
    }
    return path.substr(pos + 1);
}

static std::vector<std::string> listVisualChunkModels(const std::string& modelDir) {
    std::vector<std::string> out;
    DIR* dir = ::opendir(modelDir.c_str());
    if (dir == nullptr) {
        return out;
    }
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        std::string name = ent->d_name;
        if (extractChunkIndexFromName(name) != std::numeric_limits<int>::max()) {
            out.push_back(modelDir + "/" + name);
        }
    }
    ::closedir(dir);
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        int ia = extractChunkIndexFromName(basenameOf(a));
        int ib = extractChunkIndexFromName(basenameOf(b));
        if (ia != ib) {
            return ia < ib;
        }
        return a < b;
    });
    return out;
}

static MNNForwardType visualBackendFromString(const std::string& backend) {
    std::string v = backend;
    std::transform(v.begin(), v.end(), v.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    if (v == "npu") {
        return MNN_FORWARD_NN;
    }
    if (v == "hiai_delegate") {
        return MNN_FORWARD_USER_1;
    }
    if (v == "hiai") {
        return MNN_FORWARD_USER_0;
    }
    return MNN_FORWARD_USER_0;
}

static std::string forwardTypeName(MNNForwardType type) {
    switch (type) {
        case MNN_FORWARD_CPU: return "CPU";
        case MNN_FORWARD_NN: return "NN";
        case MNN_FORWARD_USER_0: return "HiAI";
        case MNN_FORWARD_USER_1: return "HiAIDelegate";
        default: return "Unknown";
    }
}

static std::string varShapeStringLocal(const VARP& v) {
    if (v.get() == nullptr || v->getInfo() == nullptr) {
        return "<null>";
    }
    std::ostringstream oss;
    auto info = v->getInfo();
    for (int i = 0; i < (int)info->dim.size(); ++i) {
        oss << info->dim[i];
        if (i + 1 < (int)info->dim.size()) {
            oss << "x";
        }
    }
    return oss.str();
}

static VARP cloneToHostInput(const VARP& src, const char* name = nullptr) {
    if (src.get() == nullptr || src->getInfo() == nullptr) {
        return nullptr;
    }
    auto info = src->getInfo();
    auto srcHost = src->readMap<uint8_t>();
    if (srcHost == nullptr) {
        return nullptr;
    }
    auto dst = _Input(info->dim, NCHW, info->type);
    auto dstHost = dst->writeMap<uint8_t>();
    if (dstHost == nullptr) {
        return nullptr;
    }
    ::memcpy(dstHost, srcHost, (size_t)info->size * (size_t)info->type.bytes());
    if (name != nullptr) {
        dst->setName(name);
    }
    return dst;
}

static bool readVarToFloatVector(const VARP& src, std::vector<float>& out, std::string& err) {
    if (src.get() == nullptr || src->getInfo() == nullptr) {
        err = "null output";
        return false;
    }
    VARP readVar = src;
    auto info = src->getInfo();
    if (!(info->type.code == halide_type_float && info->type.bits == 32)) {
        readVar = _Cast(src, halide_type_of<float>());
        if (readVar.get() == nullptr || readVar->getInfo() == nullptr) {
            err = "cast to float failed";
            return false;
        }
        info = readVar->getInfo();
    }
    auto ptr = readVar->readMap<float>();
    if (ptr == nullptr) {
        err = "readMap<float> returned null";
        return false;
    }
    out.assign(ptr, ptr + info->size);
    return true;
}

// ---- save outputs for offline Python analysis ----

static bool saveVectorToBin(const std::string& path, const std::vector<float>& data, std::string& err) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data.data());
    size_t byteLen = data.size() * sizeof(float);
    if (!writeFileBytes(path, bytes, byteLen, err)) return false;
    return true;
}

static void saveChunkOutputs(const std::string& outDir, int chunkIdx,
                             const std::string& chunkName,
                             const std::vector<VARP>& cpuOutputs,
                             const std::vector<VARP>& npuOutputs) {
    for (size_t oi = 0; oi < cpuOutputs.size() && oi < npuOutputs.size(); ++oi) {
        std::vector<float> cpuVec, npuVec;
        std::string readErr;
        if (!readVarToFloatVector(cpuOutputs[oi], cpuVec, readErr)) continue;
        if (!readVarToFloatVector(npuOutputs[oi], npuVec, readErr)) continue;

        const std::string label = (oi == 0) ? "hidden_states"
            : ("deepstack_hidden_" + std::to_string(oi - 1));

        std::string shapeStr = "unknown";
        if (cpuOutputs[oi]->getInfo() && !cpuOutputs[oi]->getInfo()->dim.empty()) {
            std::ostringstream ss;
            auto& dim = cpuOutputs[oi]->getInfo()->dim;
            for (size_t d = 0; d < dim.size(); ++d) {
                if (d) ss << "x";
                ss << dim[d];
            }
            shapeStr = ss.str();
        }

        std::string cpuPath = outDir + "/chunk" + std::to_string(chunkIdx + 1)
                            + "_out" + std::to_string(oi) + "_" + shapeStr + "_cpu.bin";
        std::string npuPath = outDir + "/chunk" + std::to_string(chunkIdx + 1)
                            + "_out" + std::to_string(oi) + "_" + shapeStr + "_npu.bin";

        std::string saveErr;
        saveVectorToBin(cpuPath, cpuVec, saveErr);
        saveVectorToBin(npuPath, npuVec, saveErr);
    }

    std::string metaPath = outDir + "/chunk" + std::to_string(chunkIdx + 1) + "_meta.txt";
    std::ostringstream meta;
    meta << "chunk=" << chunkName << "\n";
    for (size_t oi = 0; oi < cpuOutputs.size() && oi < npuOutputs.size(); ++oi) {
        const std::string label = (oi == 0) ? "hidden_states"
            : ("deepstack_hidden_" + std::to_string(oi - 1));
        std::string shapeStr = "unknown";
        if (cpuOutputs[oi]->getInfo() && !cpuOutputs[oi]->getInfo()->dim.empty()) {
            std::ostringstream ss;
            auto& dim = cpuOutputs[oi]->getInfo()->dim;
            for (size_t d = 0; d < dim.size(); ++d) {
                if (d) ss << "x";
                ss << dim[d];
            }
            shapeStr = ss.str();
        }
        meta << "out" << oi << "=" << label << " shape=" << shapeStr << "\n";
    }
    std::string metaStr = meta.str();
    std::vector<uint8_t> metaBytes(metaStr.begin(), metaStr.end());
    std::string metaErr;
    writeFileBytes(metaPath, metaBytes.data(), metaBytes.size(), metaErr);
}

// ---- end save helpers ----

static std::vector<VARP> cloneInputs(const std::vector<VARP>& srcs) {
    std::vector<VARP> out;
    out.reserve(srcs.size());
    for (size_t i = 0; i < srcs.size(); ++i) {
        out.push_back(cloneToHostInput(srcs[i]));
    }
    return out;
}

static bool pickEvenGrid(int seqLen, int& gridH, int& gridW) {
    int bestH = 0, bestW = 0;
    int bestDiff = std::numeric_limits<int>::max();
    for (int h = 2; h * h <= seqLen; h += 2) {
        if (seqLen % h != 0) {
            continue;
        }
        int w = seqLen / h;
        if ((w % 2) != 0) {
            continue;
        }
        int diff = std::abs(h - w);
        if (diff < bestDiff) {
            bestDiff = diff;
            bestH = h;
            bestW = w;
        }
    }
    if (bestH == 0 || bestW == 0) {
        return false;
    }
    gridH = bestH;
    gridW = bestW;
    return true;
}

static std::vector<VARP> buildQwen3VlPreInputs(int seqLen, int patchDim, int numGridPerSide,
                                               std::string& err) {
    constexpr int mergeSize = 2;
    int gridH = 0, gridW = 0;
    if (!pickEvenGrid(seqLen, gridH, gridW)) {
        err = "failed to find even grid_h/grid_w for seq_len=" + std::to_string(seqLen);
        return {};
    }

    std::vector<float> patchesData(seqLen * patchDim);
    for (int i = 0; i < (int)patchesData.size(); ++i) {
        patchesData[i] = (float)((i % 29) - 14) * 0.01f;
    }
    auto patches = _Input({seqLen, patchDim}, NCHW);
    ::memcpy(patches->writeMap<float>(), patchesData.data(), patchesData.size() * sizeof(float));

    VARP positionIds = _Input({2, seqLen}, NCHW, halide_type_of<int>());
    auto hpos = positionIds->writeMap<int>();
    auto wpos = hpos + seqLen;
    const int wblockSize = mergeSize * mergeSize;
    const int hblockSize = wblockSize * (gridW / mergeSize);
    for (int i = 0; i < gridH; ++i) {
        int hIdx = i / mergeSize;
        int hOff = i % mergeSize;
        for (int j = 0; j < gridW; ++j) {
            int wIdx = j / mergeSize;
            int wOff = j % mergeSize;
            int index = hIdx * hblockSize + wIdx * wblockSize + hOff * 2 + wOff;
            hpos[index] = i;
            wpos[index] = j;
        }
    }

    std::vector<float> hIdxs(gridH);
    std::vector<float> wIdxs(gridW);
    for (int i = 0; i < gridH; ++i) {
        hIdxs[i] = (gridH > 1)
            ? static_cast<float>(i) * (numGridPerSide - 1) / (gridH - 1)
            : 0.0f;
    }
    for (int i = 0; i < gridW; ++i) {
        wIdxs[i] = (gridW > 1)
            ? static_cast<float>(i) * (numGridPerSide - 1) / (gridW - 1)
            : 0.0f;
    }

    VARP idxTensor = _Input({4, seqLen}, NCHW, halide_type_of<int>());
    VARP weightTensor = _Input({4, seqLen}, NCHW, halide_type_of<float>());
    auto idxPtr = idxTensor->writeMap<int>();
    auto weightPtr = weightTensor->writeMap<float>();
    for (int i = 0; i < gridH; ++i) {
        int hFloor = static_cast<int>(hIdxs[i]);
        int hCeil = std::min(hFloor + 1, numGridPerSide - 1);
        float dh = hIdxs[i] - hFloor;
        for (int j = 0; j < gridW; ++j) {
            int wFloor = static_cast<int>(wIdxs[j]);
            int wCeil = std::min(wFloor + 1, numGridPerSide - 1);
            float dw = wIdxs[j] - wFloor;
            int idx = i * gridW + j;
            idxPtr[0 * seqLen + idx] = hFloor * numGridPerSide + wFloor;
            idxPtr[1 * seqLen + idx] = hFloor * numGridPerSide + wCeil;
            idxPtr[2 * seqLen + idx] = hCeil * numGridPerSide + wFloor;
            // Keep the same index layout used in omni.cpp so the chunk test
            // matches the current Harmony app deployment path exactly.
            idxPtr[3 * seqLen + idx] = hCeil * numGridPerSide + wCeil;
            weightPtr[0 * seqLen + idx] = (1.0f - dh) * (1.0f - dw);
            weightPtr[1 * seqLen + idx] = (1.0f - dh) * dw;
            weightPtr[2 * seqLen + idx] = dh * (1.0f - dw);
            weightPtr[3 * seqLen + idx] = dh * dw;
        }
    }

    idxTensor = _Reshape(idxTensor, {4, 1, gridH / mergeSize, mergeSize, gridW / mergeSize, mergeSize});
    idxTensor = _Permute(idxTensor, {0, 1, 2, 4, 3, 5});
    idxTensor = _Reshape(idxTensor, {4, -1});
    weightTensor = _Reshape(weightTensor, {4, 1, gridH / mergeSize, mergeSize, gridW / mergeSize, mergeSize});
    weightTensor = _Permute(weightTensor, {0, 1, 2, 4, 3, 5});
    weightTensor = _Reshape(weightTensor, {4, -1});
    return {patches, positionIds, idxTensor, weightTensor};
}

static std::string compareOutputVectors(const std::vector<float>& cpuOutput,
                                        const std::vector<float>& npuOutput,
                                        const std::string& label,
                                        bool& allPass) {
    std::ostringstream log;
    if (cpuOutput.size() != npuOutput.size()) {
        allPass = false;
        log << "  [" << label << "] FAIL: size mismatch CPU=" << cpuOutput.size()
            << " NPU=" << npuOutput.size() << "\n";
        return log.str();
    }
    float maxRef = 0.0f;
    float maxDiff = 0.0f;
    double sumSq = 0.0;
    int maxDiffIdx = 0;
    int failCount = 0;
    for (size_t i = 0; i < cpuOutput.size(); ++i) {
        maxRef = std::max(maxRef, std::fabs(cpuOutput[i]));
        float diff = std::fabs(cpuOutput[i] - npuOutput[i]);
        sumSq += (double)diff * (double)diff;
        if (diff > maxDiff) {
            maxDiff = diff;
            maxDiffIdx = (int)i;
        }
    }
    if (maxRef < 1e-6f) {
        maxRef = 1e-6f;
    }
    for (size_t i = 0; i < cpuOutput.size(); ++i) {
        float diff = std::fabs(cpuOutput[i] - npuOutput[i]);
        if (diff / maxRef > 0.02f) {
            failCount++;
        }
    }
    const float relError = maxDiff / maxRef;
    const double rms = std::sqrt(sumSq / std::max<size_t>(1, cpuOutput.size()));
    log << "  [" << label << "] max|ref|=" << maxRef
        << " maxDiff=" << maxDiff
        << " relErr=" << (relError * 100.0f) << "%"
        << " rmsDiff=" << rms
        << " @idx=" << maxDiffIdx
        << " fail=" << failCount << "/" << cpuOutput.size();
    if (relError < 0.02f) {
        log << " PASS\n";
    } else if (relError < 0.05f) {
        allPass = false;
        log << " WARN\n";
    } else {
        allPass = false;
        log << " FAIL\n";
    }
    return log.str();
}

static std::string runQwen3VlRopeTest(int seqLen = 608,
                                      int numHead = 16,
                                      int headDim = 64,
                                      int warmup = 1,
                                      int repeat = 2) {
    std::ostringstream log;
    const int batch = 1;
    if (seqLen <= 0 || numHead <= 0 || headDim <= 0) {
        log << "ERROR: invalid shape args seqLen=" << seqLen
            << " numHead=" << numHead << " headDim=" << headDim << "\n";
        return log.str();
    }

    const int qElem = batch * seqLen * numHead * headDim;
    const int rotaryElem = 2 * 1 * seqLen * 1 * headDim;
    std::vector<float> qData(qElem);
    std::vector<float> rotaryData(rotaryElem);
    for (int i = 0; i < qElem; ++i) {
        qData[i] = (float)((i % 41) - 20) * 0.01f;
    }
    for (int i = 0; i < rotaryElem; ++i) {
        rotaryData[i] = (float)((i % 37) - 18) * 0.02f;
    }

    std::vector<int8_t> graphBuffer;
    {
        auto q = _Input({batch, seqLen, numHead, headDim}, NCHW);
        auto rotary = _Input({2, 1, seqLen, 1, headDim}, NCHW);
        q->setName("rope_q");
        rotary->setName("rotary_pos_emb");

        auto idx0 = _Scalar<int>(0);
        auto idx1 = _Scalar<int>(1);
        auto axis0 = _Scalar<int>(0);
        auto gatherCos = _GatherV2(rotary, idx0, axis0);
        auto gatherSin = _GatherV2(rotary, idx1, axis0);
        gatherCos->setName("rope_gather_cos");
        gatherSin->setName("rope_gather_sin");

        auto mulCos = _Multiply(q, gatherCos);
        auto mulSin = _Multiply(q, gatherSin);
        auto ropeOut = _Add(mulCos, mulSin);
        mulCos->setName("rope_mul_cos");
        mulSin->setName("rope_mul_sin");
        ropeOut->setName("rope_out");
        graphBuffer = Variable::save({gatherCos, gatherSin, mulCos, mulSin, ropeOut});
        if (graphBuffer.empty()) {
            log << "ERROR: Variable::save for rope graph returned empty\n";
            return log.str();
        }
    }

    auto makeInputs = [&]() -> std::vector<VARP> {
        auto q = _Input({batch, seqLen, numHead, headDim}, NCHW);
        ::memcpy(q->writeMap<float>(), qData.data(), qData.size() * sizeof(float));
        auto rotary = _Input({2, 1, seqLen, 1, headDim}, NCHW);
        ::memcpy(rotary->writeMap<float>(), rotaryData.data(), rotaryData.size() * sizeof(float));
        return {q, rotary};
    };

    auto runOnBackend = [&](MNNForwardType fwdType,
                            const MNN::BackendConfig& backendCfg,
                            const Module::Config& moduleCfg,
                            std::vector<std::vector<float>>& outTensors,
                            std::vector<std::string>& outShapes,
                            double& firstMs,
                            std::vector<double>& warmupMs,
                            double& avgMs,
                            std::string& errOut) -> bool {
        using Clock = std::chrono::high_resolution_clock;
        using Ms = std::chrono::duration<double, std::milli>;
        auto elapsed = [](Clock::time_point a, Clock::time_point b) {
            return Ms(b - a).count();
        };

        MNN::ScheduleConfig sched;
        sched.type = fwdType;
        sched.numThread = 1;
        MNN::BackendConfig cfg = backendCfg;
        sched.backendConfig = &cfg;
        std::shared_ptr<Executor::RuntimeManager> rtMgr(
            Executor::RuntimeManager::createRuntimeManager(sched));
        if (rtMgr.get() == nullptr) {
            errOut = "createRuntimeManager failed";
            return false;
        }
        std::shared_ptr<Module> module(Module::load(
            {}, {}, reinterpret_cast<const uint8_t*>(graphBuffer.data()), graphBuffer.size(), rtMgr, &moduleCfg));
        if (module.get() == nullptr) {
            errOut = "Module::load returned nullptr";
            return false;
        }

        auto t0 = Clock::now();
        auto ins = makeInputs();
        auto outs = module->onForward(ins);
        firstMs = elapsed(t0, Clock::now());
        if (outs.empty()) {
            errOut = "onForward returned empty outputs";
            return false;
        }
        outTensors.clear();
        outShapes.clear();
        outTensors.resize(outs.size());
        outShapes.resize(outs.size());
        for (size_t i = 0; i < outs.size(); ++i) {
            std::string readErr;
            if (!readVarToFloatVector(outs[i], outTensors[i], readErr)) {
                errOut = "read output[" + std::to_string(i) + "] failed: " + readErr;
                return false;
            }
            outShapes[i] = varShapeStringLocal(outs[i]);
        }

        warmupMs.clear();
        for (int i = 0; i < warmup; ++i) {
            auto wi = makeInputs();
            auto tw0 = Clock::now();
            auto o = module->onForward(wi);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "warmup output invalid";
                return false;
            }
            warmupMs.push_back(elapsed(tw0, Clock::now()));
        }

        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; ++i) {
            auto si = makeInputs();
            auto o = module->onForward(si);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "steady output invalid";
                return false;
            }
        }
        avgMs = elapsed(ts0, Clock::now()) / std::max(1, repeat);
        return true;
    };

    log << "=== Qwen3VL RoPE Gather Test ===\n";
    log << "shape: q=" << batch << "x" << seqLen << "x" << numHead << "x" << headDim
        << " rotary=2x1x" << seqLen << "x1x" << headDim << "\n";
    log << "goal: verify Gather(axis=0, idx=0/1) + broadcast Mul/Add on HiAI vs CPU\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;

    std::vector<std::vector<float>> cpuOuts;
    std::vector<std::string> cpuShapes;
    std::vector<double> cpuWarmupMs;
    double cpuFirstMs = -1.0, cpuAvgMs = -1.0;
    std::string err;
    if (!runOnBackend(MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg,
                      cpuOuts, cpuShapes, cpuFirstMs, cpuWarmupMs, cpuAvgMs, err)) {
        log << "ERROR: CPU rope run failed: " << err << "\n";
        return log.str();
    }

    MNN::BackendConfig npuCfg;
    npuCfg.memory = MNN::BackendConfig::Memory_High;
    Module::Config npuModuleCfg;
    npuModuleCfg.shapeMutable = false;
    npuModuleCfg.rearrange = false;
    std::vector<std::vector<float>> npuOuts;
    std::vector<std::string> npuShapes;
    std::vector<double> npuWarmupMs;
    double npuFirstMs = -1.0, npuAvgMs = -1.0;
    if (!runOnBackend(MNN_FORWARD_USER_0, npuCfg, npuModuleCfg,
                      npuOuts, npuShapes, npuFirstMs, npuWarmupMs, npuAvgMs, err)) {
        log << "ERROR: HiAI rope run failed: " << err << "\n";
        return log.str();
    }

    log << "CPU outputs=" << cpuOuts.size() << " shapes:";
    for (const auto& s : cpuShapes) log << " " << s;
    log << "\n";
    log << "HiAI outputs=" << npuOuts.size() << " shapes:";
    for (const auto& s : npuShapes) log << " " << s;
    log << "\n";

    log << "CPU first=" << cpuFirstMs << "ms";
    for (size_t i = 0; i < cpuWarmupMs.size(); ++i) log << " w" << i << "=" << cpuWarmupMs[i] << "ms";
    log << " steady(x" << repeat << ")=" << cpuAvgMs << "ms\n";
    log << "HiAI first=" << npuFirstMs << "ms";
    for (size_t i = 0; i < npuWarmupMs.size(); ++i) log << " w" << i << "=" << npuWarmupMs[i] << "ms";
    log << " steady(x" << repeat << ")=" << npuAvgMs << "ms\n";

    const std::vector<std::string> names = {
        "gather_cos", "gather_sin", "mul_cos", "mul_sin", "rope_add"
    };
    bool allPass = true;
    if (cpuOuts.size() != npuOuts.size()) {
        allPass = false;
        log << "FAIL: output count mismatch CPU=" << cpuOuts.size()
            << " HiAI=" << npuOuts.size() << "\n";
    }
    const size_t cnt = std::min(cpuOuts.size(), npuOuts.size());
    for (size_t i = 0; i < cnt; ++i) {
        const std::string label = (i < names.size()) ? names[i] : ("out_" + std::to_string(i));
        log << compareOutputVectors(cpuOuts[i], npuOuts[i], label, allPass);
    }
    log << (allPass ? "PASS\n" : "WARN/FAIL\n");
    return log.str();
}

// Synthetic LayerNorm A/B test. Builds a single-op VARP graph
//   x[1, S, H] -> _LayerNorm(axis=[-1], epsilon=1e-6, gamma, beta)
// via the public Express helper _LayerNorm (added to libMNN), serialises
// it once with Variable::save, then Module::load's the buffer twice — once
// on CPU and once on HiAI NPU — so both backends hit their native
// OpType_LayerNorm kernel (NPULayerNorm.cpp vs CPULayerNorm.cpp).
// Weights are synthetic (we only care about CPU-vs-NPU numerical agreement
// and throughput, not real Qwen3VL semantics). Default shape [1, 608, 1024]
// matches the hidden tensor of /blocks.0/input_layernorm in the exported
// Qwen3VL visual encoder (see test_qwen3vl_op.txt).
static std::string runQwen3VlLayerNormABTest(int seqLen = 608,
                                             int hiddenDim = 1024,
                                             int warmup = 1,
                                             int repeat = 2,
                                             bool gammaZero = false) {
    using Clock = std::chrono::high_resolution_clock;
    using Ms = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };
    std::ostringstream log;
    if (seqLen <= 0 || hiddenDim <= 0) {
        log << "ERROR: invalid shape seqLen=" << seqLen << " hiddenDim=" << hiddenDim << "\n";
        return log.str();
    }

    const int batch = 1;
    const size_t totalElem = (size_t)batch * seqLen * hiddenDim;
    const float eps = 1e-6f;

    std::vector<float> xData(totalElem);
    std::vector<float> gamma(hiddenDim);
    std::vector<float> beta(hiddenDim);
    for (size_t i = 0; i < totalElem; ++i) {
        const int signedMod = static_cast<int>(i % 29);
        xData[i] = static_cast<float>(signedMod - 14) * 0.05f;
    }
    for (int i = 0; i < hiddenDim; ++i) {
        gamma[i] = 1.0f + (float)((i % 17) - 8) * 0.01f;
        beta[i]  = (float)((i % 13) - 6) * 0.01f;
    }
    // Diagnostic mode: zero gamma to detect whether HiAI's hiai::op::LayerNorm
    // silently ignores gamma. With gamma=0 and beta=real, math says output = beta
    // identically. If NPU output also equals beta in this mode AND in real-gamma
    // mode, gamma is being eaten. If outputs differ between the two modes, gamma
    // is at least partially applied.
    if (gammaZero) {
        std::fill(gamma.begin(), gamma.end(), 0.0f);
    }

    // Build VARP graph once under default CPU executor scope, serialize.
    // Variable::save populates inputIndexes/outputIndexes that NPU kernels
    // dereference — same reason _Attention test goes through Module.
    std::vector<int8_t> graphBuffer;
    {
        auto x = _Input({batch, seqLen, hiddenDim}, NCHW);
        x->setName("ln_in");
        auto y = _LayerNorm(x, {-1}, eps, gamma, beta, /*group=*/1, /*useRMS=*/false);
        if (y.get() == nullptr) {
            log << "ERROR: _LayerNorm returned null (libMNN.so too old?)\n";
            return log.str();
        }
        y->setName("ln_out");
        graphBuffer = Variable::save({y});
        if (graphBuffer.empty()) {
            log << "ERROR: Variable::save returned empty buffer\n";
            return log.str();
        }
    }

    auto makeInputs = [&]() -> std::vector<VARP> {
        auto x = _Input({batch, seqLen, hiddenDim}, NCHW);
        ::memcpy(x->writeMap<float>(), xData.data(), totalElem * sizeof(float));
        return {x};
    };

    auto runOnBackend = [&](MNNForwardType fwdType,
                            const MNN::BackendConfig& backendCfg,
                            const Module::Config& moduleCfg,
                            std::vector<float>& outVec,
                            std::string& outShape,
                            double& firstMs,
                            std::vector<double>& warmupLog,
                            double& avgMs,
                            std::string& errOut) -> bool {
        MNN::ScheduleConfig sched;
        sched.type = fwdType;
        sched.numThread = 1;
        MNN::BackendConfig cfg = backendCfg;
        sched.backendConfig = &cfg;
        std::shared_ptr<Executor::RuntimeManager> rtMgr(
            Executor::RuntimeManager::createRuntimeManager(sched));
        if (rtMgr.get() == nullptr) {
            errOut = "createRuntimeManager failed";
            return false;
        }
        std::shared_ptr<Module> module(Module::load(
            {}, {}, reinterpret_cast<const uint8_t*>(graphBuffer.data()),
            graphBuffer.size(), rtMgr, &moduleCfg));
        if (module.get() == nullptr) {
            errOut = "Module::load returned nullptr";
            return false;
        }

        auto t0 = Clock::now();
        auto ins = makeInputs();
        auto outs = module->onForward(ins);
        firstMs = elapsed(t0, Clock::now());
        if (outs.empty() || outs[0].get() == nullptr) {
            errOut = "onForward returned empty output";
            return false;
        }
        std::string readErr;
        if (!readVarToFloatVector(outs[0], outVec, readErr)) {
            errOut = "read output failed: " + readErr;
            return false;
        }
        outShape = varShapeStringLocal(outs[0]);

        warmupLog.clear();
        for (int i = 0; i < warmup; ++i) {
            auto wi = makeInputs();
            auto tw0 = Clock::now();
            auto o = module->onForward(wi);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "warmup output invalid";
                return false;
            }
            warmupLog.push_back(elapsed(tw0, Clock::now()));
        }
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; ++i) {
            auto si = makeInputs();
            auto o = module->onForward(si);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "steady output invalid";
                return false;
            }
        }
        avgMs = elapsed(ts0, Clock::now()) / std::max(1, repeat);
        return true;
    };

    log << "=== Qwen3VL LayerNorm A/B Test (synthetic, axis=-1) ===\n";
    log << "shape: x=" << batch << "x" << seqLen << "x" << hiddenDim
        << "  gamma=beta=" << hiddenDim
        << "  epsilon=" << eps
        << "  gammaMode=" << (gammaZero ? "ZERO" : "REAL") << "\n";
    log << "goal: compare CPULayerNorm vs NPULayerNorm (HiAI) precision & perf\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;
    std::vector<float> cpuOut;
    std::string cpuShape;
    std::vector<double> cpuWarmupMs;
    double cpuFirstMs = -1.0, cpuAvgMs = -1.0;
    std::string err;
    if (!runOnBackend(MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg,
                      cpuOut, cpuShape, cpuFirstMs, cpuWarmupMs, cpuAvgMs, err)) {
        log << "ERROR: CPU layernorm run failed: " << err << "\n";
        return log.str();
    }

    MNN::BackendConfig npuCfg;
    npuCfg.memory = MNN::BackendConfig::Memory_High;
    Module::Config npuModuleCfg;
    // HiAI compiles the OM graph at load time against fixed shapes; making the
    // shape mutable would trigger rebuild on every forward. Mirrors
    // omni.cpp::loadVisual for MNN_FORWARD_USER_0.
    npuModuleCfg.shapeMutable = false;
    npuModuleCfg.rearrange = false;
    std::vector<float> npuOut;
    std::string npuShape;
    std::vector<double> npuWarmupMs;
    double npuFirstMs = -1.0, npuAvgMs = -1.0;
    if (!runOnBackend(MNN_FORWARD_USER_0, npuCfg, npuModuleCfg,
                      npuOut, npuShape, npuFirstMs, npuWarmupMs, npuAvgMs, err)) {
        log << "ERROR: HiAI layernorm run failed: " << err << "\n";
        return log.str();
    }

    log << "CPU  shape=" << cpuShape << " first=" << cpuFirstMs << "ms";
    for (size_t i = 0; i < cpuWarmupMs.size(); ++i) log << " w" << i << "=" << cpuWarmupMs[i] << "ms";
    log << " steady(x" << repeat << ")=" << cpuAvgMs << "ms\n";
    log << "HiAI shape=" << npuShape << " first=" << npuFirstMs << "ms(load+compile+infer)";
    for (size_t i = 0; i < npuWarmupMs.size(); ++i) log << " w" << i << "=" << npuWarmupMs[i] << "ms";
    log << " steady(x" << repeat << ")=" << npuAvgMs << "ms\n";
    if (npuAvgMs > 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "speedup(steady) CPU/HiAI=%.2fx (>1 = NPU faster)\n",
                 cpuAvgMs / npuAvgMs);
        log << buf;
    }

    auto vecStats = [](const std::vector<float>& v) {
        if (v.empty()) return std::string("empty");
        float mn = v[0], mx = v[0];
        double sumsq = 0.0, sumabs = 0.0;
        for (float x : v) {
            mn = std::min(mn, x);
            mx = std::max(mx, x);
            sumsq += (double)x * x;
            sumabs += std::fabs(x);
        }
        char buf[160];
        snprintf(buf, sizeof(buf), "min=%g max=%g mean|.|=%g rms=%g n=%zu",
                 mn, mx, sumabs / v.size(),
                 std::sqrt(sumsq / v.size()), v.size());
        return std::string(buf);
    };
    auto headDump = [](const std::vector<float>& v, int n) {
        std::ostringstream os;
        int k = std::min<int>(n, (int)v.size());
        for (int i = 0; i < k; ++i) {
            if (i) os << " ";
            os << v[i];
        }
        return os.str();
    };
    log << "cpu  stats: " << vecStats(cpuOut) << "\n";
    log << "npu  stats: " << vecStats(npuOut) << "\n";
    log << "cpu[0..15]: " << headDump(cpuOut, 16) << "\n";
    log << "npu[0..15]: " << headDump(npuOut, 16) << "\n";
    // Peek at a mid-tensor row start so we can tell per-row LN vs whole-tensor LN.
    if (cpuOut.size() >= (size_t)hiddenDim * 2) {
        size_t r1 = (size_t)hiddenDim;          // row 1 head
        size_t r2 = cpuOut.size() - (size_t)hiddenDim; // last row head
        log << "cpu[row1 h=0..7]: " << headDump(
                std::vector<float>(cpuOut.begin() + r1, cpuOut.begin() + r1 + 8), 8) << "\n";
        log << "npu[row1 h=0..7]: " << headDump(
                std::vector<float>(npuOut.begin() + r1, npuOut.begin() + r1 + 8), 8) << "\n";
        log << "cpu[lastRow h=0..7]: " << headDump(
                std::vector<float>(cpuOut.begin() + r2, cpuOut.begin() + r2 + 8), 8) << "\n";
        log << "npu[lastRow h=0..7]: " << headDump(
                std::vector<float>(npuOut.begin() + r2, npuOut.begin() + r2 + 8), 8) << "\n";
    }

    bool pass = true;
    log << compareOutputVectors(cpuOut, npuOut, "layernorm_out", pass);
    log << (pass ? "PASS\n" : "WARN/FAIL\n");
    return log.str();
}

static bool runModuleBench(const std::string& modelPath,
                           MNNForwardType fwdType,
                           const MNN::BackendConfig& backendConfig,
                           const Module::Config& moduleConfig,
                           const std::vector<VARP>& baseInputs,
                           int warmup,
                           int repeat,
                           ChunkBenchResult& result) {
    using Clock = std::chrono::high_resolution_clock;
    using Ms = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };

    MNN::ScheduleConfig sched;
    sched.type = fwdType;
    sched.numThread = 1;
    MNN::BackendConfig cfg = backendConfig;
    sched.backendConfig = &cfg;

    std::shared_ptr<Executor::RuntimeManager> rtMgr(
        Executor::RuntimeManager::createRuntimeManager(sched));
    if (rtMgr.get() == nullptr) {
        result.info = "createRuntimeManager failed";
        return false;
    }
    std::shared_ptr<Module> module(Module::load({}, {}, modelPath.c_str(), rtMgr, &moduleConfig));
    if (module.get() == nullptr) {
        result.info = "Module::load returned nullptr";
        return false;
    }

    auto t0 = Clock::now();
    auto firstInputs = cloneInputs(baseInputs);
    auto firstOut = module->onForward(firstInputs);
    if (firstOut.empty()) {
        result.info = "onForward returned empty outputs";
        return false;
    }
    for (size_t i = 0; i < firstOut.size(); ++i) {
        if (firstOut[i].get() == nullptr || firstOut[i]->readMap<void>() == nullptr) {
            result.info = "output[" + std::to_string(i) + "] readMap returned null";
            return false;
        }
        auto hostCopy = cloneToHostInput(firstOut[i]);
        if (hostCopy.get() == nullptr) {
            result.info = "host clone failed for output[" + std::to_string(i) + "]";
            return false;
        }
        result.outputs.push_back(hostCopy);
    }
    result.firstMs = elapsed(t0, Clock::now());
    if (result.outputs[0].get() != nullptr) {
        result.info = "shape=" + varShapeStringLocal(result.outputs[0]);
    }

    result.warmupMs.clear();
    for (int i = 0; i < warmup; ++i) {
        auto ins = cloneInputs(baseInputs);
        auto tw0 = Clock::now();
        auto out = module->onForward(ins);
        if (out.empty() || out[0].get() == nullptr || out[0]->readMap<void>() == nullptr) {
            result.info = "warmup output null";
            return false;
        }
        result.warmupMs.push_back(elapsed(tw0, Clock::now()));
    }

    auto ts0 = Clock::now();
    for (int i = 0; i < repeat; ++i) {
        auto ins = cloneInputs(baseInputs);
        auto out = module->onForward(ins);
        if (out.empty() || out[0].get() == nullptr || out[0]->readMap<void>() == nullptr) {
            result.info = "steady output null";
            return false;
        }
    }
    result.avgMs = elapsed(ts0, Clock::now()) / std::max(1, repeat);
    return true;
}

static std::string runTanhTest(int warmup = 1, int repeat = 2) {
    using Clock = std::chrono::high_resolution_clock;
    using Ms = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };
    std::ostringstream log;

    // Input: wide range [-30, +30] to exercise fp16 tanh saturation
    const int N = 2048;
    std::vector<float> xData(N);
    for (int i = 0; i < N; ++i) {
        // sweep from -30 to +30, plus some edge values
        float t = -30.0f + 60.0f * (float)i / (float)(N - 1);
        xData[i] = t;
    }
    // Append specific test points
    std::vector<float> extraVals = {-100.0f, -50.0f, -20.0f, -10.0f, -5.0f, -1.0f,
                                     0.0f, 1.0f, 5.0f, 10.0f, 20.0f, 50.0f, 100.0f};
    xData.insert(xData.end(), extraVals.begin(), extraVals.end());
    const int totalN = (int)xData.size();

    // Build VARP graph: y = tanh(x)
    std::vector<int8_t> graphBuffer;
    {
        auto x = _Input({totalN}, NCHW);
        x->setName("tanh_in");
        auto y = _Tanh(x);
        if (y.get() == nullptr) {
            log << "ERROR: _Tanh returned null\n";
            return log.str();
        }
        y->setName("tanh_out");
        graphBuffer = Variable::save({y});
        if (graphBuffer.empty()) {
            log << "ERROR: Variable::save returned empty\n";
            return log.str();
        }
    }

    auto makeInputs = [&]() -> std::vector<VARP> {
        auto x = _Input({totalN}, NCHW);
        ::memcpy(x->writeMap<float>(), xData.data(), totalN * sizeof(float));
        return {x};
    };

    auto runOnBackend = [&](MNNForwardType fwdType,
                            const MNN::BackendConfig& backendCfg,
                            const Module::Config& moduleCfg,
                            std::vector<float>& outVec,
                            std::string& outShape,
                            double& firstMs,
                            std::vector<double>& warmupList,
                            double& avgMs,
                            std::string& errOut) -> bool {
        MNN::ScheduleConfig sched;
        sched.type = fwdType;
        sched.numThread = 1;
        MNN::BackendConfig cfg = backendCfg;
        sched.backendConfig = &cfg;
        std::shared_ptr<Executor::RuntimeManager> rtMgr(
            Executor::RuntimeManager::createRuntimeManager(sched));
        if (rtMgr.get() == nullptr) {
            errOut = "createRuntimeManager failed";
            return false;
        }
        std::shared_ptr<Module> module(Module::load(
            {}, {}, reinterpret_cast<const uint8_t*>(graphBuffer.data()),
            graphBuffer.size(), rtMgr, &moduleCfg));
        if (module.get() == nullptr) {
            errOut = "Module::load returned nullptr";
            return false;
        }

        auto t0 = Clock::now();
        auto ins = makeInputs();
        auto outs = module->onForward(ins);
        firstMs = elapsed(t0, Clock::now());
        if (outs.empty() || outs[0].get() == nullptr) {
            errOut = "onForward returned empty output";
            return false;
        }
        std::string readErr;
        if (!readVarToFloatVector(outs[0], outVec, readErr)) {
            errOut = "read output failed: " + readErr;
            return false;
        }
        outShape = varShapeStringLocal(outs[0]);

        warmupList.clear();
        for (int i = 0; i < warmup; ++i) {
            auto wi = makeInputs();
            auto tw0 = Clock::now();
            auto o = module->onForward(wi);
            double t = elapsed(tw0, Clock::now());
            warmupList.push_back(t);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "warmup output invalid";
                return false;
            }
        }
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; ++i) {
            auto si = makeInputs();
            auto o = module->onForward(si);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "steady output invalid";
                return false;
            }
        }
        avgMs = elapsed(ts0, Clock::now()) / std::max(1, repeat);
        return true;
    };

    log << "=== Tanh Precision Test (x in [-30,30] + edge points) ===\n";
    log << "N=" << totalN << "  warmup=" << warmup << "  repeat=" << repeat << "\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;
    std::vector<float> cpuOut;
    std::string cpuShape;
    double cpuFirst = -1, cpuAvg = -1;
    std::vector<double> cpuWarm;
    std::string err;
    if (!runOnBackend(MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg, cpuOut, cpuShape, cpuFirst, cpuWarm, cpuAvg, err)) {
        log << "ERROR: CPU run failed: " << err << "\n";
        return log.str();
    }
    log << "CPU first=" << cpuFirst << "ms";
    for (size_t w = 0; w < cpuWarm.size(); ++w) log << " w" << w << "=" << cpuWarm[w] << "ms";
    log << " steady(avg)=" << cpuAvg << "ms  shape=" << cpuShape << "\n";

    MNN::BackendConfig npuCfg;
    npuCfg.memory = MNN::BackendConfig::Memory_High;
    Module::Config npuModuleCfg;
    npuModuleCfg.shapeMutable = false;
    npuModuleCfg.rearrange = false;
    std::vector<float> npuOut;
    std::string npuShape;
    double npuFirst = -1, npuAvg = -1;
    std::vector<double> npuWarm;
    if (!runOnBackend(MNN_FORWARD_USER_0, npuCfg, npuModuleCfg, npuOut, npuShape, npuFirst, npuWarm, npuAvg, err)) {
        log << "ERROR: HiAI run failed: " << err << "\n";
        return log.str();
    }
    log << "HiAI first=" << npuFirst << "ms steady(avg)=" << npuAvg << "ms  shape=" << npuShape << "\n";

    bool pass = true;
    log << compareOutputVectors(cpuOut, npuOut, "tanh", pass);

    // Detailed per-point breakdown for key values
    log << "\n--- Pointwise comparison (first 10 and edge values) ---\n";
    log << "idx     input          CPU(tanh)      NPU(tanh)      diff\n";
    auto printPoint = [&](int idx) {
        if (idx < 0 || idx >= totalN) return;
        float diff = std::fabs(cpuOut[idx] - npuOut[idx]);
        log << std::setw(5) << idx << "  "
            << std::setw(12) << std::setprecision(6) << xData[idx] << "  "
            << std::setw(12) << std::setprecision(6) << cpuOut[idx] << "  "
            << std::setw(12) << std::setprecision(6) << npuOut[idx] << "  "
            << std::setw(10) << std::setprecision(6) << diff << "\n";
    };
    for (int i = 0; i < 10; ++i) printPoint(i);
    for (int i = N; i < totalN; ++i) printPoint(i);  // edge values

    if (pass) log << "\nTanh result: PASS\n";
    else      log << "\nTanh result: FAIL\n";
    return log.str();
}

static std::string runGeluTest(int warmup = 1, int repeat = 2) {
    using Clock = std::chrono::high_resolution_clock;
    using Ms = std::chrono::duration<double, std::milli>;
    auto elapsed = [](Clock::time_point a, Clock::time_point b) {
        return Ms(b - a).count();
    };
    std::ostringstream log;

    // Same input as tanh test: wide range + edge values
    const int N = 2048;
    std::vector<float> xData(N);
    for (int i = 0; i < N; ++i) {
        xData[i] = -30.0f + 60.0f * (float)i / (float)(N - 1);
    }
    std::vector<float> extraVals = {-100.0f, -50.0f, -20.0f, -10.0f, -5.0f, -1.0f,
                                     0.0f, 1.0f, 5.0f, 10.0f, 20.0f, 50.0f, 100.0f};
    xData.insert(xData.end(), extraVals.begin(), extraVals.end());
    const int totalN = (int)xData.size();

    // Build VARP graph: y = GELU(x) using fused GELU op
    std::vector<int8_t> graphBuffer;
    {
        auto x = _Input({totalN}, NCHW);
        x->setName("gelu_in");
        auto y = _Gelu(x);
        if (y.get() == nullptr) {
            log << "ERROR: _Gelu returned null\n";
            return log.str();
        }
        y->setName("gelu_out");
        graphBuffer = Variable::save({y});
        if (graphBuffer.empty()) {
            log << "ERROR: Variable::save returned empty\n";
            return log.str();
        }
    }

    auto makeInputs = [&]() -> std::vector<VARP> {
        auto x = _Input({totalN}, NCHW);
        ::memcpy(x->writeMap<float>(), xData.data(), totalN * sizeof(float));
        return {x};
    };

    auto runOnBackend = [&](MNNForwardType fwdType,
                            const MNN::BackendConfig& backendCfg,
                            const Module::Config& moduleCfg,
                            std::vector<float>& outVec,
                            std::string& outShape,
                            double& firstMs,
                            std::vector<double>& warmupList,
                            double& avgMs,
                            std::string& errOut) -> bool {
        MNN::ScheduleConfig sched;
        sched.type = fwdType;
        sched.numThread = 1;
        MNN::BackendConfig cfg = backendCfg;
        sched.backendConfig = &cfg;
        std::shared_ptr<Executor::RuntimeManager> rtMgr(
            Executor::RuntimeManager::createRuntimeManager(sched));
        if (rtMgr.get() == nullptr) {
            errOut = "createRuntimeManager failed";
            return false;
        }
        std::shared_ptr<Module> module(Module::load(
            {}, {}, reinterpret_cast<const uint8_t*>(graphBuffer.data()),
            graphBuffer.size(), rtMgr, &moduleCfg));
        if (module.get() == nullptr) {
            errOut = "Module::load returned nullptr";
            return false;
        }

        auto t0 = Clock::now();
        auto ins = makeInputs();
        auto outs = module->onForward(ins);
        firstMs = elapsed(t0, Clock::now());
        if (outs.empty() || outs[0].get() == nullptr) {
            errOut = "onForward returned empty output";
            return false;
        }
        std::string readErr;
        if (!readVarToFloatVector(outs[0], outVec, readErr)) {
            errOut = "read output failed: " + readErr;
            return false;
        }
        outShape = varShapeStringLocal(outs[0]);

        warmupList.clear();
        for (int i = 0; i < warmup; ++i) {
            auto wi = makeInputs();
            auto tw0 = Clock::now();
            auto o = module->onForward(wi);
            double t = elapsed(tw0, Clock::now());
            warmupList.push_back(t);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "warmup output invalid";
                return false;
            }
        }
        auto ts0 = Clock::now();
        for (int i = 0; i < repeat; ++i) {
            auto si = makeInputs();
            auto o = module->onForward(si);
            if (o.empty() || o[0].get() == nullptr || o[0]->readMap<void>() == nullptr) {
                errOut = "steady output invalid";
                return false;
            }
        }
        avgMs = elapsed(ts0, Clock::now()) / std::max(1, repeat);
        return true;
    };

    log << "=== GELU Precision Test (fused, x in [-30,30] + edges) ===\n";
    log << "N=" << totalN << "  warmup=" << warmup << "  repeat=" << repeat << "\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;
    std::vector<float> cpuOut;
    std::string cpuShape;
    double cpuFirst = -1, cpuAvg = -1;
    std::vector<double> cpuWarm;
    std::string err;
    if (!runOnBackend(MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg, cpuOut, cpuShape, cpuFirst, cpuWarm, cpuAvg, err)) {
        log << "ERROR: CPU run failed: " << err << "\n";
        return log.str();
    }
    log << "CPU first=" << cpuFirst << "ms";
    for (size_t w = 0; w < cpuWarm.size(); ++w) log << " w" << w << "=" << cpuWarm[w] << "ms";
    log << " steady(avg)=" << cpuAvg << "ms  shape=" << cpuShape << "\n";

    MNN::BackendConfig npuCfg;
    npuCfg.memory = MNN::BackendConfig::Memory_High;
    Module::Config npuModuleCfg;
    npuModuleCfg.shapeMutable = false;
    npuModuleCfg.rearrange = false;
    std::vector<float> npuOut;
    std::string npuShape;
    double npuFirst = -1, npuAvg = -1;
    std::vector<double> npuWarm;
    if (!runOnBackend(MNN_FORWARD_USER_0, npuCfg, npuModuleCfg, npuOut, npuShape, npuFirst, npuWarm, npuAvg, err)) {
        log << "ERROR: HiAI run failed: " << err << "\n";
        return log.str();
    }
    log << "HiAI first=" << npuFirst << "ms steady(avg)=" << npuAvg << "ms  shape=" << npuShape << "\n";

    bool pass = true;
    log << compareOutputVectors(cpuOut, npuOut, "gelu", pass);

    log << "\n--- Pointwise (first 10 + edges) ---\n";
    log << "idx     input          CPU(gelu)      NPU(gelu)      diff\n";
    auto printPoint = [&](int idx) {
        if (idx < 0 || idx >= totalN) return;
        float diff = std::fabs(cpuOut[idx] - npuOut[idx]);
        log << std::setw(5) << idx << "  "
            << std::setw(12) << std::setprecision(6) << xData[idx] << "  "
            << std::setw(12) << std::setprecision(6) << cpuOut[idx] << "  "
            << std::setw(12) << std::setprecision(6) << npuOut[idx] << "  "
            << std::setw(10) << std::setprecision(6) << diff << "\n";
    };
    for (int i = 0; i < 10; ++i) printPoint(i);
    for (int i = N; i < totalN; ++i) printPoint(i);

    if (pass) log << "\nGELU result: PASS\n";
    else      log << "\nGELU result: FAIL\n";
    return log.str();
}

static std::string runQwen3VlChunkModelTest(const std::string& modelRoot,
                                            int seqLen = 608,
                                            int warmup = 1,
                                            int repeat = 2) {
    std::ostringstream log;
    std::string modelDir = modelRoot;
    if (!modelDir.empty() && modelDir.size() > 12 &&
        modelDir.substr(modelDir.size() - 12) == "/config.json") {
        modelDir = modelDir.substr(0, modelDir.find_last_of('/'));
    }
    if (!isDirectory(modelDir)) {
        log << "ERROR: model directory not found: " << modelDir << "\n";
        return log.str();
    }

    const std::string configPath = modelDir + "/config.json";
    const std::string configText = readTextFile(configPath);
    const int numGridPerSide = extractJsonInt(configText, "num_grid_per_side", 48);
    const std::string visualBackend = extractJsonString(configText, "visual_blocks_backend_type", "hiai");
    const MNNForwardType npuType = visualBackendFromString(visualBackend);

    const std::string prePath = modelDir + "/visual_pre.mnn";
    if (!fileExists(prePath)) {
        log << "ERROR: visual_pre.mnn not found: " << prePath << "\n";
        return log.str();
    }
    auto chunkPaths = listVisualChunkModels(modelDir);
    if (chunkPaths.empty()) {
        log << "ERROR: no visual_blocks_npu_*.mnn found under: " << modelDir << "\n";
        return log.str();
    }

    log << "=== Qwen3VL Visual Chunk Precision Test ===\n";
    log << "model_dir=" << modelDir << "\n";
    log << "chunk_count=" << chunkPaths.size() << "\n";
    log << "seq_len=" << seqLen << "  num_grid_per_side=" << numGridPerSide
        << "  visual_backend=" << visualBackend
        << " (" << forwardTypeName(npuType) << ")\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;

    MNN::ScheduleConfig preSched;
    preSched.type = MNN_FORWARD_CPU;
    preSched.numThread = 1;
    preSched.backendConfig = &cpuCfg;
    std::shared_ptr<Executor::RuntimeManager> preRt(
        Executor::RuntimeManager::createRuntimeManager(preSched));
    if (preRt.get() == nullptr) {
        log << "ERROR: create CPU runtime for visual_pre failed\n";
        return log.str();
    }
    std::shared_ptr<Module> preModule(Module::load({}, {}, prePath.c_str(), preRt, &cpuModuleCfg));
    if (preModule.get() == nullptr || preModule->getInfo() == nullptr) {
        log << "ERROR: load visual_pre.mnn failed\n";
        return log.str();
    }
    const auto* preInfo = preModule->getInfo();
    bool hasQwen3Pos = false;
    for (const auto& name : preInfo->inputNames) {
        if (name == "idx_tensor") {
            hasQwen3Pos = true;
            break;
        }
    }
    if (!hasQwen3Pos) {
        log << "ERROR: visual_pre.mnn inputs do not contain idx_tensor; "
            << "this test currently targets Qwen3VL split-export models only.\n";
        return log.str();
    }
    int patchDim = 1536;
    if (!preInfo->inputs.empty() && preInfo->inputs[0].dim.size() >= 2 && preInfo->inputs[0].dim[1] > 0) {
        patchDim = preInfo->inputs[0].dim[1];
    }

    std::string buildErr;
    auto preInputs = buildQwen3VlPreInputs(seqLen, patchDim, numGridPerSide, buildErr);
    if (!buildErr.empty()) {
        log << "ERROR: failed to build visual_pre inputs: " << buildErr << "\n";
        return log.str();
    }
    auto preOut = preModule->onForward(preInputs);
    if (preOut.size() < 2 || preOut[0].get() == nullptr || preOut[1].get() == nullptr) {
        log << "ERROR: visual_pre output invalid, expected at least 2 tensors\n";
        return log.str();
    }
    auto hidden0 = cloneToHostInput(preOut[0], "visual_hidden_0");
    auto rotary = cloneToHostInput(preOut[1], "visual_rotary");
    if (hidden0.get() == nullptr || rotary.get() == nullptr) {
        log << "ERROR: failed to materialize visual_pre outputs to host\n";
        return log.str();
    }
    auto hiddenInfo = hidden0->getInfo();
    if (hiddenInfo == nullptr || hiddenInfo->dim.empty()) {
        log << "ERROR: hidden_states info missing after visual_pre\n";
        return log.str();
    }
    const int hiddenSeqLen = hiddenInfo->dim[0];
    auto attentionMask = _Input({1, hiddenSeqLen, hiddenSeqLen}, NCHW);
    ::memset(attentionMask->writeMap<float>(), 0, (size_t)hiddenSeqLen * hiddenSeqLen * sizeof(float));
    attentionMask = cloneToHostInput(attentionMask, "visual_mask");
    if (attentionMask.get() == nullptr) {
        log << "ERROR: failed to build attention_mask\n";
        return log.str();
    }

    log << "visual_pre hidden_states shape=" << varShapeStringLocal(hidden0)
        << " rotary shape=" << varShapeStringLocal(rotary)
        << " mask shape=" << varShapeStringLocal(attentionMask) << "\n\n";

    VARP currentHidden = hidden0;
    int totalPass = 0;
    const int totalChunks = (int)chunkPaths.size();
    for (int i = 0; i < totalChunks; ++i) {
        const auto& chunkPath = chunkPaths[i];
        log << "[" << (i + 1) << "/" << totalChunks << "] " << basenameOf(chunkPath) << "\n";
        log << "input hidden shape=" << varShapeStringLocal(currentHidden)
            << " rotary shape=" << varShapeStringLocal(rotary)
            << " mask shape=" << varShapeStringLocal(attentionMask) << "\n";

        const std::vector<VARP> chunkInputs = {currentHidden, rotary, attentionMask};

        ChunkBenchResult cpuRes;
        if (!runModuleBench(chunkPath, MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg, chunkInputs, warmup, repeat, cpuRes)) {
            log << "ERROR: CPU run failed: " << cpuRes.info << "\n\n";
            continue;
        }

        MNN::BackendConfig npuCfg;
        npuCfg.memory = MNN::BackendConfig::Memory_High;
        Module::Config npuModuleCfg;
        npuModuleCfg.shapeMutable = false;
        npuModuleCfg.rearrange = false;
        ChunkBenchResult npuRes;
        if (!runModuleBench(chunkPath, npuType, npuCfg, npuModuleCfg, chunkInputs, warmup, repeat, npuRes)) {
            log << "ERROR: " << forwardTypeName(npuType) << " run failed: " << npuRes.info << "\n\n";
            continue;
        }

        log << "CPU first=" << cpuRes.firstMs << "ms";
        for (size_t w = 0; w < cpuRes.warmupMs.size(); ++w) {
            log << " w" << w << "=" << cpuRes.warmupMs[w] << "ms";
        }
        log << " steady(x" << repeat << ")=" << cpuRes.avgMs << "ms " << cpuRes.info << "\n";

        log << forwardTypeName(npuType) << " first=" << npuRes.firstMs << "ms";
        for (size_t w = 0; w < npuRes.warmupMs.size(); ++w) {
            log << " w" << w << "=" << npuRes.warmupMs[w] << "ms";
        }
        log << " steady(x" << repeat << ")=" << npuRes.avgMs << "ms " << npuRes.info << "\n";
        log << "speedup(steady) CPU/" << forwardTypeName(npuType) << "="
            << (npuRes.avgMs > 0.0 ? cpuRes.avgMs / npuRes.avgMs : 0.0)
            << "x\n";

        bool chunkPass = true;
        const size_t outputCount = std::min(cpuRes.outputs.size(), npuRes.outputs.size());
        if (cpuRes.outputs.size() != npuRes.outputs.size()) {
            chunkPass = false;
            log << "output_count mismatch CPU=" << cpuRes.outputs.size()
                << " NPU=" << npuRes.outputs.size() << "\n";
        }
        for (size_t oi = 0; oi < outputCount; ++oi) {
            std::vector<float> cpuVec, npuVec;
            std::string readErr;
            if (!readVarToFloatVector(cpuRes.outputs[oi], cpuVec, readErr)) {
                chunkPass = false;
                log << "  [output" << oi << "] CPU read failed: " << readErr << "\n";
                continue;
            }
            if (!readVarToFloatVector(npuRes.outputs[oi], npuVec, readErr)) {
                chunkPass = false;
                log << "  [output" << oi << "] NPU read failed: " << readErr << "\n";
                continue;
            }
            const std::string label = (oi == 0) ? "hidden_states" : ("deepstack_hidden_" + std::to_string(oi - 1));
            log << compareOutputVectors(cpuVec, npuVec, label, chunkPass);
        }

        // Save CPU/NPU outputs for offline Python analysis
        {
            std::string outDir = modelDir + "/debug_outputs";
            ensureDirectoryRecursive(outDir);
            saveChunkOutputs(outDir, i, basenameOf(chunkPath),
                             cpuRes.outputs, npuRes.outputs);
        }

        currentHidden = cloneToHostInput(cpuRes.outputs[0], "visual_hidden_next");
        if (currentHidden.get() == nullptr) {
            log << "ERROR: failed to carry CPU hidden_states into next chunk\n\n";
            break;
        }
        if (chunkPass) {
            totalPass++;
            log << "Chunk result: PASS\n\n";
        } else {
            log << "Chunk result: WARN/FAIL\n\n";
        }
    }
    log << "=== Visual Chunk Summary: " << totalPass << "/" << totalChunks << " passed ===\n";
    return log.str();
}

// ---- OM offline model helpers ----

static bool runOmChunkOnce(const std::string& omPath,
                           const std::vector<float>& hiddenData,
                           const std::vector<float>& rotaryData,
                           const std::vector<float>& maskData,
                           double& latencyMs,
                           std::vector<std::vector<float>>& outputs,
                           std::string& error) {
    using Clock = std::chrono::high_resolution_clock;
    using Ms = std::chrono::duration<double, std::milli>;

    // Read OM file into buffer
    std::ifstream file(omPath, std::ios::binary | std::ios::ate);
    if (!file) {
        error = "cannot open om file: " + omPath;
        return false;
    }
    size_t modelSize = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> modelBuf(modelSize);
    file.read(reinterpret_cast<char*>(modelBuf.data()), modelSize);
    file.close();

    OH_NN_ReturnCode ret = HIAIModelManager::GetInstance().LoadModelFromBuffer(modelBuf.data(), modelSize);
    if (ret != OH_NN_SUCCESS) {
        error = "LoadModelFromBuffer failed, ret=" + std::to_string((int)ret);
        return false;
    }

    ret = HIAIModelManager::GetInstance().InitIOTensors();
    if (ret != OH_NN_SUCCESS) {
        error = "InitIOTensors failed, ret=" + std::to_string((int)ret);
        HIAIModelManager::GetInstance().UnloadModel();
        return false;
    }

    int nIn = HIAIModelManager::GetInstance().GetInputCount();
    if (nIn < 3) {
        error = "OM model expects >=3 inputs, got " + std::to_string(nIn);
        HIAIModelManager::GetInstance().UnloadModel();
        return false;
    }

    // --- Diagnose OM input idx -> size: print each OM input idx's expected
    // numel (GetInputSize/sizeof(float)) alongside the numel of the data we are
    // about to feed (hidden/rotary/mask), so a size mismatch is obvious.
    {
        auto absmax = [](const std::vector<float>& v) -> float {
            float m = 0.0f;
            for (float x : v) m = std::max(m, std::fabs(x));
            return m;
        };
        struct FeedInfo { int idx; const char* tag; const std::vector<float>& data; };
        FeedInfo feeds[3] = {
            {0, "hidden", hiddenData},
            {1, "rotary", rotaryData},
            {2, "mask",   maskData},
        };
        for (int k = 0; k < 3; ++k) {
            size_t inSize = HIAIModelManager::GetInstance().GetInputSize(feeds[k].idx);
            size_t inNumel = inSize / sizeof(float);
            OH_LOG_INFO(LOG_APP,
                "[OM input] idx=%{public}d (feeding %{public}s): OM expects numel=%{public}zu bytes=%{public}zu; "
                "data numel=%{public}zu absmax=%{public}.4f",
                feeds[k].idx, feeds[k].tag, inNumel, inSize,
                feeds[k].data.size(), absmax(feeds[k].data));
        }
    }

    // Feed real visual_pre outputs into OM model
    ret = HIAIModelManager::GetInstance().SetInputData(0, hiddenData.data(), hiddenData.size());
    if (ret != OH_NN_SUCCESS) {
        error = "SetInputData[0] failed, ret=" + std::to_string((int)ret);
        HIAIModelManager::GetInstance().UnloadModel();
        return false;
    }
    ret = HIAIModelManager::GetInstance().SetInputData(1, rotaryData.data(), rotaryData.size());
    if (ret != OH_NN_SUCCESS) {
        error = "SetInputData[1] failed, ret=" + std::to_string((int)ret);
        HIAIModelManager::GetInstance().UnloadModel();
        return false;
    }
    ret = HIAIModelManager::GetInstance().SetInputData(2, maskData.data(), maskData.size());
    if (ret != OH_NN_SUCCESS) {
        error = "SetInputData[2] failed, ret=" + std::to_string((int)ret);
        HIAIModelManager::GetInstance().UnloadModel();
        return false;
    }

    auto t0 = Clock::now();
    ret = HIAIModelManager::GetInstance().RunModel();
    latencyMs = Ms(Clock::now() - t0).count();

    if (ret != OH_NN_SUCCESS) {
        error = "RunModel failed, ret=" + std::to_string((int)ret);
        HIAIModelManager::GetInstance().UnloadModel();
        return false;
    }

    int nOut = HIAIModelManager::GetInstance().GetOutputCount();
    outputs.clear();
    outputs.resize(nOut);
    for (int oi = 0; oi < nOut; oi++) {
        outputs[oi] = HIAIModelManager::GetInstance().GetOutputData(oi);
    }

    HIAIModelManager::GetInstance().UnloadModel();
    return true;
}

static std::string findOmChunkFile(const std::string& modelDir, int chunkIndex) {
    const std::string namePrefix = "visual_blocks_npu_" + std::to_string(chunkIndex);
    DIR* dir = ::opendir(modelDir.c_str());
    if (dir == nullptr) return "";
    struct dirent* ent = nullptr;
    std::string found;
    while ((ent = ::readdir(dir)) != nullptr) {
        std::string name(ent->d_name);
        if (name.find(namePrefix) == 0 && name.find(".om") != std::string::npos) {
            found = modelDir + "/" + name;
            break;
        }
    }
    ::closedir(dir);
    return found;
}

// ---- Real-calib sample loader: reads bare float32 bin (unpacked from npz
// by unpack_calib_npz.py) + flat calib_meta.json. app has no zip/npz support,
// so host pre-unpacks npz -> bin. meta keys are flat: chunk{i}_<tag>_shape /
// _file / _numel, read with existing extractJsonString/Int.

static bool readBinaryFileToFloat(const std::string& path, std::vector<float>& out,
                                  size_t expectNumel, std::string& err) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) { err = "cannot open: " + path; return false; }
    size_t sz = (size_t)f.tellg();
    f.seekg(0, std::ios::beg);
    if (sz % sizeof(float) != 0) {
        err = "file size not multiple of float32: " + path;
        return false;
    }
    size_t numel = sz / sizeof(float);
    if (expectNumel > 0 && numel != expectNumel) {
        err = "numel mismatch: got " + std::to_string(numel) + " expect " +
              std::to_string(expectNumel) + " @ " + path;
        return false;
    }
    out.resize(numel);
    if (!f.read(reinterpret_cast<char*>(out.data()), sz)) {
        err = "read failed: " + path;
        return false;
    }
    return true;
}

static std::vector<int> parseShapeCsv(const std::string& csv) {
    std::vector<int> dims;
    size_t start = 0;
    while (start < csv.size()) {
        size_t comma = csv.find(',', start);
        std::string tok = (comma == std::string::npos)
            ? csv.substr(start) : csv.substr(start, comma - start);
        if (!tok.empty()) {
            // trim whitespace
            size_t a = tok.find_first_not_of(" \t");
            size_t b = tok.find_last_not_of(" \t");
            if (a != std::string::npos) {
                dims.push_back(std::atoi(tok.substr(a, b - a + 1).c_str()));
            }
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return dims;
}

struct RealCalibSample {
    VARP hidden;     // [1, S, 1024]
    VARP rotary;     // [2, S, 1, 64]
    VARP mask;       // [1, S, S]
    std::vector<int> hiddenShape, rotaryShape, maskShape;
};

static bool loadRealCalibSample(const std::string& calibDir, int chunkIndex,
                                RealCalibSample& out, std::string& err) {
    const std::string metaPath = calibDir + "/calib_meta.json";
    if (!fileExists(metaPath)) {
        err = "calib_meta.json not found: " + metaPath;
        return false;
    }
    const std::string meta = readTextFile(metaPath);
    const std::string prefix = "chunk" + std::to_string(chunkIndex);

    const std::string hFile = extractJsonString(meta, prefix + "_hidden_file", "");
    const std::string rFile = extractJsonString(meta, prefix + "_rotary_file", "");
    const std::string mFile = extractJsonString(meta, prefix + "_mask_file", "");
    if (hFile.empty() || rFile.empty() || mFile.empty()) {
        err = "calib_meta missing file entries for chunk " + std::to_string(chunkIndex);
        return false;
    }
    const std::string hShapeStr = extractJsonString(meta, prefix + "_hidden_shape", "");
    const std::string rShapeStr = extractJsonString(meta, prefix + "_rotary_shape", "");
    const std::string mShapeStr = extractJsonString(meta, prefix + "_mask_shape", "");
    const int hNumel = extractJsonInt(meta, prefix + "_hidden_numel", 0);
    const int rNumel = extractJsonInt(meta, prefix + "_rotary_numel", 0);
    const int mNumel = extractJsonInt(meta, prefix + "_mask_numel", 0);

    out.hiddenShape = parseShapeCsv(hShapeStr);
    out.rotaryShape = parseShapeCsv(rShapeStr);
    out.maskShape   = parseShapeCsv(mShapeStr);
    if (out.hiddenShape.empty() || out.rotaryShape.empty() || out.maskShape.empty()) {
        err = "calib_meta shape parse failed for chunk " + std::to_string(chunkIndex);
        return false;
    }

    std::vector<float> hVec, rVec, mVec;
    if (!readBinaryFileToFloat(calibDir + "/" + hFile, hVec, (size_t)hNumel, err)) return false;
    if (!readBinaryFileToFloat(calibDir + "/" + rFile, rVec, (size_t)rNumel, err)) return false;
    if (!readBinaryFileToFloat(calibDir + "/" + mFile, mVec, (size_t)mNumel, err)) return false;

    out.hidden = _Input(out.hiddenShape, NCHW, halide_type_of<float>());
    ::memcpy(out.hidden->writeMap<float>(), hVec.data(), hVec.size() * sizeof(float));
    out.rotary = _Input(out.rotaryShape, NCHW, halide_type_of<float>());
    ::memcpy(out.rotary->writeMap<float>(), rVec.data(), rVec.size() * sizeof(float));
    out.mask = _Input(out.maskShape, NCHW, halide_type_of<float>());
    ::memcpy(out.mask->writeMap<float>(), mVec.data(), mVec.size() * sizeof(float));
    return true;
}

// Save per-chunk OM/MNN-CPU/MNN-NPU outputs to <modelDir>/debug_outputs/ for
// offline Python comparison + plotting. Files per chunk i, output j:
//   chunk{i}_out{j}_{label}_{src}.bin   raw float32 (src = mnn_cpu / mnn_npu / om)
//   chunk{i}_meta.json                  shape + numel + label per output
// OM outputs (vector<vector<float>>) carry no shape; reuse MNN-CPU output shape
// (OM and MNN outputs share the same shape per output).
static void saveRealCalibChunkOutputs(const std::string& outDir, int chunkIdx,
                                      const std::string& chunkName,
                                      const std::vector<VARP>& cpuOutputs,
                                      const std::vector<VARP>& npuOutputs,
                                      const std::vector<std::vector<float>>& omOutputs) {
    ensureDirectoryRecursive(outDir);
    auto labelOf = [](size_t oi) {
        return (oi == 0) ? "hidden_states"
                         : ("deepstack_" + std::to_string(oi - 1));
    };
    auto shapeStrOf = [](const VARP& v) -> std::string {
        if (v.get() == nullptr || v->getInfo() == nullptr || v->getInfo()->dim.empty())
            return "";
        std::ostringstream ss;
        auto& dim = v->getInfo()->dim;
        for (size_t d = 0; d < dim.size(); ++d) {
            if (d) ss << "x";
            ss << dim[d];
        }
        return ss.str();
    };

    // dump each (src, output) as raw fp32 bin
    auto dumpVarp = [&](const VARP& v, const std::string& path) {
        std::vector<float> vec; std::string err;
        if (!readVarToFloatVector(v, vec, err)) return;
        saveVectorToBin(path, vec, err);
    };
    auto dumpVec = [&](const std::vector<float>& vec, const std::string& path) {
        std::string err;
        saveVectorToBin(path, vec, err);
    };

    const size_t nCpu = cpuOutputs.size();
    const size_t nNpu = npuOutputs.size();
    const size_t nOm  = omOutputs.size();
    const size_t nMax = std::max({nCpu, nNpu, nOm});
    for (size_t oi = 0; oi < nMax; ++oi) {
        const std::string label = labelOf(oi);
        if (oi < nCpu) {
            dumpVarp(cpuOutputs[oi], outDir + "/chunk" + std::to_string(chunkIdx) +
                     "_out" + std::to_string(oi) + "_" + label + "_mnn_cpu.bin");
        }
        if (oi < nNpu) {
            dumpVarp(npuOutputs[oi], outDir + "/chunk" + std::to_string(chunkIdx) +
                     "_out" + std::to_string(oi) + "_" + label + "_mnn_npu.bin");
        }
        if (oi < nOm) {
            dumpVec(omOutputs[oi], outDir + "/chunk" + std::to_string(chunkIdx) +
                    "_out" + std::to_string(oi) + "_" + label + "_om.bin");
        }
    }

    // meta json (flat-ish, easy to parse on host)
    std::ostringstream m;
    m << "{\n  \"chunk\": " << chunkIdx << ",\n";
    m << "  \"chunk_name\": \"" << chunkName << "\",\n";
    m << "  \"outputs\": [\n";
    for (size_t oi = 0; oi < nMax; ++oi) {
        const std::string label = labelOf(oi);
        std::string shapeStr;
        if (oi < nCpu) shapeStr = shapeStrOf(cpuOutputs[oi]);
        else if (oi < nNpu) shapeStr = shapeStrOf(npuOutputs[oi]);
        // numel from shape if available, else from om vector
        size_t numel = 0;
        if (!shapeStr.empty()) {
            // parse axbxc...
            std::string s = shapeStr;
            size_t p = 0; numel = 1; bool any = false;
            while (p < s.size()) {
                size_t x = s.find('x', p);
                std::string tok = (x == std::string::npos) ? s.substr(p) : s.substr(p, x - p);
                if (!tok.empty()) { numel *= (size_t)std::atoi(tok.c_str()); any = true; }
                if (x == std::string::npos) break;
                p = x + 1;
            }
            if (!any) numel = 0;
        } else if (oi < nOm) {
            numel = omOutputs[oi].size();
        }
        m << "    {\"out\": " << oi << ", \"label\": \"" << label
          << "\", \"shape\": \"" << shapeStr << "\", \"numel\": " << numel
          << ", \"sources\": [";
        std::vector<std::string> srcs;
        if (oi < nCpu) srcs.push_back("\"mnn_cpu\"");
        if (oi < nNpu) srcs.push_back("\"mnn_npu\"");
        if (oi < nOm)  srcs.push_back("\"om\"");
        for (size_t k = 0; k < srcs.size(); ++k) { if (k) m << ", "; m << srcs[k]; }
        m << "]}";
        if (oi + 1 < nMax) m << ",";
        m << "\n";
    }
    m << "  ]\n}\n";
    std::string metaStr = m.str();
    std::vector<uint8_t> metaBytes(metaStr.begin(), metaStr.end());
    std::string metaErr;
    writeFileBytes(outDir + "/chunk" + std::to_string(chunkIdx) + "_meta.json",
                   metaBytes.data(), metaBytes.size(), metaErr);
}

// ---- OM vs MNN visual chunk cross-validation with REAL calib inputs ----
// Each chunk reads its own npz-unpacked bin (from <modelDir>/calib/), instead
// of synthetic visual_pre output. Verifies OM(quantized) vs MNN-CPU(fp32)
// precision on real-image activations.
static std::string runOmVsMnnRealCalibTest(const std::string& modelRoot,
                                           int warmup = 1,
                                           int repeat = 2) {
    std::ostringstream log;
    std::string modelDir = modelRoot;
    if (!modelDir.empty() && modelDir.size() > 12 &&
        modelDir.substr(modelDir.size() - 12) == "/config.json") {
        modelDir = modelDir.substr(0, modelDir.find_last_of('/'));
    }
    if (!isDirectory(modelDir)) {
        log << "ERROR: model directory not found: " << modelDir << "\n";
        return log.str();
    }
    const std::string calibDir = modelDir + "/calib";
    if (!isDirectory(calibDir)) {
        log << "ERROR: calib directory not found: " << calibDir
            << " (push unpack_calib_npz.py output here)\n";
        return log.str();
    }

    auto chunkPaths = listVisualChunkModels(modelDir);
    if (chunkPaths.empty()) {
        log << "ERROR: no visual_blocks_npu_*.mnn found under: " << modelDir << "\n";
        return log.str();
    }

    log << "=== OM vs MNN Visual Chunk REAL-Calib Precision Test ===\n";
    log << "model_dir=" << modelDir << "\n";
    log << "calib_dir=" << calibDir << "\n";
    log << "chunk_count=" << chunkPaths.size() << "\n\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;

    MNN::BackendConfig npuCfg;
    npuCfg.memory = MNN::BackendConfig::Memory_High;
    Module::Config npuModuleCfg;
    npuModuleCfg.shapeMutable = false;
    npuModuleCfg.rearrange = false;
    const std::string configText = readTextFile(modelDir + "/config.json");
    const std::string visualBackend = extractJsonString(configText, "visual_blocks_backend_type", "hiai");
    const MNNForwardType npuType = visualBackendFromString(visualBackend);

    int totalOmPass = 0;
    int totalMnnPass = 0;
    int totalChunksWithOm = 0;
    int totalComparisons = 0;
    const int totalChunks = (int)chunkPaths.size();

    for (int i = 0; i < totalChunks; ++i) {
        const auto& chunkPath = chunkPaths[i];
        const std::string chunkName = basenameOf(chunkPath);

        log << "[" << (i + 1) << "/" << totalChunks << "] " << chunkName << "\n";

        // --- Load real calib sample for this chunk ---
        RealCalibSample sample;
        std::string loadErr;
        if (!loadRealCalibSample(calibDir, i, sample, loadErr)) {
            log << "ERROR: load calib sample failed for chunk " << i << ": " << loadErr << "\n\n";
            break;
        }
        log << "input hidden shape=" << varShapeStringLocal(sample.hidden)
            << " rotary shape=" << varShapeStringLocal(sample.rotary)
            << " mask shape=" << varShapeStringLocal(sample.mask) << "\n";

        // --- Extract float data for OM input ---
        std::vector<float> hiddenVec, rotaryVec, maskVec;
        std::string readErr;
        if (!readVarToFloatVector(sample.hidden, hiddenVec, readErr) ||
            !readVarToFloatVector(sample.rotary, rotaryVec, readErr) ||
            !readVarToFloatVector(sample.mask, maskVec, readErr)) {
            log << "ERROR: read calib tensor failed: " << readErr << "\n\n";
            break;
        }

        // --- MNN CPU baseline (fp32 golden reference) ---
        const std::vector<VARP> chunkInputs = {sample.hidden, sample.rotary, sample.mask};
        {
            const char* tags[3] = {"hidden", "rotary", "mask"};
            for (size_t k = 0; k < chunkInputs.size() && k < 3; ++k) {
                auto info = chunkInputs[k]->getInfo();
                size_t numel = info ? (size_t)info->size : 0;
                std::vector<float> v; std::string e;
                float am = 0.0f;
                if (readVarToFloatVector(chunkInputs[k], v, e)) {
                    for (float x : v) am = std::max(am, std::fabs(x));
                }
                OH_LOG_INFO(LOG_APP,
                    "[MNN input] chunk=%d %s: numel=%zu absmax=%.4f", i, tags[k], numel, am);
            }
        }
        ChunkBenchResult cpuRes;
        if (!runModuleBench(chunkPath, MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg,
                            chunkInputs, warmup, repeat, cpuRes)) {
            log << "ERROR: MNN CPU run failed: " << cpuRes.info << "\n\n";
            break;
        }
        log << "MNN-CPU  steady(x" << repeat << ")=" << cpuRes.avgMs << "ms " << cpuRes.info << "\n";

        // --- MNN NPU (if available) ---
        ChunkBenchResult mnnNpuRes;
        bool mnnNpuOk = runModuleBench(chunkPath, npuType, npuCfg, npuModuleCfg,
                                       chunkInputs, warmup, repeat, mnnNpuRes);
        if (mnnNpuOk) {
            log << "MNN-NPU  steady(x" << repeat << ")=" << mnnNpuRes.avgMs << "ms "
                << mnnNpuRes.info << "\n";
        } else {
            log << "MNN-NPU  run failed: " << mnnNpuRes.info << "\n";
        }

        // --- OM offline model (quantized) ---
        std::string omPath = findOmChunkFile(modelDir, i);
        std::vector<std::vector<float>> omOutputs;
        double omLatencyMs = -1.0;
        bool omOk = false;
        std::string omErr;
        if (omPath.empty()) {
            log << "OM       SKIP: no .om file found for chunk " << i << "\n";
        } else {
            log << "OM       file=" << basenameOf(omPath) << "\n";
            omOk = runOmChunkOnce(omPath, hiddenVec, rotaryVec, maskVec,
                                  omLatencyMs, omOutputs, omErr);
            if (omOk) {
                log << "OM       latency=" << omLatencyMs << "ms"
                    << "  outputs=" << omOutputs.size() << "\n";
                totalChunksWithOm++;
            } else {
                log << "OM       run failed: " << omErr << "\n";
            }
        }

        // --- Cross-validation: OM(quantized) vs MNN-CPU(fp32) ---
        bool chunkOmPass = true;
        if (omOk) {
            log << "  --- OM vs MNN-CPU (real calib) ---\n";
            size_t nCmp = std::min(omOutputs.size(), cpuRes.outputs.size());
            for (size_t oi = 0; oi < nCmp; ++oi) {
                std::vector<float> cpuVec;
                std::string cpuReadErr;
                if (!readVarToFloatVector(cpuRes.outputs[oi], cpuVec, cpuReadErr)) {
                    log << "  [output" << oi << "] MNN-CPU read failed: " << cpuReadErr << "\n";
                    chunkOmPass = false;
                    continue;
                }
                const std::string label = (oi == 0) ? "hidden_states"
                    : ("deepstack_hidden_" + std::to_string(oi - 1));
                if (nCmp == 1) {
                    log << compareOutputVectors(cpuVec, omOutputs[oi], "om_vs_cpu/" + label, chunkOmPass);
                } else {
                    log << compareOutputVectors(cpuVec, omOutputs[nCmp - 1 - oi], "om_vs_cpu/" + label, chunkOmPass);
                }
            }
            if (omOutputs.size() != cpuRes.outputs.size()) {
                chunkOmPass = false;
                log << "  output_count mismatch OM=" << omOutputs.size()
                    << " MNN-CPU=" << cpuRes.outputs.size() << "\n";
            }
            if (chunkOmPass) totalOmPass++;
            totalComparisons++;
        }

        // --- MNN-CPU vs MNN-NPU (same real input) ---
        bool chunkMnnPass = true;
        if (mnnNpuOk) {
            log << "  --- MNN-CPU vs MNN-NPU (real calib) ---\n";
            size_t nCmp = std::min(mnnNpuRes.outputs.size(), cpuRes.outputs.size());
            for (size_t oi = 0; oi < nCmp; ++oi) {
                std::vector<float> cpuVec, npuVec;
                std::string cpuReadErr, npuReadErr;
                if (!readVarToFloatVector(cpuRes.outputs[oi], cpuVec, cpuReadErr)) {
                    log << "  [output" << oi << "] MNN-CPU read failed: " << cpuReadErr << "\n";
                    chunkMnnPass = false;
                    continue;
                }
                if (!readVarToFloatVector(mnnNpuRes.outputs[oi], npuVec, npuReadErr)) {
                    log << "  [output" << oi << "] MNN-NPU read failed: " << npuReadErr << "\n";
                    chunkMnnPass = false;
                    continue;
                }
                const std::string label = (oi == 0) ? "hidden_states"
                    : ("deepstack_hidden_" + std::to_string(oi - 1));
                if (nCmp == 1) {
                    log << compareOutputVectors(cpuVec, npuVec, "mnn_cpu_vs_npu/" + label, chunkMnnPass);
                } else {
                    log << compareOutputVectors(cpuVec, npuVec, "mnn_cpu_vs_npu/" + label, chunkMnnPass);
                }
            }
            if (chunkMnnPass) totalMnnPass++;
        }

        // --- Save outputs for offline Python comparison + plotting ---
        // -> <modelDir>/debug_outputs/chunk{i}_out{j}_{label}_{mnn_cpu,mnn_npu,om}.bin
        //    + chunk{i}_meta.json (shape/numel/label per output)
        {
            const std::string outDir = modelDir + "/debug_outputs";
            const std::vector<VARP> emptyV;
            saveRealCalibChunkOutputs(
                outDir, i, chunkName,
                cpuRes.outputs,
                mnnNpuOk ? mnnNpuRes.outputs : emptyV,
                omOk ? omOutputs : std::vector<std::vector<float>>());
            log << "  saved outputs -> " << outDir << "/chunk" << i << "_*\n";
        }

        log << "\n";
    }

    log << "======================================\n";
    log << "REAL-Calib Test Complete!\n";
    log << "======================================\n";
    log << "  chunks_with_om=" << totalChunksWithOm << "\n";
    log << "  om_vs_cpu_pass=" << totalOmPass << "/" << totalComparisons << "\n";
    log << "  mnn_cpu_vs_npu_pass=" << totalMnnPass << "/" << (int)chunkPaths.size() << "\n";
    return log.str();
}



static std::string runOmVsMnnChunkTest(const std::string& modelRoot,
                                       int seqLen = 608,
                                       int warmup = 1,
                                       int repeat = 2) {
    std::ostringstream log;
    std::string modelDir = modelRoot;
    if (!modelDir.empty() && modelDir.size() > 12 &&
        modelDir.substr(modelDir.size() - 12) == "/config.json") {
        modelDir = modelDir.substr(0, modelDir.find_last_of('/'));
    }
    if (!isDirectory(modelDir)) {
        log << "ERROR: model directory not found: " << modelDir << "\n";
        return log.str();
    }

    const std::string configPath = modelDir + "/config.json";
    const std::string configText = readTextFile(configPath);
    const int numGridPerSide = extractJsonInt(configText, "num_grid_per_side", 48);
    const std::string visualBackend = extractJsonString(configText, "visual_blocks_backend_type", "hiai");
    const MNNForwardType npuType = visualBackendFromString(visualBackend);

    const std::string prePath = modelDir + "/visual_pre.mnn";
    if (!fileExists(prePath)) {
        log << "ERROR: visual_pre.mnn not found: " << prePath << "\n";
        return log.str();
    }
    auto chunkPaths = listVisualChunkModels(modelDir);
    if (chunkPaths.empty()) {
        log << "ERROR: no visual_blocks_npu_*.mnn found under: " << modelDir << "\n";
        return log.str();
    }

    log << "=== OM vs MNN Visual Chunk Cross-Validation Test ===\n";
    log << "model_dir=" << modelDir << "\n";
    log << "chunk_count=" << chunkPaths.size() << "\n";
    log << "seq_len=" << seqLen << "  num_grid_per_side=" << numGridPerSide
        << "  visual_backend=" << visualBackend
        << " (" << forwardTypeName(npuType) << ")\n";

    MNN::BackendConfig cpuCfg = makeCpuBackendConfig();
    Module::Config cpuModuleCfg;
    cpuModuleCfg.shapeMutable = true;
    cpuModuleCfg.rearrange = true;

    MNN::ScheduleConfig preSched;
    preSched.type = MNN_FORWARD_CPU;
    preSched.numThread = 1;
    preSched.backendConfig = &cpuCfg;
    std::shared_ptr<Executor::RuntimeManager> preRt(
        Executor::RuntimeManager::createRuntimeManager(preSched));
    if (preRt.get() == nullptr) {
        log << "ERROR: create CPU runtime for visual_pre failed\n";
        return log.str();
    }
    std::shared_ptr<Module> preModule(Module::load({}, {}, prePath.c_str(), preRt, &cpuModuleCfg));
    if (preModule.get() == nullptr || preModule->getInfo() == nullptr) {
        log << "ERROR: load visual_pre.mnn failed\n";
        return log.str();
    }
    const auto* preInfo = preModule->getInfo();
    bool hasQwen3Pos = false;
    for (const auto& name : preInfo->inputNames) {
        if (name == "idx_tensor") {
            hasQwen3Pos = true;
            break;
        }
    }
    if (!hasQwen3Pos) {
        log << "ERROR: visual_pre.mnn inputs do not contain idx_tensor; "
            << "this test currently targets Qwen3VL split-export models only.\n";
        return log.str();
    }
    int patchDim = 1536;
    if (!preInfo->inputs.empty() && preInfo->inputs[0].dim.size() >= 2 && preInfo->inputs[0].dim[1] > 0) {
        patchDim = preInfo->inputs[0].dim[1];
    }

    std::string buildErr;
    auto preInputs = buildQwen3VlPreInputs(seqLen, patchDim, numGridPerSide, buildErr);
    if (!buildErr.empty()) {
        log << "ERROR: failed to build visual_pre inputs: " << buildErr << "\n";
        return log.str();
    }
    auto preOut = preModule->onForward(preInputs);
    if (preOut.size() < 2 || preOut[0].get() == nullptr || preOut[1].get() == nullptr) {
        log << "ERROR: visual_pre output invalid, expected at least 2 tensors\n";
        return log.str();
    }
    auto hidden0 = cloneToHostInput(preOut[0], "visual_hidden_0");
    auto rotary = cloneToHostInput(preOut[1], "visual_rotary");
    if (hidden0.get() == nullptr || rotary.get() == nullptr) {
        log << "ERROR: failed to materialize visual_pre outputs to host\n";
        return log.str();
    }
    auto hiddenInfo = hidden0->getInfo();
    if (hiddenInfo == nullptr || hiddenInfo->dim.empty()) {
        log << "ERROR: hidden_states info missing after visual_pre\n";
        return log.str();
    }
    const int hiddenSeqLen = hiddenInfo->dim[0];
    auto attentionMask = _Input({1, hiddenSeqLen, hiddenSeqLen}, NCHW);
    ::memset(attentionMask->writeMap<float>(), 0, (size_t)hiddenSeqLen * hiddenSeqLen * sizeof(float));
    attentionMask = cloneToHostInput(attentionMask, "visual_mask");
    if (attentionMask.get() == nullptr) {
        log << "ERROR: failed to build attention_mask\n";
        return log.str();
    }

    log << "visual_pre hidden_states shape=" << varShapeStringLocal(hidden0)
        << " rotary shape=" << varShapeStringLocal(rotary)
        << " mask shape=" << varShapeStringLocal(attentionMask) << "\n\n";

    MNN::BackendConfig npuCfg;
    npuCfg.memory = MNN::BackendConfig::Memory_High;
    Module::Config npuModuleCfg;
    npuModuleCfg.shapeMutable = false;
    npuModuleCfg.rearrange = false;

    VARP currentHidden = hidden0;
    int totalOmPass = 0;
    int totalMnnPass = 0;
    int totalChunksWithOm = 0;
    int totalComparisons = 0;
    const int totalChunks = (int)chunkPaths.size();

    for (int i = 0; i < 1; ++i) {
        const auto& chunkPath = chunkPaths[i];
        const std::string chunkName = basenameOf(chunkPath);

        log << "[" << (i + 1) << "/" << totalChunks << "] " << chunkName << "\n";
        log << "input hidden shape=" << varShapeStringLocal(currentHidden)
            << " rotary shape=" << varShapeStringLocal(rotary)
            << " mask shape=" << varShapeStringLocal(attentionMask) << "\n";

        // --- Extract float data for OM input ---
        std::vector<float> hiddenVec, rotaryVec, maskVec;
        std::string readErr;
        if (!readVarToFloatVector(currentHidden, hiddenVec, readErr)) {
            log << "ERROR: read currentHidden failed: " << readErr << "\n\n";
            break;
        }
        if (!readVarToFloatVector(rotary, rotaryVec, readErr)) {
            log << "ERROR: read rotary failed: " << readErr << "\n\n";
            break;
        }
        if (!readVarToFloatVector(attentionMask, maskVec, readErr)) {
            log << "ERROR: read attentionMask failed: " << readErr << "\n\n";
            break;
        }

        // --- MNN CPU baseline (golden reference) ---
        const std::vector<VARP> chunkInputs = {currentHidden, rotary, attentionMask};
        {
            const char* tags[3] = {"hidden", "rotary", "mask"};
            for (size_t k = 0; k < chunkInputs.size() && k < 3; ++k) {
                auto info = chunkInputs[k]->getInfo();
                size_t numel = info ? (size_t)info->size : 0;
                std::vector<float> v; std::string e;
                float am = 0.0f;
                if (readVarToFloatVector(chunkInputs[k], v, e)) {
                    for (float x : v) am = std::max(am, std::fabs(x));
                }
                OH_LOG_INFO(LOG_APP,
                    "[MNN input] chunk=%d %s: numel=%zu absmax=%.4f", i, tags[k], numel, am);
            }
        }
        ChunkBenchResult cpuRes;
        bool cpuOk = runModuleBench(chunkPath, MNN_FORWARD_CPU, cpuCfg, cpuModuleCfg,
                                     chunkInputs, warmup, repeat, cpuRes);
        if (!cpuOk) {
            log << "ERROR: MNN CPU run failed: " << cpuRes.info << "\n\n";
            break;
        }
        log << "MNN-CPU  steady(x" << repeat << ")=" << cpuRes.avgMs << "ms " << cpuRes.info << "\n";

        // --- MNN NPU ---
        ChunkBenchResult mnnNpuRes;
        bool mnnNpuOk = runModuleBench(chunkPath, npuType, npuCfg, npuModuleCfg,
                                        chunkInputs, warmup, repeat, mnnNpuRes);
        if (mnnNpuOk) {
            log << "MNN-NPU  steady(x" << repeat << ")=" << mnnNpuRes.avgMs << "ms "
                << mnnNpuRes.info << "\n";
        } else {
            log << "MNN-NPU  run failed: " << mnnNpuRes.info << "\n";
        }

        // --- OM offline model ---
        std::string omPath = findOmChunkFile(modelDir, i);
        std::vector<std::vector<float>> omOutputs;
        double omLatencyMs = -1.0;
        bool omOk = false;
        std::string omErr;

        if (omPath.empty()) {
            log << "OM       SKIP: no .om file found for chunk " << i
                << " (expected visual_blocks_npu_" << i << "*.om)\n";
        } else {
            log << "OM       file=" << basenameOf(omPath) << "\n";
            omOk = runOmChunkOnce(omPath, hiddenVec, rotaryVec, maskVec,
                                  omLatencyMs, omOutputs, omErr);
            if (omOk) {
                log << "OM       latency=" << omLatencyMs << "ms"
                    << "  outputs=" << omOutputs.size() << "\n";
                totalChunksWithOm++;
            } else {
                log << "OM       run failed: " << omErr << "\n";
            }
        }

        // --- Cross-validation ---
        bool chunkOmPass = true;
        bool chunkMnnPass = true;

        // OM vs MNN-CPU
        if (omOk && cpuOk) {
            log << "  --- OM vs MNN-CPU ---\n";
            size_t nCmp = std::min(omOutputs.size(), cpuRes.outputs.size());
            for (size_t oi = 0; oi < nCmp; ++oi) {
                std::vector<float> cpuVec;
                std::string cpuReadErr;
                if (!readVarToFloatVector(cpuRes.outputs[oi], cpuVec, cpuReadErr)) {
                    log << "  [output" << oi << "] MNN-CPU read failed: " << cpuReadErr << "\n";
                    chunkOmPass = false;
                    continue;
                }
                const std::string label = (oi == 0) ? "hidden_states"
                    : ("deepstack_hidden_" + std::to_string(oi - 1));
                if (nCmp == 1){
                    log << compareOutputVectors(cpuVec, omOutputs[oi], "om_vs_cpu/" + label, chunkOmPass);
                } else {
                    log << compareOutputVectors(cpuVec, omOutputs[nCmp - 1 - oi], "om_vs_cpu/" + label, chunkOmPass);
                }
            }
            if (omOutputs.size() != cpuRes.outputs.size()) {
                chunkOmPass = false;
                log << "  output_count mismatch OM=" << omOutputs.size()
                    << " MNN-CPU=" << cpuRes.outputs.size() << "\n";
            }
            if (chunkOmPass) totalOmPass++;
            totalComparisons++;
        }

        // MNN-CPU vs MNN-NPU (existing comparison)
        if (mnnNpuOk && cpuOk) {
            log << "  --- MNN-CPU vs MNN-NPU ---\n";
            size_t nCmp = std::min(mnnNpuRes.outputs.size(), cpuRes.outputs.size());
            for (size_t oi = 0; oi < nCmp; ++oi) {
                std::vector<float> cpuVec, npuVec;
                std::string cpuReadErr, npuReadErr;
                if (!readVarToFloatVector(cpuRes.outputs[oi], cpuVec, cpuReadErr)) {
                    log << "  [output" << oi << "] MNN-CPU read failed: " << cpuReadErr << "\n";
                    chunkMnnPass = false;
                    continue;
                }
                if (!readVarToFloatVector(mnnNpuRes.outputs[oi], npuVec, npuReadErr)) {
                    log << "  [output" << oi << "] MNN-NPU read failed: " << npuReadErr << "\n";
                    chunkMnnPass = false;
                    continue;
                }
                const std::string label = (oi == 0) ? "hidden_states"
                    : ("deepstack_hidden_" + std::to_string(oi - 1));
                log << compareOutputVectors(cpuVec, npuVec, "mnn_cpu_vs_npu/" + label, chunkMnnPass);
            }
            if (mnnNpuRes.outputs.size() != cpuRes.outputs.size()) {
                chunkMnnPass = false;
                log << "  output_count mismatch MNN-NPU=" << mnnNpuRes.outputs.size()
                    << " MNN-CPU=" << cpuRes.outputs.size() << "\n";
            }
            if (chunkMnnPass) totalMnnPass++;
        }

        // OM vs MNN-NPU (direct comparison between two NPU paths)
        if (omOk && mnnNpuOk) {
            log << "  --- OM vs MNN-NPU ---\n";
            bool omVsNpuPass = true;
            size_t nCmp = std::min(omOutputs.size(), mnnNpuRes.outputs.size());
            for (size_t oi = 0; oi < nCmp; ++oi) {
                std::vector<float> npuVec;
                std::string npuReadErr;
                if (!readVarToFloatVector(mnnNpuRes.outputs[oi], npuVec, npuReadErr)) {
                    log << "  [output" << oi << "] MNN-NPU read failed: " << npuReadErr << "\n";
                    omVsNpuPass = false;
                    continue;
                }
                const std::string label = (oi == 0) ? "hidden_states"
                    : ("deepstack_hidden_" + std::to_string(oi - 1));
                if (nCmp == 1){
                    log << compareOutputVectors(omOutputs[oi], npuVec,"om_vs_mnn_npu/" + label, omVsNpuPass);
                } else {
                    log << compareOutputVectors(omOutputs[nCmp - 1 - oi], npuVec,"om_vs_mnn_npu/" + label, omVsNpuPass);
                }
                    // log << compareOutputVectors(omOutputs[oi], npuVec, "om_vs_mnn_npu/" + label, omVsNpuPass);
            }
            if (!omVsNpuPass) {
                log << "  OM vs MNN-NPU: WARN\n";
            }
        }

        // Save debug outputs
        {
            std::string outDir = modelDir + "/debug_outputs";
            ensureDirectoryRecursive(outDir);
            if (omOk && cpuOk) {
                // Save OM outputs alongside CPU for offline analysis
                for (size_t oi = 0; oi < omOutputs.size() && oi < cpuRes.outputs.size(); ++oi) {
                    std::string omPath2 = outDir + "/chunk" + std::to_string(i + 1)
                                        + "_out" + std::to_string(oi) + "_om.bin";
                    std::string saveErr;
                    saveVectorToBin(omPath2, omOutputs[oi], saveErr);
                }
            }
            if (cpuOk && mnnNpuOk) {
                saveChunkOutputs(outDir, i, chunkName, cpuRes.outputs, mnnNpuRes.outputs);
            }
        }

        // Carry CPU hidden forward for next chunk
        currentHidden = cloneToHostInput(cpuRes.outputs[0], "visual_hidden_next");
        if (currentHidden.get() == nullptr) {
            log << "ERROR: failed to carry CPU hidden_states into next chunk\n\n";
            break;
        }

        if (omOk && chunkOmPass && chunkMnnPass) {
            log << "Chunk result: PASS\n\n";
        } else if (omOk) {
            log << "Chunk result: WARN (OM comparison mismatch)\n\n";
        } else {
            log << "Chunk result: WARN (OM not available)\n\n";
        }
    }

    log << "=== OM vs MNN Summary ===\n";
    log << "  total_chunks=" << totalChunks << "\n";
    log << "  chunks_with_om=" << totalChunksWithOm << "\n";
    log << "  om_vs_cpu_pass=" << totalOmPass << "/" << totalComparisons << "\n";
    log << "  mnn_cpu_vs_npu_pass=" << totalMnnPass << "/" << (int)chunkPaths.size() << "\n";
    log << "=========================\n";
    return log.str();
}

} // namespace

static void OpTestExecute(napi_env env, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);
    std::ostringstream result;

    // Parse config: "ic,oc,ih,iw,kh,kw,strideH,strideW,group"
    // or "preset" for predefined test suite
    std::string cfg = asyncData->inputStr;

    if (cfg == "preset" || cfg.empty()) {
        // Typical ViT conv patterns, batch=1
        struct TestCase { int ic, oc, ih, iw, kh, kw, sh, sw, g; const char* name; };
        TestCase cases[] = {
            {3,   64,  14, 14, 7, 7, 2, 2, 1, "patch_embed_7x7"},
            {64,  128, 7,  7,  1, 1, 1, 1, 1, "proj_1x1_small"},
            {128, 256, 7,  7,  1, 1, 1, 1, 1, "proj_1x1_medium"},
            {3,   768, 14, 14, 14,14,14,14,1, "vit_patch14"},
            {32,  32,  8,  8,  3, 3, 1, 1, 1, "conv3x3_basic"},
            {64,  64,  8,  8,  3, 3, 1, 1, 64,"depthwise_3x3"},
        };
        int n = sizeof(cases) / sizeof(cases[0]);
        int pass = 0;
        for (int i = 0; i < n; i++) {
            auto& c = cases[i];
            result << "[" << (i+1) << "/" << n << "] " << c.name << "\n";
            std::string r = runConvTest(c.ic, c.oc, c.ih, c.iw, c.kh, c.kw, c.sh, c.sw, c.g);
            result << r;
            if (r.find("PASS") != std::string::npos) pass++;
            result << "\n";
        }
        result << "=== Summary: " << pass << "/" << n << " passed ===\n";
    } else if (cfg == "qwen3vl") {
        // Real Qwen3VL visual encoder ops (matmul-converted 1x1 conv, N=608 tokens)
        // warmup=2 repeat=5 to keep runtime reasonable on device
        struct TestCase { int n, ic, oc, kh, kw, g; const char* name; };
        TestCase cases[] = {
            {608, 1024, 1024, 1, 1, 1, "attn_qkv/out_proj (1024->1024)"},
            {608, 1024, 4096, 1, 1, 1, "mlp_fc1 (1024->4096)"},
            {608, 4096, 1024, 1, 1, 1, "mlp_fc2 (4096->1024)"},
        };
        int n = sizeof(cases) / sizeof(cases[0]);
        int pass = 0;
        for (int i = 0; i < n; i++) {
            auto& c = cases[i];
            result << "[" << (i+1) << "/" << n << "] " << c.name << "\n";
            // ih=iw=1 (matmul-as-conv), batch=N
            std::string r = runConvTest(c.ic, c.oc, 1, 1, c.kh, c.kw, 1, 1, c.g, c.n, 2, 5);
            result << r;
            if (r.find("PASS") != std::string::npos) pass++;
            result << "\n";
        }
        result << "=== Qwen3VL Summary: " << pass << "/" << n << " passed ===\n";
    } else if (cfg == "qwen3vl_int8") {
        // Same ops as qwen3vl but weights quantized to int8 per-channel symmetric.
        // Lets us see if CPU's int8 DynamicQuant beats fp16-on-NPU for these shapes.
        struct TestCase { int n, ic, oc, kh, kw, g; const char* name; };
        TestCase cases[] = {
            {608, 1024, 1024, 1, 1, 1, "attn_qkv/out_proj (1024->1024)"},
            {608, 1024, 4096, 1, 1, 1, "mlp_fc1 (1024->4096)"},
            {608, 4096, 1024, 1, 1, 1, "mlp_fc2 (4096->1024)"},
        };
        int n = sizeof(cases) / sizeof(cases[0]);
        int pass = 0;
        for (int i = 0; i < n; i++) {
            auto& c = cases[i];
            result << "[" << (i+1) << "/" << n << "] " << c.name << "\n";
            std::string r = runConvTestInt8(c.ic, c.oc, 1, 1, c.kh, c.kw, 1, 1, c.g, c.n, 2, 5);
            result << r;
            if (r.find("PASS") != std::string::npos) pass++;
            result << "\n";
        }
        result << "=== Qwen3VL Int8 Summary: " << pass << "/" << n << " passed ===\n";
    } else if (cfg == "qwen3vl_attn") {
        // Qwen3VL visual encoder self-attention — shape captured from
        // on-device NPUAttention.onResize log:
        //   Q[B=1,Sq=608,H=16,D=64] K[1,608,16,64] V[1,608,16,64] mask=3D[1,608,608]
        // One case with mask, one without, so we cover both NPUAttention code
        // paths (the mask-Reshape-Add branch and the no-mask branch).
        struct TestCase { int b, s, h, d; bool mask; const char* name; };
        TestCase cases[] = {
            {1, 608, 16, 64, true,  "attn_block0 with mask [1,608,608]"},
//            {1, 608, 16, 64, false, "attn_block0 no-mask"},
        };
        int n = sizeof(cases) / sizeof(cases[0]);
        int pass = 0;
        for (int i = 0; i < n; i++) {
            auto& c = cases[i];
            result << "[" << (i+1) << "/" << n << "] " << c.name << "\n";
            std::string r = runAttentionTest(c.b, c.s, c.h, c.d, c.mask, 1, 2);
            result << r;
            if (r.find("PASS") != std::string::npos) pass++;
            result << "\n";
        }
        result << "=== Qwen3VL Attn Summary: " << pass << "/" << n << " passed ===\n";
    } else if (cfg == "qwen3vl_rope") {
        result << runQwen3VlRopeTest(608, 16, 64, 1, 2);
    } else if (cfg == "qwen3vl_tanh") {
        result << runTanhTest(1, 2);
    } else if (cfg == "qwen3vl_gelu") {
        result << runGeluTest(1, 2);
    } else if (cfg == "qwen3vl_ln_ab" || cfg.rfind("qwen3vl_ln_ab|", 0) == 0) {
        // Accepted payload shapes (modelDir is ignored — the new test uses
        // synthetic weights, but we keep the positional parse so existing UI
        // trigger `qwen3vl_ln_ab|<modelDir>|<seqLen>` still works):
        //   qwen3vl_ln_ab
        //   qwen3vl_ln_ab|<seqLen>
        //   qwen3vl_ln_ab|<modelDir>|<seqLen>
        //   qwen3vl_ln_ab|<modelDir>|<seqLen>|<hiddenDim>
        int seqLen = 608;
        int hiddenDim = 1024;
        if (cfg.rfind("qwen3vl_ln_ab|", 0) == 0) {
            std::string payload = cfg.substr(std::string("qwen3vl_ln_ab|").size());
            std::vector<std::string> tokens;
            size_t pos = 0;
            while (pos <= payload.size()) {
                size_t nxt = payload.find('|', pos);
                if (nxt == std::string::npos) {
                    tokens.push_back(payload.substr(pos));
                    break;
                }
                tokens.push_back(payload.substr(pos, nxt - pos));
                pos = nxt + 1;
            }
            // Drop a leading path-like token (anything starting with '/')
            if (!tokens.empty() && !tokens.front().empty() && tokens.front()[0] == '/') {
                tokens.erase(tokens.begin());
            }
            if (!tokens.empty() && !tokens[0].empty()) {
                seqLen = std::max(1, std::atoi(tokens[0].c_str()));
            }
            if (tokens.size() >= 2 && !tokens[1].empty()) {
                hiddenDim = std::max(1, std::atoi(tokens[1].c_str()));
            }
        }
        result << runQwen3VlLayerNormABTest(seqLen, hiddenDim, 1, 2);
    } else if (cfg == "qwen3vl_ln_ab_g0" || cfg.rfind("qwen3vl_ln_ab_g0|", 0) == 0) {
        // Diagnostic variant: gamma=0, beta=real. Math says output ≡ beta.
        // If NPU output ALSO equals beta in real-gamma mode, the gamma input
        // is being ignored by hiai::op::LayerNorm.
        // Payload: qwen3vl_ln_ab_g0[|<seqLen>[|<hiddenDim>]]
        int seqLen = 608;
        int hiddenDim = 1024;
        if (cfg.rfind("qwen3vl_ln_ab_g0|", 0) == 0) {
            std::string payload = cfg.substr(std::string("qwen3vl_ln_ab_g0|").size());
            std::vector<std::string> tokens;
            size_t pos = 0;
            while (pos <= payload.size()) {
                size_t nxt = payload.find('|', pos);
                if (nxt == std::string::npos) {
                    tokens.push_back(payload.substr(pos));
                    break;
                }
                tokens.push_back(payload.substr(pos, nxt - pos));
                pos = nxt + 1;
            }
            if (!tokens.empty() && !tokens.front().empty() && tokens.front()[0] == '/') {
                tokens.erase(tokens.begin());
            }
            if (!tokens.empty() && !tokens[0].empty()) {
                seqLen = std::max(1, std::atoi(tokens[0].c_str()));
            }
            if (tokens.size() >= 2 && !tokens[1].empty()) {
                hiddenDim = std::max(1, std::atoi(tokens[1].c_str()));
            }
        }
        result << runQwen3VlLayerNormABTest(seqLen, hiddenDim, 1, 2, /*gammaZero=*/true);
    } else if (cfg.rfind("qwen3vl_chunks|", 0) == 0) {
        std::string payload = cfg.substr(std::string("qwen3vl_chunks|").size());
        std::string modelDir = payload;
        int seqLen = 608;
        auto splitPos = payload.find('|');
        if (splitPos != std::string::npos) {
            modelDir = payload.substr(0, splitPos);
            auto seqStr = payload.substr(splitPos + 1);
            if (!seqStr.empty()) {
                seqLen = std::max(1, std::atoi(seqStr.c_str()));
            }
        }
        result << runQwen3VlChunkModelTest(modelDir, seqLen, 1, 2);
    } else if (cfg.rfind("om_vs_mnn_chunks|", 0) == 0) {
        std::string payload = cfg.substr(std::string("om_vs_mnn_chunks|").size());
        std::string modelDir = payload;
        int seqLen = 608;
        auto splitPos = payload.find('|');
        if (splitPos != std::string::npos) {
            modelDir = payload.substr(0, splitPos);
            auto seqStr = payload.substr(splitPos + 1);
            if (!seqStr.empty()) {
                seqLen = std::max(1, std::atoi(seqStr.c_str()));
            }
        }
        result << runOmVsMnnChunkTest(modelDir, seqLen, 1, 2);
    } else if (cfg.rfind("om_vs_mnn_real_calib|", 0) == 0) {
        std::string payload = cfg.substr(std::string("om_vs_mnn_real_calib|").size());
        std::string modelDir = payload;
        // calib bin 放在 <modelDir>/calib/ 下 (不分子目录).
        // 支持 om_vs_mnn_real_calib|<modelDir> 或带 |warmup|repeat.
        int warmup = 1, repeat = 2;
        auto splitPos = payload.find('|');
        if (splitPos != std::string::npos) {
            modelDir = payload.substr(0, splitPos);
            auto rest = payload.substr(splitPos + 1);
            auto split2 = rest.find('|');
            if (split2 != std::string::npos) {
                warmup = std::max(1, std::atoi(rest.substr(0, split2).c_str()));
                repeat = std::max(1, std::atoi(rest.substr(split2 + 1).c_str()));
            } else if (!rest.empty()) {
                warmup = std::max(1, std::atoi(rest.c_str()));
            }
        }
        result << runOmVsMnnRealCalibTest(modelDir, warmup, repeat);
    } else {
        // Custom: "N,ic,oc,ih,iw[,kh,kw,sh,sw,group]"
        int N=1, ic=0, oc=0, ih=0, iw=0, kh=1, kw=1, sh=1, sw=1, g=1;
        int parsed = sscanf(cfg.c_str(), "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
                            &N, &ic, &oc, &ih, &iw, &kh, &kw, &sh, &sw, &g);
        if (parsed < 5 || ic <= 0 || oc <= 0 || ih <= 0 || iw <= 0 || N <= 0) {
            result << "ERROR: invalid config: " << cfg << "\n";
            result << "Format: N,ic,oc,ih,iw[,kh,kw,sh,sw,group]\n";
        } else {
            result << runConvTest(ic, oc, ih, iw, kh, kw, sh, sw, g, N);
        }
    }

    asyncData->success = true;
    asyncData->outputStr = result.str();
}

static napi_value OpTestAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    std::string config = "preset";
    if (argc >= 1) {
        size_t strLen = 0;
        napi_get_value_string_utf8(env, args[0], nullptr, 0, &strLen);
        if (strLen > 0) {
            config.resize(strLen);
            napi_get_value_string_utf8(env, args[0], &config[0], strLen + 1, &strLen);
        }
    }

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = std::move(config);

    napi_value promise;
    napi_create_promise(env, &asyncData->deferred, &promise);

    napi_value resourceName;
    napi_create_string_utf8(env, "OpTestAsync", NAPI_AUTO_LENGTH, &resourceName);
    napi_create_async_work(env, nullptr, resourceName, OpTestExecute, AsyncComplete,
                           asyncData, &asyncData->work);
    napi_queue_async_work(env, asyncData->work);

    return promise;
}

// ========== N-API 模块注册 ==========
EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"prepareCustomOpp", nullptr, PrepareCustomOpp,   nullptr, nullptr, nullptr, napi_default, nullptr},
        {"copyModel",    nullptr, CopyModel,         nullptr, nullptr, nullptr, napi_default, nullptr},
        {"loadModel",    nullptr, LoadModelAsync,     nullptr, nullptr, nullptr, napi_default, nullptr},
        {"generate",     nullptr, GenerateAsync,      nullptr, nullptr, nullptr, napi_default, nullptr},
        {"chat",         nullptr, ChatAsync,          nullptr, nullptr, nullptr, napi_default, nullptr},
        {"chatStream",   nullptr, ChatStreamAsync,    nullptr, nullptr, nullptr, napi_default, nullptr},
        {"reset",        nullptr, Reset,              nullptr, nullptr, nullptr, napi_default, nullptr},
        {"agentPrefill", nullptr, AgentPrefillAsync,  nullptr, nullptr, nullptr, napi_default, nullptr},
        {"agentStep",    nullptr, AgentStepAsync,     nullptr, nullptr, nullptr, napi_default, nullptr},
        {"agentReset",   nullptr, AgentResetAsync,    nullptr, nullptr, nullptr, napi_default, nullptr},
        {"opTest",       nullptr, OpTestAsync,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"omcTest",      nullptr, OmcTestAsync,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cannLlmPluginTest", nullptr, CannLlmPluginTestAsync, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getCannPluginStatus", nullptr, GetCannPluginStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setConvMode",  nullptr, SetConvMode,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setConvQuant", nullptr, SetConvQuant,       nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setInt8XScale",nullptr, SetInt8XScale,      nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setOmSource",  nullptr, SetOmSource,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setOmReleaseBuffer", nullptr, SetOmReleaseBuffer, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setOmMemoryReusePlan", nullptr, SetOmMemoryReusePlan, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setHiaiPrewarm", nullptr, SetHiaiPrewarm, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setCpuPrecision", nullptr, SetCpuPrecision,  nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setCpuMemory",    nullptr, SetCpuMemory,     nullptr, nullptr, nullptr, napi_default, nullptr},
        {"initLogFile",  nullptr, InitLogFile,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getLogs",      nullptr, GetLogs,            nullptr, nullptr, nullptr, napi_default, nullptr},
        {"clearLogs",    nullptr, ClearLogs,          nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    RegisterHarmonyCannPluginForMnn();
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}
EXTERN_C_END

static napi_module mnnModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "entry",
    .nm_priv = nullptr,
    .reserved = {0},
};

extern "C" __attribute__((constructor)) void RegisterModule(void) {
    napi_module_register(&mnnModule);
}
