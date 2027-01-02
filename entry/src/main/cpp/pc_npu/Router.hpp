#pragma once
#include "mobi_pc_npu.h"
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <mutex>

namespace PcNpu {
// Keep the optional log reader even if execute(MOBI_LOAD) fails. Querying
// logs on a phone never opens the PC plugin.
inline std::atomic<decltype(&mobi_pc_logs_v1)>& logReader() {
    static std::atomic<decltype(&mobi_pc_logs_v1)> reader{nullptr};
    return reader;
}
inline std::atomic<const MobiPcApi*>& active() {
    static std::atomic<const MobiPcApi*> api{nullptr};
    return api;
}
inline std::mutex& switchLock() {
    static std::mutex lock;
    return lock;
}

// Only PC-NPU selection loads the plugin. The handle must outlive queued callbacks.
inline const MobiPcApi* plugin() {
    static const MobiPcApi* api = []() -> const MobiPcApi* {
        void* handle = dlopen("libmobi_pc_npu.so", RTLD_NOW | RTLD_LOCAL);
        if (!handle) return nullptr;
        auto entry = reinterpret_cast<decltype(&mobi_pc_api_v1)>(dlsym(handle, "mobi_pc_api_v1"));
        auto* pc = entry ? entry() : nullptr;
        if (pc && pc->version == 1 && pc->reserve && pc->execute && pc->cancel && pc->busy && pc->restore &&
            pc->abandon && pc->reset && pc->unload) {
            logReader().store(reinterpret_cast<decltype(&mobi_pc_logs_v1)>(dlsym(handle, "mobi_pc_logs_v1")));
            return pc;
        }
        dlclose(handle);
        return nullptr;
    }();
    return api;
}
inline void abandon(const MobiPcApi* pc, uint32_t op, uint64_t id) {
    if (pc) pc->abandon(op, id);
    else mobi_abandon_v1(op, id);
}
inline int report(const MobiRequestV1& r, const char* message) {
    r.result(r.context, message, std::strlen(message));
    return 0;
}
inline int execute(const MobiPcApi* queued, const MobiRequestV1& request) {
    if (request.operation == MOBI_LOAD) {
        std::lock_guard<std::mutex> guard(switchLock());
        auto* previous = active().load();
        const bool pcMode = std::strcmp(request.backend, "pc_npu") == 0;
        if (!pcMode && !previous) return mobi_execute_v1(&request);
        if ((previous && previous->busy()) || mobi_busy_v1())
            return report(request, "error: local inference is busy");
        const auto* pc = pcMode ? plugin() : nullptr;
        if (pcMode && !pc) return report(request, "error: PC-NPU runtime unavailable (ARM64 / NNRT required)");
        if (previous) previous->unload();
        else mobi_unload_v1();
        active().store(nullptr);
        if (!pc) return mobi_execute_v1(&request);
        int ok = pc->execute(&request);
        if (ok) active().store(pc);
        return ok;
    }
    if (request.operation == MOBI_PC_SELF_TEST && !queued)
        return report(request, "error: PC-NPU model required for self-test");
    if (request.operation == MOBI_OP_TEST || request.operation == MOBI_OMC_TEST ||
        request.operation == MOBI_CPU_BENCH) return mobi_execute_v1(&request);
    if (queued != active().load()) {
        abandon(queued, request.operation, request.request_id);
        return report(request, "error: inference engine changed before execution");
    }
    return queued ? queued->execute(&request) : mobi_execute_v1(&request);
}
inline int cancel(uint32_t op) {
    auto* pc = active().load();
    return pc ? pc->cancel(op) : mobi_cancel_v1(op);
}
inline void unload() {
    std::lock_guard<std::mutex> guard(switchLock());
    auto* pc = active().exchange(nullptr);
    if (pc) pc->unload();
    else mobi_unload_v1();
}
} // namespace PcNpu
