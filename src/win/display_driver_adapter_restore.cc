#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win/display_driver_adapter_restore.h"
#include "chast/machine_state_security.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <devpkey.h>
#include <algorithm>
#include <cwctype>

namespace chast {
namespace adapter_restore_detail {
bool adapter_fail(std::string* error, const char* detail) { if (error) *error = detail; return false; }
std::wstring lower(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
    return text;
}
bool adapter_hex_id(const std::string& id) {
    return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool identity(const std::wstring& id) {
    // The root enumerator may generate a class-based instance (ROOT\DISPLAY),
    // so match the saved full identity and properties, never a guessed prefix.
    return !id.empty() && id.size() < MAX_DEVICE_ID_LEN && id.front() != L'\\' && id.back() != L'\\' &&
        id.find(L"\\\\") == std::wstring::npos &&
        id == lower(id) && std::all_of(id.begin(), id.end(), [](wchar_t c) {
            return c > L' ' && c != L'*' && c != L'?' && c != L'"' && c != L'/';
        }) && std::count(id.begin(), id.end(), L'\\') == 2;
}
struct DeviceSet {
    HDEVINFO value = INVALID_HANDLE_VALUE;
    ~DeviceSet() { if (value != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(value); }
};
bool exact_device(HDEVINFO set, SP_DEVINFO_DATA& device, const std::wstring& expected, std::string* error) {
    wchar_t id[MAX_DEVICE_ID_LEN]{}; DWORD used = 0;
    if (device.ClassGuid != GUID_DEVCLASS_DISPLAY ||
        !SetupDiGetDeviceInstanceIdW(set, &device, id, static_cast<DWORD>(std::size(id)), &used) ||
        used < 2 || used > std::size(id) || id[used - 1] != 0 ||
        std::find(id, id + used - 1, wchar_t(0)) != id + used - 1 || lower(id) != expected)
        return adapter_fail(error, "restore device is not the exact original display adapter");
    // Check the bound devnode again; opening a SetupAPI element is not proof
    // that the node remains present or has retained its identity.
    std::fill(std::begin(id), std::end(id), wchar_t(0xffff));
    if (CM_Get_Device_IDW(device.DevInst, id, static_cast<ULONG>(std::size(id)), 0) != CR_SUCCESS ||
        std::find(std::begin(id), std::end(id), wchar_t(0)) == std::end(id) || lower(id) != expected)
        return adapter_fail(error, "restore adapter devnode disappeared or changed identity");
    DEVINST present = 0;
    auto name = expected;
    if (CM_Locate_DevNodeW(&present, name.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS || present != device.DevInst)
        return adapter_fail(error, "restore adapter is absent or was replaced during preparation");
    const auto property = [&](const DEVPROPKEY& key, DEVPROPTYPE type, bool hardware) {
        wchar_t buffer[1024];
        std::fill(std::begin(buffer), std::end(buffer), wchar_t(0xffff));
        DEVPROPTYPE actual = 0; DWORD bytes = 0;
        if (!SetupDiGetDevicePropertyW(set, &device, &key, &actual, reinterpret_cast<PBYTE>(buffer),
            sizeof(buffer), &bytes, 0) || actual != type || bytes < (hardware ? 4u : 2u) ||
            bytes > sizeof(buffer) || bytes % sizeof(wchar_t)) return false;
        const auto count = bytes / sizeof(wchar_t);
        if (buffer[count - 1] != 0) return false;
        // The pinned usbmmidd INF binds WUDFRd as its device function service;
        // usbmmIdd is the separate UMDF service, not DEVPKEY_Device_Service.
        if (!hardware) return std::find(buffer, buffer + count - 1, wchar_t(0)) == buffer + count - 1 && lower(buffer) == L"wudfrd";
        if (buffer[count - 2] != 0) return false;
        bool found = false;
        size_t offset = 0;
        while (offset < count - 1) {
            const auto end = std::find(buffer + offset, buffer + count, wchar_t(0));
            if (end == buffer + offset || end == buffer + count) return false;
            const auto value = lower(std::wstring(buffer + offset, end));
            found = found || value == L"root\\usbmmidd" || value == L"usbmmidd";
            offset = static_cast<size_t>(end - buffer) + 1;
        }
        return found;
    };
    if (!property(DEVPKEY_Device_HardwareIds, DEVPROP_TYPE_STRING_LIST, true) ||
        !property(DEVPKEY_Device_Service, DEVPROP_TYPE_STRING, false))
        return adapter_fail(error, "restore adapter lacks the expected hardware and bound service identity");
    ULONG status = 0, problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, device.DevInst, 0) != CR_SUCCESS ||
        (status & (DN_STARTED | DN_HAS_PROBLEM | DN_NEED_RESTART)))
        return adapter_fail(error, "restore adapter is running, needs restart or has an unreadable/problem state");
    return true;
}
bool context(const DisplayDriverLifecycleState& original, std::string* error) {
    DisplayUninstallTopology desktop;
    DisplayUninstallDesktopContext current;
    if (!process_is_elevated_administrator() ||
        !decode_display_uninstall_topology(original.restore_baseline.topology, desktop, error) ||
        !desktop.desktop.has_boot_id || !read_display_uninstall_context(current, error) || current != desktop.desktop ||
        !display_uninstall_desktop_ready(current, error))
        return adapter_fail(error, "adapter restoration requires the original elevated interactive boot and login");
    return true;
}
bool observation(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& intent,
    const DisplayDriverCompensationObservation& current, std::string* error) {
    const auto assessment = assess_display_driver_compensation(original, false, current.inventory, current.runtime,
        current.verified_package_sha256, current.ownership, current.topology);
    if (assessment.classification != DisplayDriverCompensationClass::AdapterRestoreRequired ||
        current.runtime != intent.observation.runtime ||
        !same_virtual_display_inventory(current.inventory, intent.observation.inventory) ||
        !same_display_uninstall_topology(current.topology, intent.observation.topology))
        return adapter_fail(error, "adapter restore intent no longer matches the current device and desktop evidence");
    return true;
}
} // namespace adapter_restore_detail

DisplayAdapterRestoreResult submit_display_driver_adapter_restore(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& intent, const DisplayCompensationObservationReader& revalidate,
    std::string* error) {
    using namespace adapter_restore_detail;
    using Submission = DisplayAdapterRestoreSubmission;
    if (error) error->clear();
    DisplayAdapterRestoreResult result;
    const auto index = intent.adapter_index;
    if (!revalidate || !adapter_hex_id(original.operation_id) || original.operation_id != intent.operation_id ||
        !adapter_hex_id(intent.authorization.decision_id) || intent.phase != DisplayDriverCompensationPhase::AdapterIntent ||
        intent.sequence < 2 || intent.sequence > kMaxDisplayDriverCompensationFrames || index >= original.restore_baseline.adapters.size() || index >= 16 ||
        index >= intent.observation.runtime.size() || !(intent.adapter_mask & (uint32_t(1) << index))) {
        adapter_fail(error, "adapter restoration requires a newly published exact compensation intent"); return result;
    }
    const auto& before = original.restore_baseline.adapters[index];
    const auto& stopped = intent.observation.runtime[index];
    DisplayUninstallTopology desktop;
    if (!identity(before.instance) || before.instance != stopped.instance || !(before.status & DN_STARTED) ||
        (before.status & (DN_HAS_PROBLEM | DN_NEED_RESTART)) || before.problem ||
        (stopped.status & (DN_STARTED | DN_HAS_PROBLEM | DN_NEED_RESTART)) || stopped.problem ||
        !decode_display_uninstall_topology(original.restore_baseline.topology, desktop, error) ||
        desktop.desktop.owner_sid != intent.authorization.actor_sid ||
        !observation(original, intent, intent.observation, error) || !context(original, error)) {
        if (error && error->empty()) *error = "adapter restore target was not originally running or its intent is invalid";
        return result;
    }
    DisplayDriverCompensationObservation current;
    if (!revalidate(current, error) || !observation(original, intent, current, error)) {
        if (error && error->empty()) *error = "cannot revalidate the adapter restore resources";
        return result;
    }
    DeviceSet set; set.value = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_DISPLAY, nullptr);
    SP_DEVINFO_DATA device{}; device.cbSize = sizeof(device);
    if (set.value == INVALID_HANDLE_VALUE ||
        !SetupDiOpenDeviceInfoW(set.value, before.instance.c_str(), nullptr, 0, &device)) {
        result.system_error = GetLastError(); adapter_fail(error, "cannot open the exact original display adapter for restore"); return result;
    }
    if (!exact_device(set.value, device, before.instance, error)) return result;
    SP_DEVINSTALL_PARAMS_W install{}; install.cbSize = sizeof(install);
    if (!SetupDiGetDeviceInstallParamsW(set.value, &device, &install)) {
        result.system_error = GetLastError(); adapter_fail(error, "cannot read restore adapter installation flags"); return result;
    }
    if (install.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART | DI_DONOTCALLCONFIGMG)) {
        adapter_fail(error, "existing install or restart obligations prevent adapter restoration"); return result;
    }
    install.Flags |= DI_QUIETINSTALL;
    if (!SetupDiSetDeviceInstallParamsW(set.value, &device, &install)) {
        result.system_error = GetLastError(); adapter_fail(error, "cannot require silent adapter restoration"); return result;
    }
    SP_PROPCHANGE_PARAMS change{};
    change.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
    change.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
    // Microsoft's documented application path is PROPCHANGE. Never perform a
    // global ENABLE, enumerate matching IDs, or clear persistent disable flags.
    change.StateChange = DICS_PROPCHANGE; change.Scope = DICS_FLAG_CONFIGSPECIFIC; change.HwProfile = 0;
    if (!SetupDiSetClassInstallParamsW(set.value, &device, &change.ClassInstallHeader, sizeof(change))) {
        result.system_error = GetLastError(); adapter_fail(error, "cannot prepare the exact adapter property change"); return result;
    }
    current = {};
    if (!revalidate(current, error) || !observation(original, intent, current, error) ||
        !context(original, error) || !exact_device(set.value, device, before.instance, error)) {
        if (error && error->empty()) *error = "adapter restore state changed immediately before submission";
        return result;
    }
    // The caller has already persisted intent. Even a FALSE return can follow
    // a partial effect; never retry here and never promote this to confirmation.
    const bool submitted = SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set.value, &device) != FALSE;
    result.submission = submitted ? Submission::Submitted : Submission::SubmissionFailed;
    if (!submitted) result.system_error = GetLastError();
    install = {}; install.cbSize = sizeof(install);
    if (!SetupDiGetDeviceInstallParamsW(set.value, &device, &install)) {
        if (submitted) { result.submission = Submission::ResultUnknown; result.system_error = GetLastError(); }
        adapter_fail(error, "adapter restore attempt has an unknown restart requirement; preserve its pending action"); return result;
    }
    result.install_flags_known = true;
    result.restart_required = (install.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART)) != 0;
    if (!submitted) {
        adapter_fail(error, result.restart_required ? "failed adapter restore also requires a system restart; recovery remains pending" :
            "adapter restore request failed; its device effect must be independently observed"); return result;
    }
    if (result.restart_required) {
        result.submission = Submission::RestartRequired;
        adapter_fail(error, "adapter restore request requires a system restart; recovery remains pending"); return result;
    }
    return result;
}
bool observe_display_driver_adapter_restored(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& drained, const DisplayCompensationObservationReader& read,
    DisplayDriverCompensationObservation& accepted, std::string* error) {
    using namespace adapter_restore_detail;
    accepted = {};
    if (error) error->clear();
    const auto index = drained.adapter_index;
    if (!read || !adapter_hex_id(original.operation_id) || original.operation_id != drained.operation_id ||
        !adapter_hex_id(drained.authorization.decision_id) || drained.phase != DisplayDriverCompensationPhase::AdapterDrained ||
        drained.sequence < 3 || drained.sequence > kMaxDisplayDriverCompensationFrames || index >= original.restore_baseline.adapters.size() || index >= 16 ||
        index >= drained.observation.runtime.size() || !(drained.adapter_mask & (uint32_t(1) << index)))
        return adapter_fail(error, "adapter effect verification requires the exact independently drained action");
    const auto& before = original.restore_baseline.adapters[index];
    DisplayUninstallTopology desktop;
    if (!identity(before.instance) || before.instance != drained.observation.runtime[index].instance ||
        !(before.status & DN_STARTED) || (before.status & (DN_HAS_PROBLEM | DN_NEED_RESTART)) || before.problem ||
        !decode_display_uninstall_topology(original.restore_baseline.topology, desktop, error) ||
        desktop.desktop.owner_sid != drained.authorization.actor_sid || !context(original, error))
        return adapter_fail(error, "adapter effect evidence does not belong to the original running adapter and desktop");
    const auto prior = assess_display_driver_compensation(original, false, drained.observation.inventory,
        drained.observation.runtime, drained.observation.verified_package_sha256, drained.observation.ownership, drained.observation.topology);
    const auto eligible = [](const DisplayDriverCompensationAssessment& value) {
        using Class = DisplayDriverCompensationClass;
        return value.classification == Class::AdapterRestoreRequired || value.classification == Class::OutputRestoreRequired ||
            value.classification == Class::LayoutVerificationRequired;
    };
    if (!eligible(prior)) return adapter_fail(error, "drained adapter observation has invalid original evidence");
    const auto effect = [&](const DisplayDriverCompensationObservation& observed) {
        const auto assessment = assess_display_driver_compensation(original, false, observed.inventory, observed.runtime,
            observed.verified_package_sha256, observed.ownership, observed.topology);
        if (!eligible(assessment) || observed.runtime.size() != drained.observation.runtime.size()) return false;
        for (size_t i = 0; i < observed.runtime.size(); ++i) {
            const auto& runtime = observed.runtime[i];
            if (runtime.status & (DN_HAS_PROBLEM | DN_NEED_RESTART)) return false;
            if (i == index) {
                if (runtime.instance != before.instance || !(runtime.status & DN_STARTED) || runtime.problem) return false;
            } else if (runtime != drained.observation.runtime[i]) return false;
        }
        const auto& ids = observed.inventory.monitor_instances;
        const auto& old_ids = drained.observation.inventory.monitor_instances;
        const auto& missing = assessment.desktop.missing_original_virtual_outputs;
        const auto& old_missing = prior.desktop.missing_original_virtual_outputs;
        return std::includes(ids.begin(), ids.end(), old_ids.begin(), old_ids.end()) &&
            std::includes(old_missing.begin(), old_missing.end(), missing.begin(), missing.end());
    };
    DisplayDriverCompensationObservation first, second;
    if (!read(first, error) || !effect(first) || !read(second, error) || !effect(second) ||
        first.runtime != second.runtime || !same_virtual_display_inventory(first.inventory, second.inventory) ||
        !same_display_uninstall_topology(first.topology, second.topology) ||
        first.verified_package_sha256 != second.verified_package_sha256 ||
        virtual_display_install_json(first.ownership) != virtual_display_install_json(second.ownership) || !context(original, error)) {
        if (error && error->empty()) *error = "adapter effect is missing, unstable or changed outside the drained action";
        return false;
    }
    accepted = std::move(second);
    return true;
}
} // namespace chast
