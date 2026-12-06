#define NOMINMAX
#include "chast/control_cleanup_producer_exit.h"
#include <windows.h>
#include <winternl.h>

namespace chast {
namespace {
struct ClientId { HANDLE process, thread; };
using OpenNativeProcess = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ClientId*);
uint64_t time(FILETIME value) { return uint64_t(value.dwHighDateTime) << 32 | value.dwLowDateTime; }
void number(std::vector<uint8_t>& bytes, uint64_t value, unsigned width = 8) {
    for (unsigned n = 0; n < width; ++n) bytes.push_back(static_cast<uint8_t>(value >> (8 * n)));
}
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
struct Handle { HANDLE value = nullptr; ~Handle() { if (value) CloseHandle(value); } };
}
struct ControlCleanupProducerExit::Impl {
    ControlCleanupContext original, observer;
    Outcome outcome{};
    uint32_t status = 0, wait = WAIT_FAILED;
    uint64_t queried_created = 0, queried_exited = 0;
    std::vector<uint8_t> proof;
    Handle process;
};
ControlCleanupProducerExit::ControlCleanupProducerExit(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}
std::shared_ptr<const ControlCleanupProducerExit> ControlCleanupProducerExit::observe(const ControlCleanupContext& original, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* message) -> std::shared_ptr<const ControlCleanupProducerExit> { fail(error, message); return {}; };
    if (!original.process_id || !original.process_created || original.store.owner_sid.empty()) return reject("original producer lacks its exact process creation identity");
    auto p = std::make_shared<Impl>(); p->original = original;
    if (!capture_control_cleanup_process(p->observer, error)) return {};
    HANDLE token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) { CloseHandle(token); return reject("producer exit observation requires the original process identity"); }
    if (GetLastError() != ERROR_NO_TOKEN) return reject("producer exit observer thread identity cannot be queried");
    if (p->observer.store.owner_sid != original.store.owner_sid) return reject("producer exit observation belongs to a different process owner SID");
    if (p->observer.process_id == original.process_id && p->observer.process_created == original.process_created)
        return reject("the exact original producer is still this live process");
    const auto open = reinterpret_cast<OpenNativeProcess>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenProcess"));
    if (!open) return reject("native producer identity lookup is unavailable");
    OBJECT_ATTRIBUTES attributes{}; attributes.Length = sizeof(attributes);
    ClientId id{reinterpret_cast<HANDLE>(static_cast<uintptr_t>(original.process_id)), nullptr};
    const auto status = open(&p->process.value, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, &attributes, &id);
    p->status = static_cast<uint32_t>(status);
    if (p->status == 0xc000000bu && !p->process.value) p->outcome = Outcome::Absent;
    else {
        if (status < 0 || !p->process.value || p->status == 0x103) return reject("original producer lookup was denied or failed; preserve recovery evidence");
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(p->process.value, &created, &exited, &kernel, &user)) return reject("original producer creation time cannot be queried");
        p->queried_created = time(created); p->queried_exited = time(exited);
        if (!p->queried_created) return reject("queried producer has no process creation identity");
        if (p->queried_created != original.process_created) p->outcome = Outcome::PidReused;
        else {
            p->wait = WaitForSingleObject(p->process.value, 0);
            if (p->wait != WAIT_OBJECT_0) return reject("the exact original producer has not been observed terminated");
            if (!p->queried_exited) {
                if (!GetProcessTimes(p->process.value, &created, &exited, &kernel, &user) || time(created) != original.process_created || !time(exited))
                    return reject("terminated producer timing evidence cannot be confirmed");
                p->queried_exited = time(exited);
            }
            p->outcome = Outcome::Exited;
        }
    }
    p->proof = {'C','P','E','1'}; number(p->proof, static_cast<uint8_t>(p->outcome), 1);
    number(p->proof, original.process_id, 4); number(p->proof, original.process_created); number(p->proof, original.os_session_id, 4);
    number(p->proof, p->status, 4); number(p->proof, p->queried_created); number(p->proof, p->queried_exited); number(p->proof, p->wait, 4);
    number(p->proof, p->observer.process_id, 4); number(p->proof, p->observer.process_created); number(p->proof, p->observer.os_session_id, 4);
    return std::shared_ptr<const ControlCleanupProducerExit>(new const ControlCleanupProducerExit(std::move(p)));
}
bool ControlCleanupProducerExit::matches(const ControlCleanupContext& original) const {
    ControlCleanupContext actual; std::string error;
    return original == impl_->original && capture_control_cleanup_process(actual, &error) &&
        actual.process_id == impl_->observer.process_id && actual.process_created == impl_->observer.process_created &&
        actual.os_session_id == impl_->observer.os_session_id && actual.store.owner_sid == impl_->observer.store.owner_sid;
}
const ControlCleanupContext& ControlCleanupProducerExit::original() const { return impl_->original; }
const ControlCleanupContext& ControlCleanupProducerExit::observer() const { return impl_->observer; }
ControlCleanupProducerExit::Outcome ControlCleanupProducerExit::outcome() const { return impl_->outcome; }
const std::vector<uint8_t>& ControlCleanupProducerExit::evidence() const { return impl_->proof; }
} // namespace chast
