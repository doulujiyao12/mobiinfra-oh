#pragma once
#include "mobi_inference.h"

// Reserved on the PC plugin only. Never forward to the phone SDK.
constexpr uint32_t MOBI_PC_SELF_TEST = 0x58393001;

// A versioned table keeps the existing phone SDK ABI and symbols untouched.
struct MobiPcApi {
    uint32_t version;
    uint64_t (*reserve)(uint32_t operation);
    void (*abandon)(uint32_t operation, uint64_t request);
    int (*execute)(const MobiRequestV1*);
    int (*cancel)(uint32_t operation);
    int (*busy)();
    void (*reset)();
    void (*unload)();
    const char* (*restore)(const MobiString*, uint32_t count);
};
extern "C" MOBI_API const MobiPcApi* mobi_pc_api_v1();
// Optional PC-only diagnostics. A null writer clears the in-memory snapshot.
extern "C" MOBI_API void mobi_pc_logs_v1(void* context, MobiWrite write);
