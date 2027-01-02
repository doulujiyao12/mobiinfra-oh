#include <napi/native_api.h>
#include <hilog/log.h>
#include <rawfile/raw_dir.h>
#include <rawfile/raw_file.h>
#include <rawfile/raw_file_manager.h>
#include "mobi_inference.h"
#include "pc_npu/Router.hpp"
#include "recording/RecordingScreenCapture.h"
#include "recording/RecordingCpu.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {
std::atomic<bool> debugEnabled{false};
// The SDK captures stdout for Runtime Logs after initLogFile. Keep diagnostics
// from the platform adapter visible there as well as in system HiLog.
void logAdapter(LogLevel level, const char *message, const char *value = "") {
    if (!debugEnabled.load()) return;
    OH_LOG_Print(LOG_APP, level, LOG_DOMAIN, "MobiInfra", "[MobiInfra][NativeRuntime] %{public}s%{public}s", message, value);
    std::fprintf(stdout, "%s%s%s\n", level == LOG_ERROR ? "[ERR] " : "", message, value);
}

void collectString(void *context, const char *bytes, size_t length) {
    static_cast<std::string *>(context)->assign(bytes, length);
}
static std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}
static napi_value SetDebugLogging(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool enabled = false;
    if (argc != 1 || napi_get_value_bool(env, args[0], &enabled) != napi_ok) {
        napi_throw_type_error(env, nullptr, "setDebugLogging expects a boolean");
        return nullptr;
    }
    if (!mobi_debug_v1(enabled)) {
        napi_throw_error(env, nullptr, "Cannot open native Debug log file");
        return nullptr;
    }
    debugEnabled.store(enabled);
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}

static napi_value InitLogFile(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char path[1024] = {0};
    size_t len = 0;
    napi_get_value_string_utf8(env, args[0], path, sizeof(path), &len);
    mobi_init_log_v1(path);
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}

static napi_value GetLogs(napi_env env, napi_callback_info) {
    std::string all;
    mobi_logs_v1(&all, collectString);
    napi_value ret;
    napi_create_string_utf8(env, all.c_str(), all.size(), &ret);
    return ret;
}

static napi_value GetPcNpuLogs(napi_env env, napi_callback_info) {
    std::string snapshot;
    if (auto read = PcNpu::logReader().load()) read(&snapshot, collectString);
    napi_value ret;
    napi_create_string_utf8(env, snapshot.c_str(), snapshot.size(), &ret);
    return ret;
}

static napi_value ClearLogs(napi_env env, napi_callback_info) {
    mobi_clear_logs_v1();
    if (auto read = PcNpu::logReader().load()) read(nullptr, nullptr);
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}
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
    // HarmonyOS rawfile 只读，HiAI 自定义 OPP 运行时需要真实文件路径，因此递归拷贝到沙箱。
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


static bool customOppSandboxReady(const std::string& sandboxRoot) {
    const std::string customRoot = joinPath(sandboxRoot, "vendors/customize");
    const std::string libSo = joinPath(customRoot, "lib/libcustom_op.so");
    const std::string kernelSo = joinPath(customRoot, "lib/libascendc_custom_kernels.so");
    const std::string infoJson =
        joinPath(customRoot, "op_impl/ai_core/tbe/config/kirin9030/aic-kirin9030-ops-info.json");
    return pathExistsLocal(libSo) && pathExistsLocal(kernelSo) && pathExistsLocal(infoJson);
}

static napi_value PrepareCustomOpp(napi_env env, napi_callback_info info) {
    // ArkTS 启动时调用：如果 rawfile 里没有 custom_opp，说明当前包不带自定义算子，直接返回 ok。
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
            logAdapter(LOG_INFO, "No custom_opp rawfile resources, skip custom OPP setup");
            OH_ResourceManager_ReleaseNativeResourceManager(mgr);
            napi_value ret;
            napi_create_string_utf8(env, "ok", NAPI_AUTO_LENGTH, &ret);
            return ret;
        }
        OH_ResourceManager_CloseRawDir(probe);
    }

    if (err.empty() && customOppSandboxReady(sandboxRoot)) {
        logAdapter(LOG_INFO, "Reuse existing custom OPP from sandbox: ", sandboxRoot.c_str());
    } else if (err.empty()) {
        if (!copyRawDirRecursive(mgr, "custom_opp", sandboxRoot, err)) {
            logAdapter(LOG_ERROR, "Copy custom OPP rawfile failed: ", err.c_str());
        }
    }
    if (mgr != nullptr) {
        OH_ResourceManager_ReleaseNativeResourceManager(mgr);
    }

    if (err.empty() && !mobi_configure_opp_v1(sandboxRoot.c_str(), &err, collectString)) {
        logAdapter(LOG_ERROR, "Configure custom OPP runtime failed: ", err.c_str());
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

// 每个 token chunk 都通过 TSFN 切回 JS 主线程，用于更新浮窗的流式文本。
static void TokenTsfnCallback(napi_env env, napi_value js_callback, void* /*context*/, void* data) {
    if (!data) {
        return;
    }
    std::string* token = static_cast<std::string*>(data);
    if (!env || !js_callback) {
        delete token;
        return;
    }
    napi_value argv;
    napi_create_string_utf8(env, token->c_str(), token->size(), &argv);
    napi_value undefined;
    napi_get_undefined(env, &undefined);
    napi_call_function(env, undefined, js_callback, 1, &argv, nullptr);
    delete token;
}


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

static bool ReadUtf8String(napi_env env, napi_value value, std::string& output);

struct AsyncData {
    const MobiPcApi* pc = nullptr;
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    napi_threadsafe_function tsfn = nullptr;
    std::string inputStr;
    std::string outputStr;
    std::string npuMode = "cpu";
    uint32_t operation = 0;
    uint64_t requestId = 0;
    int maxNewTokens = 768;
    bool success = false;
};

static void deliverToken(void *context, const char *bytes, size_t length) {
    auto *work = static_cast<AsyncData *>(context);
    auto *chunk = new std::string(bytes, length);
    if (napi_call_threadsafe_function(work->tsfn, chunk, napi_tsfn_blocking) != napi_ok) delete chunk;
}

static void deliverResult(void *context, const char *bytes, size_t length) {
    static_cast<AsyncData *>(context)->outputStr.assign(bytes, length);
}

static void execute(napi_env, void *context) {
    auto *work = static_cast<AsyncData *>(context);
    MobiRequestV1 request{work->operation, {work->inputStr.data(), work->inputStr.size()},
                          work->npuMode.c_str(), work->maxNewTokens, work->requestId, work,
                          work->tsfn ? deliverToken : nullptr, deliverResult, nullptr};
    work->success = PcNpu::execute(work->pc, request) != 0;
}
static void AsyncComplete(napi_env env, napi_status status, void* data) {
    AsyncData* asyncData = static_cast<AsyncData*>(data);

    // token 流已经结束，释放 TSFN；否则 JS 回调引用会被原生侧长期持有。
    if (asyncData->tsfn) {
        napi_release_threadsafe_function(asyncData->tsfn, napi_tsfn_release);
        asyncData->tsfn = nullptr;
    }

    if (status != napi_ok) {
        PcNpu::abandon(asyncData->pc, asyncData->operation, asyncData->requestId);
        asyncData->success = false;
        asyncData->outputStr = "native inference work cancelled";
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


static napi_value queue(napi_env env, AsyncData *work, uint32_t operation, const char *name) {
    work->operation = operation;
    work->pc = PcNpu::active().load();
    if (operation == MOBI_PC_SELF_TEST && !work->pc) {
        delete work;
        napi_throw_error(env, nullptr, "请先加载 PC-NPU 模型");
        return nullptr;
    }
    if (operation == MOBI_CHAT || operation == MOBI_COMPLETE_TEXT || operation == MOBI_PC_SELF_TEST ||
        (work->pc && operation == MOBI_AGENT_STEP)) {
        work->requestId = work->pc ? work->pc->reserve(operation) : mobi_reserve_v1(operation);
        if (!work->requestId) {
            if (work->tsfn) napi_release_threadsafe_function(work->tsfn, napi_tsfn_abort);
            delete work;
            napi_throw_error(env, nullptr, "本地模型正在使用，请稍后重试");
            return nullptr;
        }
    }
    napi_value promise = nullptr, label;
    if (napi_create_promise(env, &work->deferred, &promise) == napi_ok &&
        napi_create_string_utf8(env, name, NAPI_AUTO_LENGTH, &label) == napi_ok &&
        napi_create_async_work(env, nullptr, label, execute, AsyncComplete, work, &work->work) == napi_ok &&
        napi_queue_async_work(env, work->work) == napi_ok) return promise;

    PcNpu::abandon(work->pc, operation, work->requestId);
    if (work->tsfn) napi_release_threadsafe_function(work->tsfn, napi_tsfn_abort);
    if (work->work) napi_delete_async_work(env, work->work);
    if (promise) {
        napi_value message;
        napi_create_string_utf8(env, "无法启动本地推理", NAPI_AUTO_LENGTH, &message);
        napi_reject_deferred(env, work->deferred, message);
    } else {
        napi_throw_error(env, nullptr, "无法创建本地推理任务");
    }
    delete work;
    return promise;
}
static napi_value RunPcNpuSelfTest(napi_env env, napi_callback_info) {
    return queue(env, new AsyncData(), MOBI_PC_SELF_TEST, "RunPcNpuSelfTest");
}

static napi_value CancelPcNpuSelfTest(napi_env env, napi_callback_info) {
    const auto* pc = PcNpu::active().load();
    napi_value result;
    napi_get_boolean(env, pc && pc->cancel(MOBI_PC_SELF_TEST), &result);
    return result;
}

static napi_value LoadModelAsync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    char configPath[1024] = {0};
    size_t len;
    napi_get_value_string_utf8(env, args[0], configPath, sizeof(configPath), &len);

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = configPath;
    if (argc >= 2) {
        napi_valuetype modeType = napi_undefined;
        napi_typeof(env, args[1], &modeType);
        if (modeType == napi_string) {
            char mode[32] = {0};
            size_t modeLength = 0;
            napi_get_value_string_utf8(env, args[1], mode, sizeof(mode), &modeLength);
            asyncData->npuMode = lowerAscii(std::string(mode, modeLength));
        }
    }
    if (asyncData->npuMode != "cpu" && asyncData->npuMode != "online" &&
        asyncData->npuMode != "offline" && asyncData->npuMode != "full_npu" && asyncData->npuMode != "offline_npu2" &&
        asyncData->npuMode != "pc_npu") {
        asyncData->npuMode = "cpu";
    }

    return queue(env, asyncData, MOBI_LOAD, "LoadModel");
}

static AsyncData* promptRequest(napi_env env, size_t argc, const napi_value* args) {
    auto* work = new AsyncData();
    if (PcNpu::active().load()) {
        if (!argc || !ReadUtf8String(env, args[0], work->inputStr)) {
            delete work;
            napi_throw_error(env, nullptr, "Invalid PC-NPU prompt");
            return nullptr;
        }
    } else if (argc) {
        char buffer[4096] = {};
        size_t length = 0;
        napi_get_value_string_utf8(env, args[0], buffer, sizeof(buffer), &length);
        work->inputStr = buffer;
    }
    return work;
}

static napi_value GenerateAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    auto* asyncData = promptRequest(env, argc, args);
    if (!asyncData) return nullptr;

    return queue(env, asyncData, MOBI_GENERATE, "Generate");
}

static napi_value CompleteTextAsync(napi_env env, napi_callback_info info) {
    size_t argc = 3; napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    size_t length = 0; int32_t maximum = 768;
    if (argc < 2 || napi_get_value_string_utf8(env, args[0], nullptr, 0, &length) != napi_ok ||
        length == 0 || length > 131072 || napi_get_value_int32(env, args[1], &maximum) != napi_ok || maximum < 1 || maximum > 2048) {
        napi_throw_error(env, nullptr, "Invalid isolated text request"); return nullptr;
    }
    auto* request = new AsyncData(); request->inputStr.resize(length + 1);
    napi_get_value_string_utf8(env, args[0], &request->inputStr[0], length + 1, &length); request->inputStr.resize(length);
    request->maxNewTokens = maximum;
    if (argc >= 3) {
        napi_valuetype type; napi_typeof(env, args[2], &type);
        if (type == napi_function) {
            napi_value label; napi_create_string_utf8(env, "IsolatedTextToken", NAPI_AUTO_LENGTH, &label);
            napi_create_threadsafe_function(env, args[2], nullptr, label, 0, 1, nullptr, nullptr, nullptr, TokenTsfnCallback, &request->tsfn);
        }
    }
    return queue(env, request, MOBI_COMPLETE_TEXT, "CompleteText");
}

static napi_value ProfileGenerateAsync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    std::string prompt = "hello";
    if (argc >= 1) {
        size_t strLen = 0;
        napi_get_value_string_utf8(env, args[0], nullptr, 0, &strLen);
        if (strLen > 0) {
            prompt.resize(strLen);
            napi_get_value_string_utf8(env, args[0], &prompt[0], strLen + 1, &strLen);
        }
    }
    if (argc >= 2) {
        int32_t topK = 0;
        if (napi_get_value_int32(env, args[1], &topK) == napi_ok && topK > 0) {
            prompt += "|top=" + std::to_string(topK);
        }
    }

    AsyncData* asyncData = new AsyncData();
    asyncData->inputStr = std::move(prompt);
    return queue(env, asyncData, MOBI_PROFILE, "ProfileGenerate");
}

static napi_value ChatAsync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    auto* asyncData = promptRequest(env, argc, args);
    if (!asyncData) return nullptr;

    // Optional 2nd arg: onToken callback for local chat streaming.
    if (argc >= 2) {
        napi_valuetype argType;
        napi_typeof(env, args[1], &argType);
        if (argType == napi_function) {
            napi_value tsfnName;
            napi_create_string_utf8(env, "ChatTokenCb", NAPI_AUTO_LENGTH, &tsfnName);
            napi_create_threadsafe_function(env, args[1], nullptr, tsfnName,
                0, 1, nullptr, nullptr, nullptr, TokenTsfnCallback, &asyncData->tsfn);
        }
    }
    return queue(env, asyncData, MOBI_CHAT, "Chat");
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
    return queue(env, asyncData, MOBI_AGENT_PREFILL, "AgentPrefill");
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

    return queue(env, asyncData, MOBI_AGENT_STEP, "AgentStep");
}

static napi_value AgentResetAsync(napi_env env, napi_callback_info info) {
    AsyncData* asyncData = new AsyncData();
    return queue(env, asyncData, MOBI_AGENT_RESET, "AgentReset");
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
    return queue(env, asyncData, MOBI_OP_TEST, "OpTest");
}

static napi_value CpuCoreBenchAsync(napi_env env, napi_callback_info info) {
    AsyncData* asyncData = new AsyncData();
    return queue(env, asyncData, MOBI_CPU_BENCH, "CpuCoreBench");
}

static napi_value OmcTestAsync(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* d = new AsyncData();
    if (argc >= 1) {
        size_t len = 0;
        napi_get_value_string_utf8(env, args[0], nullptr, 0, &len);
        d->inputStr.resize(len);
        napi_get_value_string_utf8(env, args[0], &d->inputStr[0], len + 1, &len);
    }
    return queue(env, d, MOBI_OMC_TEST, "OmcTest");
}
static napi_value CancelText(napi_env env, napi_callback_info) {
    PcNpu::cancel(MOBI_COMPLETE_TEXT);
    napi_value value; napi_create_string_utf8(env, "cancel requested", NAPI_AUTO_LENGTH, &value); return value;
}
static napi_value CancelChat(napi_env env, napi_callback_info info) {
    (void)info;
    const auto* pc = PcNpu::active().load();
    bool cancelled = pc ? (pc->cancel(MOBI_CHAT) || pc->cancel(MOBI_AGENT_STEP)) : mobi_cancel_v1(MOBI_CHAT);
    const char* result = cancelled ? "cancel requested" : "no active chat";
    napi_value value;
    napi_create_string_utf8(env, result, NAPI_AUTO_LENGTH, &value);
    return value;
}

static napi_value GetOnlineCompileCount(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value value;
    napi_create_uint32(env, mobi_online_compiles_v1(), &value);
    return value;
}

static napi_value IsChatRunning(napi_env env, napi_callback_info info) {
    (void)info;
    // latest id 从 ChatAsync 入队时设置，并在 ChatExecute 的生命周期结束时清零。
    // 使用它而不是 running id，可以覆盖尚在等待 g_mutex 的已入队请求。
    const auto* pc = PcNpu::active().load();
    bool active = pc ? pc->busy() != 0 : mobi_busy_v1() != 0;
    napi_value value;
    napi_get_boolean(env, active, &value);
    return value;
}

static napi_value ChatHistoryResult(napi_env env, const char* result) {
    napi_value value;
    napi_create_string_utf8(env, result, NAPI_AUTO_LENGTH, &value);
    return value;
}

static bool ReadUtf8String(napi_env env, napi_value value, std::string& output) {
    napi_valuetype valueType;
    if (napi_typeof(env, value, &valueType) != napi_ok || valueType != napi_string) {
        return false;
    }
    size_t length = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &length) != napi_ok) {
        return false;
    }
    std::vector<char> buffer(length + 1, '\0');
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, value, buffer.data(), buffer.size(), &copied) != napi_ok) {
        return false;
    }
    output.assign(buffer.data(), copied);
    return true;
}

// Restore persisted local chat context without silently regenerating every
// historical turn. The array alternates user and assistant content.
static napi_value RestoreChatHistory(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 1) {
        return ChatHistoryResult(env, "error: chat history array is required");
    }

    bool isArray = false;
    if (napi_is_array(env, args[0], &isArray) != napi_ok || !isArray) {
        return ChatHistoryResult(env, "error: chat history must be an array");
    }
    uint32_t length = 0;
    if (napi_get_array_length(env, args[0], &length) != napi_ok || length % 2 != 0) {
        return ChatHistoryResult(env, "error: chat history must contain complete user-assistant pairs");
    }

    std::vector<std::string> contents;
    contents.reserve(length);
    for (uint32_t i = 0; i < length; ++i) {
        napi_value element;
        std::string content;
        if (napi_get_element(env, args[0], i, &element) != napi_ok ||
            !ReadUtf8String(env, element, content) || content.empty()) {
            return ChatHistoryResult(env, "error: chat history contains invalid content");
        }
        contents.push_back(std::move(content));
    }
    std::vector<MobiString> messages;
    messages.reserve(contents.size());
    for (const auto &text : contents) messages.push_back({text.data(), text.size()});
    const auto* pc = PcNpu::active().load();
    return ChatHistoryResult(env, pc ? pc->restore(messages.data(), length) : mobi_restore_v1(messages.data(), length));
}
static napi_value Reset(napi_env env, napi_callback_info info) {
    if (const auto* pc = PcNpu::active().load()) pc->reset();
    else mobi_reset_v1();
    napi_value result;
    napi_create_string_utf8(env, "ok", NAPI_AUTO_LENGTH, &result);
    return result;
}

static napi_value UnloadModel(napi_env env, napi_callback_info info) {
    PcNpu::unload();
    napi_value result;
    napi_create_string_utf8(env, "ok", NAPI_AUTO_LENGTH, &result);
    return result;
}
static napi_value SetCpuPrecision(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char mode[32] = {0}; size_t len = 0;
    if (argc >= 1) napi_get_value_string_utf8(env, args[0], mode, sizeof(mode), &len);
    mobi_set_cpu_precision_v1(mode);
    napi_value ret; napi_create_string_utf8(env, "ok", 2, &ret); return ret;
}

static napi_value SetCpuMemory(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char mode[32] = {0}; size_t len = 0;
    if (argc >= 1) napi_get_value_string_utf8(env, args[0], mode, sizeof(mode), &len);
    mobi_set_cpu_memory_v1(mode);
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
        logAdapter(LOG_INFO, "HIAI_CONV_MODE unset (auto)");
    } else {
        setenv("HIAI_CONV_MODE", mode, 1);
        logAdapter(LOG_INFO, "HIAI_CONV_MODE=", mode);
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
        logAdapter(LOG_INFO, "HIAI_CONV_QUANT unset (auto: weight-only int8)");
    } else {
        setenv("HIAI_CONV_QUANT", mode, 1);
        logAdapter(LOG_INFO, "HIAI_CONV_QUANT=", mode);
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
        logAdapter(LOG_INFO, "HIAI_INT8_X_SCALE=", buf);
    } else {
        unsetenv("HIAI_INT8_X_SCALE");
        logAdapter(LOG_INFO, "HIAI_INT8_X_SCALE unset (default 1/127)");
    }
    napi_value ret;
    napi_create_string_utf8(env, "ok", 2, &ret);
    return ret;
}
} // namespace

// ========== N-API 模块注册 ==========
EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    if (mobi_abi_version() != MOBI_ABI_VERSION) {
        napi_throw_error(env, nullptr, "Incompatible MobiInfer SDK ABI");
        return nullptr;
    }
    // The standalone MNN library enables diagnostic output by default.
    mobi_debug_v1(debugEnabled.load());
    napi_property_descriptor desc[] = {
        {"prepareCustomOpp", nullptr, PrepareCustomOpp,   nullptr, nullptr, nullptr, napi_default, nullptr},
        {"copyModel",    nullptr, CopyModel,         nullptr, nullptr, nullptr, napi_default, nullptr},
        {"loadModel",    nullptr, LoadModelAsync,     nullptr, nullptr, nullptr, napi_default, nullptr},
        {"generate",     nullptr, GenerateAsync,      nullptr, nullptr, nullptr, napi_default, nullptr},
        {"completeText", nullptr, CompleteTextAsync, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancelText", nullptr, CancelText, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"profileGenerate", nullptr, ProfileGenerateAsync, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"chat",         nullptr, ChatAsync,          nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancelChat",   nullptr, CancelChat,         nullptr, nullptr, nullptr, napi_default, nullptr},
        {"isChatRunning", nullptr, IsChatRunning,      nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getOnlineCompileCount", nullptr, GetOnlineCompileCount, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"restoreChatHistory", nullptr, RestoreChatHistory, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"reset",        nullptr, Reset,              nullptr, nullptr, nullptr, napi_default, nullptr},
        {"unloadModel",  nullptr, UnloadModel,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"agentPrefill", nullptr, AgentPrefillAsync,  nullptr, nullptr, nullptr, napi_default, nullptr},
        {"agentStep",    nullptr, AgentStepAsync,     nullptr, nullptr, nullptr, napi_default, nullptr},
        {"agentReset",   nullptr, AgentResetAsync,    nullptr, nullptr, nullptr, napi_default, nullptr},
        {"opTest",       nullptr, OpTestAsync,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cpuCoreBench", nullptr, CpuCoreBenchAsync,   nullptr, nullptr, nullptr, napi_default, nullptr},
        {"omcTest",      nullptr, OmcTestAsync,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setConvMode",  nullptr, SetConvMode,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setConvQuant", nullptr, SetConvQuant,       nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setInt8XScale",nullptr, SetInt8XScale,      nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setCpuPrecision", nullptr, SetCpuPrecision,  nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setCpuMemory",    nullptr, SetCpuMemory,     nullptr, nullptr, nullptr, napi_default, nullptr},
        {"initLogFile",  nullptr, InitLogFile,        nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setDebugLogging", nullptr, SetDebugLogging, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getLogs",      nullptr, GetLogs,            nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getPcNpuLogs", nullptr, GetPcNpuLogs,       nullptr, nullptr, nullptr, napi_default, nullptr},
        {"runPcNpuSelfTest", nullptr, RunPcNpuSelfTest, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancelPcNpuSelfTest", nullptr, CancelPcNpuSelfTest, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"clearLogs",    nullptr, ClearLogs,          nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    RegisterRecordingScreenCapture(env, exports);
    RegisterRecordingCpu(env, exports);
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
