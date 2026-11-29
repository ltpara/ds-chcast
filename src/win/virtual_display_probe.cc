#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#ifndef CHAST_VDISPLAY_PROBE_TEST_API
#include <initguid.h>
#include <devguid.h>
#include <devpkey.h>
#endif
#include "win/virtual_display_probe.h"
#include <algorithm>
#include <cwctype>
#include <set>
#include <map>

namespace chast {
namespace {
bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}
std::wstring lower(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
    return text;
}
bool usbmmidd(const std::wstring& value) {
    const auto identity = lower(value);
    return identity == L"usbmmidd" || identity == L"root\\usbmmidd";
}
std::string conflict(const std::wstring& value) {
    const auto name = lower(value);
    for (const char* marker : {"mttvdd", "virtualdisplaydriver", "parsecvdd", "rustdeskidd", "tdidd", "todeskvdd"}) {
        std::wstring wide; for (const char* p = marker; *p; ++p) wide += wchar_t(*p);
        if (name.find(wide) != std::wstring::npos) return marker;
    }
    return {};
}
struct DeviceSet {
    HDEVINFO value = INVALID_HANDLE_VALUE;
    ~DeviceSet() { if (value != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(value); }
};
bool service_registered(bool& registered, std::string* error) {
    HKEY key = nullptr;
    const LONG result = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\WUDF\\Services\\usbmmIdd", 0,
        KEY_READ | KEY_WOW64_64KEY, &key);
    if (result == ERROR_SUCCESS) { RegCloseKey(key); registered = true; return true; }
    if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) { registered = false; return true; }
    return fail(error, "cannot inspect the usbmmidd service registration (" + std::to_string(result) + ")");
}
bool properties(HDEVINFO set, SP_DEVINFO_DATA& device, const DEVPROPKEY& key,
    DEVPROPTYPE expected, std::vector<std::wstring>& values, std::string* error) {
    values.clear();
    for (int attempt = 0; attempt < 3; ++attempt) {
        DWORD bytes = 0; DEVPROPTYPE type = 0;
        const BOOL measured = SetupDiGetDevicePropertyW(set, &device, &key, &type, nullptr, 0, &bytes, 0);
        const auto code = measured ? ERROR_SUCCESS : GetLastError();
        if (code == ERROR_NOT_FOUND) return true; // An absent optional property, not corrupt data.
        if (code != ERROR_INSUFFICIENT_BUFFER || bytes > 65536 || bytes < sizeof(wchar_t) ||
            bytes % sizeof(wchar_t) || type != expected)
            return fail(error, "cannot measure a valid display identity property (" + std::to_string(code) + ")");
        std::vector<wchar_t> buffer(bytes / sizeof(wchar_t), wchar_t(0xffff));
        DWORD used = 0;
        if (!SetupDiGetDevicePropertyW(set, &device, &key, &type, reinterpret_cast<PBYTE>(buffer.data()),
            bytes, &used, 0)) {
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) continue;
            return fail(error, "cannot read a display identity property (" + std::to_string(GetLastError()) + ")");
        }
        if (type != expected || used < sizeof(wchar_t) || used > bytes || used % sizeof(wchar_t))
            return fail(error, "display identity property has an invalid type or size");
        buffer.resize(used / sizeof(wchar_t));
        if (buffer.back() != L'\0') return fail(error, "display identity property is not terminated");
        if (expected == DEVPROP_TYPE_STRING) {
            const auto end = std::find(buffer.begin(), buffer.end(), L'\0');
            if (end != buffer.end() - 1 || end == buffer.begin()) return fail(error, "display service identity is malformed");
            values.emplace_back(buffer.begin(), end); return true;
        }
        if (buffer.size() < 2 || buffer[buffer.size() - 2] != L'\0')
            return fail(error, "display hardware identities are not double terminated");
        size_t offset = 0;
        while (offset < buffer.size() - 1) {
            const auto end = std::find(buffer.begin() + offset, buffer.end(), L'\0');
            if (end == buffer.begin() + offset) {
                if (offset || buffer.size() != 2) return fail(error, "display hardware identity list has an embedded empty entry");
                return true;
            }
            values.emplace_back(buffer.begin() + offset, end);
            offset = static_cast<size_t>(end - buffer.begin()) + 1;
        }
        return true;
    }
    return fail(error, "display identity property did not stabilize during the scan");
}
bool instance_id(HDEVINFO set, SP_DEVINFO_DATA& device, std::wstring& id, std::string* error) {
    wchar_t buffer[MAX_DEVICE_ID_LEN]{}; DWORD used = 0;
    if (!SetupDiGetDeviceInstanceIdW(set, &device, buffer, static_cast<DWORD>(std::size(buffer)), &used) ||
        used < 2 || used > std::size(buffer) || buffer[used - 1] != L'\0' ||
        std::find(buffer, buffer + used - 1, L'\0') != buffer + used - 1)
        return fail(error, "cannot read a complete display device instance identity");
    id = lower(buffer); return true;
}
bool enumerate(HDEVINFO set, const std::function<bool(SP_DEVINFO_DATA&)>& visit, std::string* error) {
    for (DWORD index = 0; index < 4096; ++index) {
        SP_DEVINFO_DATA device{}; device.cbSize = sizeof(device);
        if (!SetupDiEnumDeviceInfo(set, index, &device)) {
            const auto code = GetLastError();
            return code == ERROR_NO_MORE_ITEMS || fail(error, "display device enumeration is incomplete (" + std::to_string(code) + ")");
        }
        if (!visit(device)) return false;
    }
    return fail(error, "display device enumeration exceeded its limit");
}
bool scan(VirtualDisplayProbe& result, std::string* error) {
    if (!service_registered(result.service_registered, error)) return false;
    DeviceSet displays;
    displays.value = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    if (displays.value == INVALID_HANDLE_VALUE) return fail(error, "display adapters could not be enumerated");
    std::map<std::wstring, bool> adapters;
    if (!enumerate(displays.value, [&](SP_DEVINFO_DATA& device) {
        std::wstring id;
        std::vector<std::wstring> hardware, service;
        if (!instance_id(displays.value, device, id, error) ||
            !properties(displays.value, device, DEVPKEY_Device_HardwareIds, DEVPROP_TYPE_STRING_LIST, hardware, error) ||
            !properties(displays.value, device, DEVPKEY_Device_Service, DEVPROP_TYPE_STRING, service, error)) return false;
        if (hardware.empty() && service.empty()) return fail(error, "display adapter has no readable hardware or service identity");
        bool ours = false;
        hardware.insert(hardware.end(), service.begin(), service.end());
        for (const auto& value : hardware) {
            ours = ours || usbmmidd(value);
            if (result.conflicting_driver.empty()) result.conflicting_driver = conflict(value);
        }
        if (!adapters.emplace(id, ours).second) return fail(error, "duplicate display adapter instance in the scan");
        if (ours) result.adapter_instances.push_back(id);
        return true;
    }, error)) return false;
    result.adapter_present = !result.adapter_instances.empty();
    if (!result.adapter_present) return true;
    DeviceSet monitors;
    monitors.value = SetupDiGetClassDevsW(&GUID_DEVCLASS_MONITOR, nullptr, nullptr, DIGCF_PRESENT);
    if (monitors.value == INVALID_HANDLE_VALUE) return fail(error, "display monitors could not be enumerated");
    std::set<std::wstring> instances;
    if (!enumerate(monitors.value, [&](SP_DEVINFO_DATA& device) {
        std::wstring id;
        if (!instance_id(monitors.value, device, id, error)) return false;
        if (!instances.insert(id).second) return fail(error, "duplicate monitor instance in the scan");
        std::set<DEVINST> visited;
        auto node = device.DevInst;
        for (int depth = 0; depth < 16; ++depth) {
            if (!visited.insert(node).second) return fail(error, "monitor ancestry contains a cycle");
            DEVINST parent = 0;
            auto code = CM_Get_Parent(&parent, node, 0);
            if (code != CR_SUCCESS) return fail(error, "cannot resolve a monitor's adapter ancestry (" + std::to_string(code) + ")");
            wchar_t parent_id[MAX_DEVICE_ID_LEN];
            std::fill(std::begin(parent_id), std::end(parent_id), wchar_t(0xffff));
            code = CM_Get_Device_IDW(parent, parent_id, static_cast<ULONG>(std::size(parent_id)), 0);
            if (code != CR_SUCCESS || !parent_id[0] || std::find(std::begin(parent_id), std::end(parent_id), L'\0') == std::end(parent_id))
                return fail(error, "cannot identify a monitor's adapter ancestor");
            const auto adapter = adapters.find(lower(parent_id));
            if (adapter != adapters.end()) {
                if (adapter->second) result.monitor_instances.push_back(id);
                return true;
            }
            node = parent;
        }
        return fail(error, "monitor ancestry exceeded its scan limit");
    }, error)) return false;
    if (result.monitor_instances.size() > kMaxVirtualDisplayMonitors)
        return fail(error, "usbmmidd monitor count exceeds the supported limit");
    std::sort(result.adapter_instances.begin(), result.adapter_instances.end());
    std::sort(result.monitor_instances.begin(), result.monitor_instances.end());
    result.active_monitors = static_cast<uint32_t>(result.monitor_instances.size());
    return true;
}
} // namespace

VirtualDisplayProbe scan_virtual_display_devices() {
    VirtualDisplayProbe result; result.platform_supported = true;
    std::string error;
    if (scan(result, &error)) return result;
    // Partial facts cannot authorize install/remove/count or ownership claims.
    result = {}; result.platform_supported = true; result.scan_error = std::move(error);
    return result;
}
namespace {
bool resolve_display_interface(const wchar_t* path, const GUID* expected_class, std::wstring& instance, std::string* error) {
    instance.clear();
    DeviceSet set; set.value = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (set.value == INVALID_HANDLE_VALUE) return fail(error, "cannot resolve display target identities");
    SP_DEVICE_INTERFACE_DATA iface{}; iface.cbSize = sizeof(iface);
    SP_DEVINFO_DATA device{}; device.cbSize = sizeof(device);
    if (!SetupDiOpenDeviceInterfaceW(set.value, path, 0, &iface))
        return fail(error, "cannot open a display interface");
    DWORD bytes = 0;
    const BOOL measured = SetupDiGetDeviceInterfaceDetailW(set.value, &iface, nullptr, 0, &bytes, nullptr);
    if (measured || GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
        bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) || bytes > 65536)
        return fail(error, "cannot measure a display interface");
    std::vector<BYTE> storage(bytes);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
    detail->cbSize = sizeof(*detail);
    if (!SetupDiGetDeviceInterfaceDetailW(set.value, &iface, detail, bytes, nullptr, &device))
        return fail(error, "cannot resolve a display interface");
    std::wstring id;
    if (!instance_id(set.value, device, id, error)) return false;
    if (expected_class) {
        DEVINST current = 0;
        if (device.ClassGuid != *expected_class || !device.DevInst ||
            CM_Locate_DevNodeW(&current, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS || current != device.DevInst)
            return fail(error, "display interface no longer resolves to its expected present device class and devnode");
    }
    instance = std::move(id);
    return true;
}
bool target_identity(const DISPLAYCONFIG_PATH_INFO& path, bool require_active,
    std::wstring& interface_path, std::wstring& instance, std::string* error) {
    interface_path.clear(); instance.clear();
    DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    name.header.size = sizeof(name); name.header.adapterId = path.targetInfo.adapterId;
    name.header.id = path.targetInfo.id;
    if (!path.targetInfo.targetAvailable || (require_active && !(path.flags & DISPLAYCONFIG_PATH_ACTIVE)) ||
        DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || !name.monitorDevicePath[0] ||
        std::find(std::begin(name.monitorDevicePath), std::end(name.monitorDevicePath), L'\0') == std::end(name.monitorDevicePath))
        return fail(error, "cannot identify the required available display target");
    std::wstring id;
    if (!resolve_display_interface(name.monitorDevicePath, require_active ? nullptr : &GUID_DEVCLASS_MONITOR, id, error)) return false;
    interface_path = name.monitorDevicePath;
    std::transform(interface_path.begin(), interface_path.end(), interface_path.begin(), [](wchar_t c) {
        return c >= L'A' && c <= L'Z' ? wchar_t(c + L'a' - L'A') : c;
    });
    instance = std::move(id);
    return true;
}
} // namespace
bool read_display_target_identity(const DISPLAYCONFIG_PATH_INFO& path,
    std::wstring& interface_path, std::wstring& instance, std::string* error) {
    return target_identity(path, true, interface_path, instance, error);
}
bool read_available_display_target_identity(const DISPLAYCONFIG_PATH_INFO& path,
    std::wstring& interface_path, std::wstring& instance, std::string* error) {
    return target_identity(path, false, interface_path, instance, error);
}
bool read_display_adapter_instance(LUID adapter, std::wstring& instance, std::string* error) {
    instance.clear();
    DISPLAYCONFIG_ADAPTER_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    name.header.size = sizeof(name); name.header.adapterId = adapter;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || !name.adapterDevicePath[0] ||
        std::find(std::begin(name.adapterDevicePath), std::end(name.adapterDevicePath), L'\0') == std::end(name.adapterDevicePath))
        return fail(error, "cannot identify the display adapter interface");
    return resolve_display_interface(name.adapterDevicePath, &GUID_DEVCLASS_DISPLAY, instance, error);
}
namespace {
bool active_virtual_display_instances(std::set<std::wstring>& found, std::string* error) {
    // Resolve each CCD interface through SetupAPI; never infer a PnP instance
    // by parsing the interface string or by matching a friendly display name.
    for (int attempt = 0; attempt < 5; ++attempt) {
        UINT paths = 0, modes = 0;
        LONG code = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes);
        if (code != ERROR_SUCCESS || paths > 4096 || modes > 8192)
            return fail(error, "cannot read active targets for pending display growth");
        std::vector<DISPLAYCONFIG_PATH_INFO> path(paths);
        std::vector<DISPLAYCONFIG_MODE_INFO> mode(modes);
        code = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path.data(), &modes, mode.data(), nullptr);
        if (code == ERROR_INSUFFICIENT_BUFFER) continue;
        if (code != ERROR_SUCCESS || paths > path.size() || modes > mode.size())
            return fail(error, "cannot query active targets for pending display growth");
        std::set<std::wstring> observed;
        for (UINT i = 0; i < paths; ++i) {
            std::wstring interface_path, id;
            if (!read_display_target_identity(path[i], interface_path, id, error)) return false;
            observed.insert(std::move(id));
        }
        found = std::move(observed);
        return true;
    }
    return fail(error, "active display targets did not stabilize during change confirmation");
}
}
bool virtual_display_instances_active(const std::vector<std::wstring>& instances, std::string* error) {
    std::set<std::wstring> found;
    if (!active_virtual_display_instances(found, error)) return false;
    return std::all_of(instances.begin(), instances.end(), [&](const auto& id) { return found.contains(id); }) ||
        fail(error, "new virtual displays have not appeared as active targets; recovery remains pending");
}
bool virtual_display_instances_inactive(const std::vector<std::wstring>& instances, std::string* error) {
    std::set<std::wstring> found;
    if (!active_virtual_display_instances(found, error)) return false;
    return std::none_of(instances.begin(), instances.end(), [&](const auto& id) { return found.contains(id); }) ||
        fail(error, "removed virtual displays remain active CCD targets; recovery remains pending");
}
bool usable_virtual_display_probe(const VirtualDisplayProbe& probe, std::string* error) {
    if (!probe.platform_supported) return fail(error, probe.platform_reason.empty() ? "virtual displays are unsupported" : probe.platform_reason);
    if (!probe.scan_error.empty()) return fail(error, probe.scan_error);
    if (!probe.conflicting_driver.empty()) return fail(error, "another virtual display driver is present: " + probe.conflicting_driver);
    if (probe.active_monitors > kMaxVirtualDisplayMonitors) return fail(error, "usbmmidd monitor count exceeds the supported limit");
    return true;
}
bool virtual_display_adapters_stopped(const std::vector<std::wstring>& instances, std::string* error) {
    for (const auto& instance : instances) {
        if (instance.empty()) return fail(error, "cannot inspect an unnamed virtual display adapter");
        auto id = instance;
        DEVINST node = 0;
        if (CM_Locate_DevNodeW(&node, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
            return fail(error, "cannot locate the original virtual display adapter");
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, node, 0) != CR_SUCCESS)
            return fail(error, "cannot inspect the virtual display adapter's stopped state");
        if (status & DN_STARTED) return fail(error, "virtual display adapter is still started");
    }
    if (error) error->clear();
    return true;
}
bool read_virtual_display_adapter_runtime(const std::vector<std::wstring>& instances,
    std::vector<VirtualDisplayAdapterRuntime>& runtime, std::string* error) {
    runtime.clear();
    if (instances.empty() || instances.size() > 16 ||
        !std::is_sorted(instances.begin(), instances.end()) ||
        std::adjacent_find(instances.begin(), instances.end()) != instances.end())
        return fail(error, "adapter runtime requires a bounded exact instance list");
    std::vector<VirtualDisplayAdapterRuntime> observed;
    for (const auto& instance : instances) {
        if (instance.empty() || instance.size() >= MAX_DEVICE_ID_LEN ||
            instance.find(L'\0') != std::wstring::npos || instance != lower(instance))
            return fail(error, "adapter runtime instance identity is invalid");
        auto id = instance;
        DEVINST node = 0;
        ULONG status = 0, problem = 0;
        if (CM_Locate_DevNodeW(&node, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
            CM_Get_DevNode_Status(&status, &problem, node, 0) != CR_SUCCESS)
            return fail(error, "cannot read the original adapter runtime state");
        observed.push_back({instance, status, (status & DN_HAS_PROBLEM) ? problem : 0});
    }
    runtime = std::move(observed);
    if (error) error->clear();
    return true;
}
namespace {
bool exact_inventory(const VirtualDisplayProbe& probe, std::string* error) {
    if (!usable_virtual_display_probe(probe, error)) return false;
    const auto valid_ids = [](const auto& ids) {
        return std::none_of(ids.begin(), ids.end(), [](const auto& id) { return id.empty() || id != lower(id); }) &&
            std::is_sorted(ids.begin(), ids.end()) && std::adjacent_find(ids.begin(), ids.end()) == ids.end();
    };
    return (probe.active_monitors == probe.monitor_instances.size() && valid_ids(probe.monitor_instances) &&
            valid_ids(probe.adapter_instances) && probe.adapter_present == !probe.adapter_instances.empty() &&
            (!probe.active_monitors || probe.adapter_present)) || fail(error, "virtual display observation has no exact device inventory");
}
}
bool same_virtual_display_inventory(const VirtualDisplayProbe& before, const VirtualDisplayProbe& after) {
    return exact_inventory(before, nullptr) && exact_inventory(after, nullptr) &&
        before.service_registered == after.service_registered && before.adapter_instances == after.adapter_instances &&
        before.monitor_instances == after.monitor_instances;
}
bool verify_virtual_display_step(const VirtualDisplayProbe& before, const VirtualDisplayProbe& after,
                                bool adding, std::string* error) {
    if (!exact_inventory(before, error) || !exact_inventory(after, error)) return false;
    if (before.adapter_instances != after.adapter_instances || before.service_registered != after.service_registered)
        return fail(error, "virtual display adapter registration changed during the monitor operation");
    const auto& larger = adding ? after.monitor_instances : before.monitor_instances;
    const auto& smaller = adding ? before.monitor_instances : after.monitor_instances;
    if (larger.size() != smaller.size() + 1 || !std::includes(larger.begin(), larger.end(), smaller.begin(), smaller.end()))
        return fail(error, "virtual display command did not produce exactly one owned monitor change; further commands were stopped");
    if (error) error->clear();
    return true;
}
bool wait_for_virtual_display_probe(const std::function<bool(const VirtualDisplayProbe&)>& predicate,
    uint32_t timeout_ms, std::string* error, VirtualDisplayProbe* accepted,
    const std::function<VirtualDisplayProbe()>& read, const std::function<uint64_t()>& now, const std::function<void()>& pause) {
    const auto clock = [&] { return now ? now() : GetTickCount64(); };
    const auto start = clock();
    std::string failure;
    for (;;) {
        auto probe = read ? read() : probe_virtual_display();
        if (!probe.platform_supported || !probe.conflicting_driver.empty() || probe.active_monitors > kMaxVirtualDisplayMonitors)
            return usable_virtual_display_probe(probe, error);
        if (!probe.scan_error.empty()) failure = probe.scan_error;
        else {
            failure.clear();
            if (predicate(probe)) {
                if (accepted) *accepted = std::move(probe);
                if (error) error->clear();
                return true;
            }
        }
        if (clock() - start >= timeout_ms)
            return fail(error, "timed out waiting for a complete virtual display observation" + (failure.empty() ? std::string() : ": " + failure));
        if (pause) pause(); else Sleep(250);
    }
}
} // namespace chast
