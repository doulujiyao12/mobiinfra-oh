// Linux host check of the app's actual dlopen route, with lightweight SDK doubles.
#include "pc_npu/Router.hpp"
#include <cassert>
#include <string>

#ifdef TEST_PLUGIN
namespace {
bool reserved = false;
bool loaded = false;
uint64_t reserve(uint32_t) {
    if (reserved) return 0;
    reserved = true;
    return 42;
}
void abandon(uint32_t, uint64_t) { reserved = false; }
int execute(const MobiRequestV1* r) {
    if (r->operation == MOBI_LOAD && r->input.length) return 0;
    if (r->operation == MOBI_LOAD) loaded = true;
    assert(loaded);
    r->result(r->context, "pc", 2);
    reserved = false;
    return 1;
}
int cancel(uint32_t) { return reserved; }
int busy() { return reserved; }
void reset() {}
void unload() { loaded = false; }
const char* restore(const MobiString*, uint32_t) { return "ok"; }
} // namespace
extern "C" const MobiPcApi* mobi_pc_api_v1() {
    static const MobiPcApi api{1, reserve, abandon, execute, cancel, busy, reset, unload, restore};
    return &api;
}
extern "C" void mobi_pc_logs_v1(void* ctx, MobiWrite write) {
    if (write) write(ctx, "diagnosis", 9);
}
#else
static int releases = 0;
int mobi_busy_v1() { return 0; }
int mobi_cancel_v1(uint32_t) { return 0; }
void mobi_abandon_v1(uint32_t, uint64_t) {}
void mobi_unload_v1() { ++releases; }
int mobi_execute_v1(const MobiRequestV1* r) {
    assert(!PcNpu::active().load() || r->operation == MOBI_OP_TEST);
    assert(std::strcmp(r->backend, "pc_npu") != 0 || r->operation == MOBI_OP_TEST);
    r->result(r->context, "phone", 5);
    return 1;
}
int main(int argc, char**) {
    std::string reply;
    MobiRequestV1 r{};
    r.operation = MOBI_LOAD;
    r.context = &reply;
    r.result = [](void* ctx, const char* p, size_t n) { static_cast<std::string*>(ctx)->assign(p, n); };
    for (const auto* backend : {"cpu", "online", "offline", "offline_npu2", "full_npu"}) {
        r.backend = backend;
        assert(PcNpu::execute(nullptr, r) && reply == "phone");
    }
    assert(!dlopen("libmobi_pc_npu.so", RTLD_NOW | RTLD_NOLOAD));
    assert(!PcNpu::logReader().load());
    r.operation = MOBI_PC_SELF_TEST;
    assert(!PcNpu::execute(nullptr, r) && reply.find("PC-NPU model required") != std::string::npos);
    r.operation = MOBI_LOAD;
    r.backend = "pc_npu";
    if (argc > 1) {
        assert(!PcNpu::execute(nullptr, r) && reply.find("unavailable") != std::string::npos);
        assert(releases == 0 && !PcNpu::active().load());
        return 0;
    }
    r.input = {"fail", 4};
    assert(!PcNpu::execute(nullptr, r) && !PcNpu::active().load());
    assert(PcNpu::logReader().load());
    PcNpu::logReader().load()(r.context, r.result);
    assert(reply == "diagnosis");
    r.input = {};
    assert(PcNpu::execute(nullptr, r) && reply == "pc" && releases == 2);
    const auto* pc = PcNpu::active().load();
    assert(pc && pc->version == 1);
    r.operation = MOBI_PC_SELF_TEST;
    r.request_id = pc->reserve(r.operation);
    assert(r.request_id && !pc->reserve(MOBI_CHAT) && pc->busy());
    assert(PcNpu::execute(pc, r) && reply == "pc" && !pc->busy());
    r.operation = MOBI_CHAT;
    r.request_id = pc->reserve(r.operation);
    assert(r.request_id && PcNpu::cancel(MOBI_CHAT) && pc->busy());
    MobiRequestV1 load = r;
    load.operation = MOBI_LOAD;
    load.backend = "online";
    load.request_id = 0;
    assert(!PcNpu::execute(pc, load) && reply.find("busy") != std::string::npos);
    assert(PcNpu::execute(pc, r) && reply == "pc" && !pc->busy());
    r.operation = MOBI_OP_TEST;
    assert(PcNpu::execute(pc, r) && reply == "phone");
    assert(PcNpu::execute(pc, load) && reply == "phone" && !PcNpu::active().load());
    r.operation = MOBI_CHAT;
    assert(!PcNpu::execute(pc, r) && reply.find("changed") != std::string::npos);
    PcNpu::unload();
    assert(releases == 3);
}
#endif
