#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devguid.h>
#include <devpkey.h>
#include "win/virtual_display_probe.h"
#include "win/display_change_lease.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {
int fault = 0, opened = 0, closed = 0, property_reads = 0, checks = 0;
bool registered = true, ours = true, monitors_present = true, service_missing = false, competing = false;
int ccd_fault = 0, ccd_queries = 0;
int stopped_fault = 0;
bool mixed_runtime = false;
unsigned runtime_queries = 0;
std::vector<UINT> ccd_nodes = {100, 101};
void require(bool condition, const char* text) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", text);
    if (!condition) throw std::runtime_error(text);
    ++checks;
}
HDEVINFO WINAPI get_devices(const GUID* guid, PCWSTR, HWND, DWORD) {
    const bool monitor = *guid == GUID_DEVCLASS_MONITOR;
    if ((fault == 2 && !monitor) || (fault == 11 && monitor)) { SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
    ++opened; return reinterpret_cast<HDEVINFO>(monitor ? 2 : 1);
}
BOOL WINAPI destroy_devices(HDEVINFO) { ++closed; return TRUE; }
BOOL WINAPI enum_device(HDEVINFO set, DWORD index, SP_DEVINFO_DATA* device) {
    const bool monitor = set == reinterpret_cast<HDEVINFO>(2);
    if ((fault == 3 && !monitor && index == 1) || (fault == 12 && monitor && index == 1)) {
        SetLastError(ERROR_ACCESS_DENIED); return FALSE;
    }
    const DWORD count = monitor ? monitors_present ? fault == 17 ? 6 : 3 : 0 : 2;
    if (index >= count) { SetLastError(ERROR_NO_MORE_ITEMS); return FALSE; }
    device->DevInst = monitor ? 100 + index : 1 + index;
    return TRUE;
}
std::wstring instance(DEVINST node) {
    if (fault == 28 && node == 2) return L"ROOT\\USBMMIDD\\0000";
    if (node == 1) return ours ? L"ROOT\\USBMMIDD\\0000" : L"PCI\\GPU0";
    if (node == 2) return L"PCI\\GPU1";
    if (node == 50) return L"INTERMEDIATE\\BRIDGE";
    if (fault == 18 && node >= 100) return L"MONITOR\\DUPLICATE";
    return L"MONITOR\\" + std::to_wstring(node);
}
BOOL WINAPI get_instance(HDEVINFO, SP_DEVINFO_DATA* device, PWSTR buffer, DWORD capacity, PDWORD used) {
    if ((fault == 4 && device->DevInst == 1) || (fault == 13 && device->DevInst == 101)) {
        SetLastError(ERROR_NO_SUCH_DEVINST); return FALSE;
    }
    const auto value = instance(device->DevInst);
    *used = static_cast<DWORD>(value.size() + 1);
    if (capacity < *used) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    std::copy(value.c_str(), value.c_str() + *used, buffer); return TRUE;
}
LONG WINAPI ccd_sizes(UINT flags, UINT* paths, UINT* modes) {
    if (ccd_fault == 1 || flags != QDC_ONLY_ACTIVE_PATHS) return ERROR_ACCESS_DENIED;
    *paths = ccd_fault == 4 ? 5000 : static_cast<UINT>(ccd_nodes.size()); *modes = 0; return ERROR_SUCCESS;
}
LONG WINAPI ccd_query(UINT, UINT* paths, DISPLAYCONFIG_PATH_INFO* path, UINT*, DISPLAYCONFIG_MODE_INFO*, DISPLAYCONFIG_TOPOLOGY_ID*) {
    ++ccd_queries;
    if (ccd_fault == 2) return ERROR_ACCESS_DENIED;
    if (ccd_fault == 3 || (ccd_fault == 16 && ccd_queries == 1)) return ERROR_INSUFFICIENT_BUFFER;
    if (ccd_fault == 17) { ++*paths; return ERROR_SUCCESS; }
    for (size_t i = 0; i < ccd_nodes.size(); ++i) {
        path[i] = {}; path[i].targetInfo.id = ccd_nodes[i];
        path[i].targetInfo.targetAvailable = ccd_fault == 6 ? FALSE : TRUE;
        path[i].flags = ccd_fault == 7 ? 0 : DISPLAYCONFIG_PATH_ACTIVE;
    }
    return ERROR_SUCCESS;
}
LONG WINAPI ccd_device(DISPLAYCONFIG_DEVICE_INFO_HEADER* header) {
    if (ccd_fault == 5) return ERROR_ACCESS_DENIED;
    if (header->type == DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME) {
        auto* name = reinterpret_cast<DISPLAYCONFIG_ADAPTER_NAME*>(header);
        if (ccd_fault == 8) name->adapterDevicePath[0] = L'\0';
        else if (ccd_fault == 9) std::fill(std::begin(name->adapterDevicePath), std::end(name->adapterDevicePath), L'x');
        else wcscpy_s(name->adapterDevicePath, L"memory-adapter-1");
        return ERROR_SUCCESS;
    }
    auto* name = reinterpret_cast<DISPLAYCONFIG_TARGET_DEVICE_NAME*>(header);
    if (ccd_fault == 8) name->monitorDevicePath[0] = L'\0';
    else if (ccd_fault == 9) std::fill(std::begin(name->monitorDevicePath), std::end(name->monitorDevicePath), L'x');
    else wcscpy_s(name->monitorDevicePath, (L"memory-interface-" + std::to_wstring(header->id)).c_str());
    return ERROR_SUCCESS;
}
HDEVINFO WINAPI ccd_create(const GUID*, HWND) {
    if (ccd_fault == 10) return INVALID_HANDLE_VALUE;
    ++opened; return reinterpret_cast<HDEVINFO>(3);
}
BOOL WINAPI ccd_open(HDEVINFO, PCWSTR name, DWORD, SP_DEVICE_INTERFACE_DATA* iface) {
    if (ccd_fault == 11) return FALSE;
    const std::wstring path = name;
    iface->Reserved = path.starts_with(L"memory-adapter-") ? 1 : std::stoul(path.substr(17)); return TRUE;
}
BOOL WINAPI ccd_detail(HDEVINFO, SP_DEVICE_INTERFACE_DATA* iface, PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail,
                      DWORD, PDWORD bytes, SP_DEVINFO_DATA* device) {
    if (!detail) {
        if (bytes) *bytes = ccd_fault == 13 ? 100000 : sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + 100;
        SetLastError(ccd_fault == 12 ? ERROR_ACCESS_DENIED : ERROR_INSUFFICIENT_BUFFER); return FALSE;
    }
    if (ccd_fault == 14) return FALSE;
    device->DevInst = static_cast<DEVINST>(iface->Reserved);
    device->ClassGuid = ccd_fault == 18 ? GUID_DEVCLASS_SYSTEM : device->DevInst >= 100 ? GUID_DEVCLASS_MONITOR : GUID_DEVCLASS_DISPLAY;
    return TRUE;
}
BOOL WINAPI get_property(HDEVINFO, SP_DEVINFO_DATA* device, const DEVPROPKEY* key, DEVPROPTYPE* type,
                        PBYTE buffer, DWORD capacity, PDWORD bytes, DWORD) {
    const bool service = *key == DEVPKEY_Device_Service;
    if (device->DevInst == 1 && ((service_missing && service) || fault == 19)) {
        SetLastError(ERROR_NOT_FOUND); return FALSE;
    }
    if (device->DevInst == 1 && (fault == 5 || fault == 21)) {
        SetLastError(fault == 5 ? ERROR_ACCESS_DENIED : ERROR_INVALID_DATA); return FALSE;
    }
    std::wstring value = device->DevInst == 1 && ours ? L"USBMMIDD" : competing ? L"MttVDD" : L"display_gpu";
    if (fault == 29 && device->DevInst == 1) value = L"other_usbmmidd";
    if (!service) value = L"ROOT\\" + value;
    std::vector<wchar_t> data(value.begin(), value.end()); data.push_back(L'\0');
    if (!service) data.push_back(L'\0');
    *type = service ? DEVPROP_TYPE_STRING : DEVPROP_TYPE_STRING_LIST;
    *bytes = static_cast<DWORD>(data.size() * sizeof(wchar_t));
    const bool inject = device->DevInst == 1;
    if (inject && fault == 6) *type = DEVPROP_TYPE_UINT32;
    if (inject && fault == 7) --*bytes;
    if (!buffer || capacity < *bytes) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    ++property_reads;
    if (inject && (fault == 10 || fault == 20 || (fault == 25 && property_reads == 1))) {
        SetLastError(fault == 10 ? ERROR_ACCESS_DENIED : ERROR_INSUFFICIENT_BUFFER); return FALSE;
    }
    if (inject && fault == 8) data.back() = L'x';
    if (inject && fault == 22 && !service) data[data.size() - 2] = L'x';
    if (inject && fault == 23 && service) data[1] = L'\0';
    if (inject && fault == 24 && !service) data[1] = L'\0';
    std::memcpy(buffer, data.data(), std::min(capacity, *bytes));
    if (inject && fault == 9) *bytes = capacity + 2;
    if (inject && fault == 26) *type = DEVPROP_TYPE_UINT32;
    return TRUE;
}
LSTATUS WINAPI open_key(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY key) {
    if (fault == 1) return ERROR_ACCESS_DENIED;
    if (!registered) return ERROR_FILE_NOT_FOUND;
    *key = reinterpret_cast<HKEY>(1); return ERROR_SUCCESS;
}
LSTATUS WINAPI close_key(HKEY) { return ERROR_SUCCESS; }
CONFIGRET WINAPI get_parent(PDEVINST parent, DEVINST node, ULONG) {
    if (fault == 14 && node == 101) return CR_NO_SUCH_DEVNODE;
    if (fault == 16 && node == 101) { *parent = 101; return CR_SUCCESS; }
    *parent = node == 101 ? 50 : node == 102 && fault != 17 ? 2 : 1; return CR_SUCCESS;
}
CONFIGRET WINAPI get_id(DEVINST node, PWSTR buffer, ULONG capacity, ULONG) {
    if (fault == 15 && node == 50) return CR_NO_SUCH_DEVNODE;
    if (fault == 27 && node == 50) { std::fill(buffer, buffer + capacity, L'x'); return CR_SUCCESS; }
    const auto value = instance(node);
    if (value.size() + 1 > capacity) return CR_BUFFER_SMALL;
    std::copy(value.c_str(), value.c_str() + value.size() + 1, buffer); return CR_SUCCESS;
}
CONFIGRET WINAPI locate_node(PDEVINST node, DEVINSTID_W id, ULONG flags) {
    if (stopped_fault == 1 || ccd_fault == 19 || !id || flags != CM_LOCATE_DEVNODE_NORMAL) return CR_NO_SUCH_DEVNODE;
    const std::wstring value = id;
    *node = value.starts_with(L"monitor\\") ? std::stoul(value.substr(8)) : value == L"root\\usbmmidd\\0001" ? 2 : 1;
    if (ccd_fault == 20) ++*node;
    return CR_SUCCESS;
}
CONFIGRET WINAPI node_status(PULONG status, PULONG problem, DEVINST node, ULONG) {
    ++runtime_queries;
    if (stopped_fault == 2 || (stopped_fault == 4 && node == 2)) return CR_FAILURE;
    *status = mixed_runtime ? (node == 1 ? DN_STARTED : 0) : stopped_fault == 3 ? DN_STARTED : 0;
    if (stopped_fault == 5 && node == 2) *status |= DN_HAS_PROBLEM;
    *problem = stopped_fault == 5 ? 22 : 0; return CR_SUCCESS;
}
}
#define SetupDiGetClassDevsW ::get_devices
#define SetupDiDestroyDeviceInfoList ::destroy_devices
#define SetupDiEnumDeviceInfo ::enum_device
#define SetupDiGetDeviceInstanceIdW ::get_instance
#define SetupDiGetDevicePropertyW ::get_property
#define RegOpenKeyExW ::open_key
#define RegCloseKey ::close_key
#define CM_Get_Parent ::get_parent
#define CM_Get_Device_IDW ::get_id
#define CM_Locate_DevNodeW ::locate_node
#define CM_Get_DevNode_Status ::node_status
#define CHAST_VDISPLAY_PROBE_TEST_API
#define GetDisplayConfigBufferSizes ::ccd_sizes
#define QueryDisplayConfig ::ccd_query
#define DisplayConfigGetDeviceInfo ::ccd_device
#define SetupDiCreateDeviceInfoList ::ccd_create
#define SetupDiOpenDeviceInterfaceW ::ccd_open
#define SetupDiGetDeviceInterfaceDetailW ::ccd_detail
#include "../src/win/virtual_display_probe.cc"
#undef GetDisplayConfigBufferSizes
#undef QueryDisplayConfig
#undef DisplayConfigGetDeviceInfo
#undef SetupDiCreateDeviceInfoList
#undef SetupDiOpenDeviceInterfaceW
#undef SetupDiGetDeviceInterfaceDetailW
#undef CHAST_VDISPLAY_PROBE_TEST_API
#undef SetupDiGetClassDevsW
#undef SetupDiDestroyDeviceInfoList
#undef SetupDiEnumDeviceInfo
#undef SetupDiGetDeviceInstanceIdW
#undef SetupDiGetDevicePropertyW
#undef RegOpenKeyExW
#undef RegCloseKey
#undef CM_Get_Parent
#undef CM_Get_Device_IDW
#undef CM_Locate_DevNodeW
#undef CM_Get_DevNode_Status

namespace {
void reset() {
    fault = opened = closed = property_reads = 0;
    ccd_fault = ccd_queries = 0; ccd_nodes = {100, 101};
    registered = ours = monitors_present = true; service_missing = competing = false;
}
void target_tests() {
    reset(); std::string error;
    DISPLAYCONFIG_PATH_INFO target{};
    target.flags = DISPLAYCONFIG_PATH_ACTIVE;
    target.targetInfo.targetAvailable = TRUE; target.targetInfo.id = 100;
    std::wstring interface_path, instance_path;
    require(chast::read_display_target_identity(target, interface_path, instance_path, &error) &&
        interface_path == L"memory-interface-100" && instance_path == L"monitor\\100",
        "uninstall target mapping preserves the exact interface and resolved PnP identity");
    target.flags = 0;
    require(!chast::read_display_target_identity(target, interface_path, instance_path, &error) &&
        chast::read_available_display_target_identity(target, interface_path, instance_path, &error) && instance_path == L"monitor\\100",
        "available target mapping handles inactive exact routes while the active-target API still rejects them");
    std::wstring adapter;
    require(chast::read_display_adapter_instance({9, 0}, adapter, &error) && adapter == L"root\\usbmmidd\\0000",
        "CCD adapter interface resolves to its exact present display-class PnP instance");
    for (int failure : {5, 8, 9, 10, 11, 12, 13, 14, 18, 19, 20}) {
        reset(); ccd_fault = failure;
        interface_path = instance_path = adapter = L"stale";
        require(!chast::read_available_display_target_identity(target, interface_path, instance_path, &error) &&
            !chast::read_display_adapter_instance({9, 0}, adapter, &error) && interface_path.empty() && instance_path.empty() &&
            adapter.empty() && opened == closed, "unavailable, replaced or malformed target/adapter identities fail without stale results or device-set leaks");
    }
    reset(); target.targetInfo.targetAvailable = FALSE;
    require(!chast::read_available_display_target_identity(target, interface_path, instance_path, &error), "unavailable targets are never restored from cached identities");
    target.targetInfo.targetAvailable = TRUE; target.flags = DISPLAYCONFIG_PATH_ACTIVE;
    for (int failure : {5, 8, 9, 10, 11, 12, 13, 14}) {
        reset(); ccd_fault = failure;
        interface_path = L"stale-interface"; instance_path = L"stale-instance";
        require(!chast::read_display_target_identity(target, interface_path, instance_path, &error) &&
            interface_path.empty() && instance_path.empty() && opened == closed,
            "failed uninstall target mapping clears stale outputs and releases every device set");
    }
    reset();
    const std::vector<std::wstring> wanted = {L"monitor\\100", L"monitor\\101"};
    require(chast::virtual_display_instances_active(wanted, &error), "CCD targets resolve to the exact PnP monitor instances");
    require(opened == closed, "active target resolution releases its device set");
    ccd_nodes = {100};
    require(!chast::virtual_display_instances_active(wanted, &error), "one missing active target keeps growth pending");
    ccd_nodes = {100, 100};
    require(!chast::virtual_display_instances_active(wanted, &error), "duplicate CCD paths cannot impersonate a second monitor");
    reset(); ccd_fault = 16;
    require(chast::virtual_display_instances_active(wanted, &error) && ccd_queries == 2,
            "temporary CCD size changes retry the entire target observation");
    for (int failure : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 17}) {
        reset(); ccd_fault = failure; error.clear();
        require(!chast::virtual_display_instances_active(wanted, &error) && !error.empty(),
                "failed or malformed CCD identity observation never settles delayed growth");
        require(opened == closed, "failed target observation releases its device set");
    }
    reset(); fault = 13;
    require(!chast::virtual_display_instances_active(wanted, &error), "PnP identity disappearing during CCD resolution remains pending");
    reset(); ccd_nodes.clear();
    require(!chast::virtual_display_instances_active(wanted, &error), "a complete empty active topology is not a completed growth effect");
    reset(); ccd_nodes = {101};
    require(chast::virtual_display_instances_inactive({L"monitor\\100"}, &error),
            "a removed PnP identity is confirmed only after its CCD target disappears");
    ccd_nodes = {100, 101};
    require(!chast::virtual_display_instances_inactive({L"monitor\\100"}, &error),
            "a still-active removed identity keeps the transaction pending");
    reset(); ccd_fault = 2;
    require(!chast::virtual_display_instances_inactive({L"monitor\\100"}, &error),
            "an unreadable active topology cannot prove a removed target is inactive");
}
void scan_tests() {
    reset(); auto probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && probe.adapter_present && probe.service_registered && probe.active_monitors == 2 &&
            probe.adapter_instances == std::vector<std::wstring>{L"root\\usbmmidd\\0000"} &&
            probe.monitor_instances == std::vector<std::wstring>{L"monitor\\100", L"monitor\\101"},
            "complete scan resolves nested monitor ancestry and publishes normalized exact identities");
    require(opened == closed, "successful scan releases all device sets");
    reset(); monitors_present = false; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && probe.adapter_present && probe.active_monitors == 0 && probe.monitor_instances.empty(),
            "a complete empty monitor enumeration proves zero outputs");
    reset(); registered = ours = false; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && !probe.adapter_present && !probe.service_registered && probe.active_monitors == 0,
            "missing service and absent adapter are distinct from read errors");
    reset(); ours = false; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && probe.service_registered && !probe.adapter_present,
            "registered service without an active adapter remains observable");
    reset(); service_missing = true; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && probe.active_monitors == 2, "optional missing service property can use complete hardware identity");
    reset(); competing = true; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && !probe.conflicting_driver.empty() && !chast::usable_virtual_display_probe(probe, nullptr),
            "another identified display provider cannot authorize mutations");
    reset(); fault = 24; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && probe.active_monitors == 2, "multiple nonempty hardware identity strings remain valid");
    reset(); fault = 25; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && probe.active_monitors == 2, "a changing property size is retried within a fixed bound");
    reset(); fault = 29; probe = chast::scan_virtual_display_devices();
    require(probe.scan_error.empty() && !probe.adapter_present && !probe.active_monitors,
            "substring lookalikes never acquire usbmmidd monitor ownership");
    for (int code : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 26, 27, 28}) {
        reset(); fault = code; probe = chast::scan_virtual_display_devices();
        if (probe.scan_error.empty()) std::printf("fault not rejected: %d\n", code);
        require(!probe.scan_error.empty() && !probe.adapter_present && !probe.service_registered &&
                probe.active_monitors == 0 && probe.adapter_instances.empty() && probe.monitor_instances.empty(),
                "incomplete scan discards partial facts and cannot claim zero-output completion");
        require(!chast::usable_virtual_display_probe(probe, nullptr) &&
                chast::classify_virtual_display_probe(probe).state == chast::VirtualDisplayState::Error,
                "scan failure blocks mutations and is visible in provider status");
        require(opened == closed, "failed scan releases all acquired device sets");
    }
}
void wait_tests() {
    chast::VirtualDisplayProbe incomplete, zero, added;
    incomplete.platform_supported = zero.platform_supported = added.platform_supported = true;
    incomplete.scan_error = "monitor enumeration interrupted";
    zero.adapter_present = added.adapter_present = true; added.active_monitors = 1;
    added.monitor_instances = {L"monitor\\new"};
    uint64_t time = 0; unsigned reads = 0, predicates = 0;
    std::string error; chast::VirtualDisplayProbe accepted;
    const auto now = [&] { return time; }; const auto pause = [&] { time += 250; };
    require(chast::wait_for_virtual_display_probe([&](const auto& p) { ++predicates; return p.active_monitors == 0; },
        500, &error, &accepted, [&] { return ++reads == 1 ? incomplete : zero; }, now, pause) &&
        reads == 2 && predicates == 1 && accepted.scan_error.empty(), "transient scan failure cannot complete a remove-to-zero wait");
    time = reads = predicates = 0; accepted = added;
    require(!chast::wait_for_virtual_display_probe([&](const auto&) { ++predicates; return true; },
        500, &error, &accepted, [&] { ++reads; return incomplete; }, now, pause) &&
        reads == 3 && predicates == 0 && accepted.monitor_instances == added.monitor_instances &&
        error.find(incomplete.scan_error) != std::string::npos, "persistent scan errors time out with a cause and never publish partial observations");
    time = reads = 0;
    require(chast::wait_for_virtual_display_probe([](const auto& p) { return p.active_monitors == 1; },
        500, &error, &accepted, [&] { return ++reads == 1 ? added : incomplete; }, now, pause) &&
        reads == 1 && accepted.monitor_instances == added.monitor_instances && error.empty(),
        "successful wait returns its exact accepted observation without an unchecked rescan");
    time = reads = predicates = 0; auto conflict = added; conflict.conflicting_driver = "mttvdd";
    require(!chast::wait_for_virtual_display_probe([&](const auto&) { ++predicates; return true; },
        500, &error, nullptr, [&] { ++reads; return conflict; }, now, pause) && reads == 1 && predicates == 0,
        "a newly conflicting provider ends the wait without accepting its count");
    time = reads = 0;
    require(chast::wait_for_virtual_display_probe([](const auto& p) { return p.active_monitors == 1; },
        500, &error, &accepted, [&] { return ++reads == 3 ? added : zero; }, now, pause) && reads == 3,
        "late valid creation is accepted only when a complete observation sees it");
    time = reads = predicates = 0; auto excessive = added; excessive.active_monitors = 5;
    require(!chast::wait_for_virtual_display_probe([&](const auto&) { ++predicates; return true; },
        500, &error, nullptr, [&] { ++reads; return excessive; }, now, pause) && reads == 1 && predicates == 0,
        "an impossible count never authorizes the next provider step");
    time = reads = predicates = 0; auto unsupported = zero; unsupported.platform_supported = false;
    require(!chast::wait_for_virtual_display_probe([&](const auto&) { ++predicates; return true; },
        500, &error, nullptr, [&] { ++reads; return unsupported; }, now, pause) && reads == 1 && predicates == 0,
        "unsupported platforms cannot pass a count predicate");
    time = reads = 0; accepted = added;
    require(!chast::wait_for_virtual_display_probe([](const auto& p) { return p.active_monitors == 1; },
        500, &error, &accepted, [&] { ++reads; return zero; }, now, pause) && reads == 3 &&
        accepted.monitor_instances == added.monitor_instances && !error.empty(),
        "a complete but unchanged observation cannot complete a missing creation");
}
void inventory_tests() {
    reset(); const auto original = chast::scan_virtual_display_devices();
    std::string error;
    auto added = original; added.monitor_instances.push_back(L"monitor\\200"); ++added.active_monitors;
    require(chast::same_virtual_display_inventory(original, original) &&
        chast::verify_virtual_display_step(original, added, true, &error) && error.empty(),
        "one new identity preserves all original monitors and verifies a single add");
    require(chast::verify_virtual_display_step(added, original, false, &error), "one removed identity verifies a single delete");
    auto zero = original; zero.monitor_instances.clear(); zero.active_monitors = 0;
    auto one = zero; one.monitor_instances = {L"monitor\\200"}; one.active_monitors = 1;
    require(chast::verify_virtual_display_step(zero, one, true, &error) &&
        chast::verify_virtual_display_step(one, zero, false, &error), "verified zero-to-one and one-to-zero transitions are supported");
    for (int fault = 0; fault < 10; ++fault) {
        auto actual = added;
        if (fault == 0) actual.adapter_instances = {L"root\\replacement"};
        if (fault == 1) actual.service_registered = false;
        if (fault == 2) actual.monitor_instances[0] = L"monitor\\050";
        if (fault == 3) { actual.monitor_instances.push_back(L"monitor\\201"); ++actual.active_monitors; }
        if (fault == 4) actual.active_monitors = 1;
        if (fault == 5) actual.scan_error = "incomplete";
        if (fault == 6) actual.monitor_instances[0] = actual.monitor_instances[1];
        if (fault == 7) std::reverse(actual.monitor_instances.begin(), actual.monitor_instances.end());
        if (fault == 8) actual.adapter_present = false;
        if (fault == 9) actual.monitor_instances[0] = L"MONITOR\\100";
        require(!chast::same_virtual_display_inventory(original, actual) &&
            !chast::verify_virtual_display_step(original, actual, true, &error) && !error.empty(),
            "external, ambiguous or partial inventory changes stop subsequent commands");
    }
    require(!chast::verify_virtual_display_step(original, original, true, &error) &&
        !chast::verify_virtual_display_step(original, added, false, &error),
        "no effect and opposite-direction effects never pass command verification");
}
void provider_refusal_tests() {
    auto provider = chast::make_virtual_display_provider(chast::VirtualDisplayProviderKind::Usbmmidd, L"");
    require(provider != nullptr, "use the production provider with the memory-backed device scan");
    for (int failure : {1, 3, 11, 12, 13, 14, 21}) {
        reset(); fault = failure;
        const auto probe = chast::scan_virtual_display_devices();
        std::string error;
        require(!provider->uninstall(&error) && error == probe.scan_error,
                "production uninstall never treats an incomplete scan as already removed");
        error.clear();
        require(!provider->set_monitor_count(0, &error) && error == probe.scan_error,
                "production set-count rejects incomplete zero observations before touching a package or installer");
        require(chast::detect_virtual_display_provider() == chast::VirtualDisplayProviderKind::None,
                "provider auto-detection refuses incomplete adapter facts");
    }
    reset(); registered = ours = false;
    std::string error;
    require(provider->uninstall(&error), "complete absent driver observation supports uninstall no-op without a package");
    auto lease = chast::DisplayChangeLease::topology(&error);
    require(lease && provider->uninstall(&error, lease.get()),
            "CLI can share its topology capability with provider uninstall without deadlocking itself");
    require(!provider->uninstall(&error) && !error.empty(),
            "direct uninstall cannot silently borrow another owner's topology capability");
}
void stopped_tests() {
    std::string error;
    stopped_fault = 0;
    require(chast::virtual_display_adapters_stopped({L"root\\usbmmidd\\0000"}, &error),
        "stopped confirmation inspects the original devnode state");
    for (int f : {1, 2, 3}) {
        stopped_fault = f;
        require(!chast::virtual_display_adapters_stopped({L"root\\usbmmidd\\0000"}, &error) && !error.empty(),
            "missing, unreadable or still-started adapter cannot confirm stop");
    }
    stopped_fault = 0;
    require(!chast::virtual_display_adapters_stopped({L""}, &error), "unnamed adapter cannot authorize stop completion");
}
void runtime_tests() {
    const std::vector<std::wstring> ids{L"root\\usbmmidd\\0000", L"root\\usbmmidd\\0001"};
    std::vector<chast::VirtualDisplayAdapterRuntime> states;
    std::string error;
    mixed_runtime = true; stopped_fault = 0; runtime_queries = 0;
    require(chast::read_virtual_display_adapter_runtime(ids, states, &error) && states.size() == 2 &&
        states[0].instance == ids[0] && states[0].status == DN_STARTED && states[1].instance == ids[1] &&
        states[1].status == 0 && runtime_queries == 2, "runtime snapshot preserves mixed original adapter states");
    stopped_fault = 4; runtime_queries = 0;
    require(!chast::read_virtual_display_adapter_runtime(ids, states, &error) && states.empty() && runtime_queries == 2,
        "failure reading the second adapter never publishes a partial runtime snapshot");
    stopped_fault = 5;
    require(chast::read_virtual_display_adapter_runtime(ids, states, &error) && states[0].problem == 0 &&
        (states[1].status & DN_HAS_PROBLEM) && states[1].problem == 22,
        "problem codes are retained only when the devnode marks them meaningful");
    for (const std::vector<std::wstring> invalid : {std::vector<std::wstring>{},
        {ids[1], ids[0]}, {ids[0], ids[0]}, {L""}, {L"ROOT\\USBMMIDD\\0000"}}) {
        runtime_queries = 0;
        require(!chast::read_virtual_display_adapter_runtime(invalid, states, &error) &&
            states.empty() && runtime_queries == 0, "invalid runtime identities are rejected before devnode access");
    }
    mixed_runtime = false; stopped_fault = 0;
}
}
int main() {
    try {
        scan_tests(); wait_tests(); inventory_tests(); provider_refusal_tests(); target_tests(); stopped_tests(); runtime_tests();
        std::printf("virtual display scan assertions: %d PASS\n", checks); return 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
